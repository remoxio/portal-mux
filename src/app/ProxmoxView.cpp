#include "app/ProxmoxView.h"

#include "app/ConnectionStore.h"
#include "app/PanelTree.h"
#include "app/Icons.h"
#include "app/Look.h"
#include "app/Prompts.h"
#include "app/ProxmoxClient.h"
#include "app/ProxmoxSettings.h"
#include "app/ProxmoxGuestActions.h"
#include "app/ProxmoxTerminal.h"
#include "app/WebSocketTunnel.h"

#include <QAction>
#include <QApplication>
#include <QDialog>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFormLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QPushButton>
#include <QSettings>
#include <QTreeWidget>
#include <QUuid>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>

using proxmox::Guest;
using proxmox::Server;

using Problem = ProxmoxClient::Problem;

static constexpr int KeyRole = Qt::UserRole;
static constexpr int RowRole = Qt::UserRole + 1;   // a Row: servers, nodes and guests
static constexpr int ColorRole = Qt::UserRole + 2; // a hint row's text

static std::string keychainKey(const std::string& id) { return "proxmox/" + id; }

static const QColor green(0x27, 0xae, 0x60), orange(0xf6, 0x74, 0x00), red(0xda, 0x44, 0x53);

static QString guestState(const Guest& g)
{
    if (g.isTemplate) return ProxmoxView::tr("Template");
    if (g.status == "running") return ProxmoxView::tr("Running");
    if (g.status == "stopped") return g.lock == "suspended" ? ProxmoxView::tr("Hibernated") : ProxmoxView::tr("Stopped");
    if (g.status == "paused") return ProxmoxView::tr("Paused");
    if (g.status == "suspended") return ProxmoxView::tr("Suspended");
    if (g.status == "prelaunch") return ProxmoxView::tr("Starting");
    return QString::fromStdString(g.status);
}

static void openWebUi(const ProxmoxClient* client)
{
    if (!client) return;
    QUrl url;
    url.setScheme(QStringLiteral("https"));
    url.setHost(QString::fromStdString(client->server().host));
    url.setPort(client->server().port);
    url.setPath(QStringLiteral("/"));
    QDesktopServices::openUrl(url);
}

static QString gib(long long bytes) { return QString::number(double(bytes) / (1 << 30), 'f', 1); }

static QString uptimeText(long long s)
{
    return s >= 86400 ? ProxmoxView::tr("%1 d %2 h").arg(s / 86400).arg(s % 86400 / 3600)
                      : ProxmoxView::tr("%1 h %2 min").arg(s / 3600).arg(s % 3600 / 60);
}

namespace {

struct ServerState {
    QString word, hint; // the hint row while nothing is listed
    QColor color;
};

ServerState serverState(const ProxmoxClient* c, const QPalette& palette)
{
    const QColor grey = palette.color(QPalette::Disabled, QPalette::Text);
    switch (c->problem()) {
    case Problem::NoSecret: return {ProxmoxView::tr("Log in"), ProxmoxView::tr("Double-click to log in"), grey};
    case Problem::Refused: return {ProxmoxView::tr("Login failed"), ProxmoxView::tr("Double-click to log in again"), red};
    case Problem::Certificate: return {ProxmoxView::tr("Certificate"), ProxmoxView::tr("Double-click to check its certificate"), orange};
    case Problem::Unreachable: return {ProxmoxView::tr("Unreachable"), ProxmoxView::tr("Double-click to retry"), red};
    case Problem::Other: return {ProxmoxView::tr("Error"), ProxmoxView::tr("Double-click to retry"), red};
    case Problem::None: break;
    }
    return {c->loaded() ? QString() : ProxmoxView::tr("Connecting…"), {}, grey};
}

struct Row {
    enum Kind { Server, Node, Guest } kind = Guest;
    const char* icon = "monitor"; // Lucide
    QString name, right;          // right: a guest's VMID, an offline node's state
    bool dim = false;
    const char* state = nullptr;  // a guest's state icon
    QColor mark;                  // its colour, a server's dot
    double memory = -1;           // a node's used share
    bool graph = false;
    std::vector<float> cpu;       // percent, the newest last
};

// One line per row, an indented tree with chevrons on the left; the selected row's … opens its menu
class ProxmoxDelegate : public PanelDelegate {
public:
    using PanelDelegate::PanelDelegate;

    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        return {160, std::max(26, option.fontMetrics.height() + 10) + (spaced(index) ? gap : 0)};
    }

    void paint(QPainter* p, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        QStyleOptionViewItem opt(option);
        initStyleOption(&opt, index);
        opt.rect = body(opt.rect, index);
        const bool selected = opt.state & QStyle::State_Selected;
        const QVariant data = index.data(RowRole);
        const Row row = data.value<Row>();
        const QColor text = opt.palette.color(QPalette::Normal, selected ? QPalette::HighlightedText : QPalette::Text);
        QColor dim = text;
        dim.setAlphaF(0.55);
        if (data.isValid() && row.kind == Row::Server && !selected) {
            QColor band = text;
            band.setAlphaF(0.06);
            p->fillRect(opt.rect, band);
        }
        const QWidget* widget = opt.widget;
        (widget ? widget->style() : QApplication::style())->drawPrimitive(QStyle::PE_PanelItemViewItem, &opt, p, widget);
        const auto* view = qobject_cast<const QTreeView*>(parent());
        const int cy = opt.rect.center().y();
        const QRect chevron = chevronRect(option.rect, index);
        p->save();
        if (data.isValid() && row.kind == Row::Guest) { // the guide down from its node's chevron
            QColor guide = text;
            guide.setAlphaF(0.15);
            p->setPen(guide);
            p->drawLine(chevron.center().x() - indent, opt.rect.top(), chevron.center().x() - indent, opt.rect.bottom());
        }
        if (view && index.model()->hasChildren(index))
            icons::lucide(view->isExpanded(index) ? "chevron-down" : "chevron-right", dim).paint(p, chevron);
        int left = chevron.right() + 3, right = dotsRect(opt.rect).left() - 6;
        if (!data.isValid()) { // a hint
            p->setPen(selected ? text : index.data(ColorRole).value<QColor>());
            p->drawText(QRect(left, opt.rect.top(), right - left, opt.rect.height()), Qt::AlignLeft | Qt::AlignVCenter,
                        opt.fontMetrics.elidedText(opt.text, Qt::ElideRight, right - left));
            return p->restore();
        }
        if (selected) icons::lucide("ellipsis", text).paint(p, dotsRect(opt.rect));
        const bool muted = row.dim && !selected;
        icons::lucide(row.icon, muted ? dim : text).paint(p, QRect(left, cy - 8, 16, 16));
        left += 22;
        const QRect slot(right - 15, cy - 8, 16, 16); // a state icon's, a server's dot
        const QColor normal = selected ? text : opt.palette.color(QPalette::Highlight); // a bar's or graph's below 75%
        if (row.kind == Row::Server) {
            p->setRenderHint(QPainter::Antialiasing);
            p->setPen(Qt::NoPen);
            p->setBrush(row.mark);
            p->drawEllipse(QRectF(slot).center(), 4, 4);
            right = slot.left() - 6;
        } else if (row.kind == Row::Node && row.memory >= 0) {
            const QString percent = QStringLiteral("%1%").arg(qRound(row.memory * 100));
            const int w = opt.fontMetrics.horizontalAdvance(QStringLiteral("100%"));
            p->setPen(dim);
            p->drawText(QRect(right - w + 1, opt.rect.top(), w, opt.rect.height()), Qt::AlignRight | Qt::AlignVCenter, percent);
            const QRectF bar(right - w - 6 - 44, cy - 2, 44, 4);
            QColor track = text;
            track.setAlphaF(0.15);
            p->setRenderHint(QPainter::Antialiasing);
            p->setPen(Qt::NoPen);
            p->setBrush(track);
            p->drawRoundedRect(bar, 2, 2);
            p->setBrush(look::usageColor(row.memory, normal));
            p->drawRoundedRect(QRectF(bar.left(), bar.top(), bar.width() * std::clamp(row.memory, 0.0, 1.0), bar.height()), 2, 2);
            right = int(bar.left()) - 8;
        } else if (row.kind == Row::Guest) {
            if (row.state) icons::lucide(row.state, selected ? text : row.mark).paint(p, slot);
            right = slot.left() - 8;
            const int w = std::max(opt.fontMetrics.horizontalAdvance(QStringLiteral("0000")), opt.fontMetrics.horizontalAdvance(row.right));
            p->setPen(dim);
            p->drawText(QRect(right - w + 1, opt.rect.top(), w, opt.rect.height()), Qt::AlignRight | Qt::AlignVCenter, row.right);
            right -= w + 8;
        }
        if (row.graph) { // coloured by the newest sample
            const QRect graph(right - 35, cy - 7, 36, 14);
            paintCpuGraph(p, graph, row.cpu, dim, look::usageColor(row.cpu.empty() ? 0 : row.cpu.back() / 100.0, normal));
            right = graph.left() - 8;
        }
        if (!row.right.isEmpty() && row.kind == Row::Node) {
            p->setPen(dim);
            p->drawText(QRect(left, opt.rect.top(), right - left, opt.rect.height()), Qt::AlignRight | Qt::AlignVCenter, row.right);
            right -= opt.fontMetrics.horizontalAdvance(row.right) + 8;
        }
        QFont font = opt.font;
        if (row.kind != Row::Guest) font.setWeight(QFont::DemiBold);
        const QFontMetrics metrics(font);
        p->setFont(font);
        p->setPen(muted ? dim : text);
        p->drawText(QRect(left, opt.rect.top(), std::max(0, right - left), opt.rect.height()), Qt::AlignLeft | Qt::AlignVCenter,
                    metrics.elidedText(row.name, Qt::ElideRight, std::max(0, right - left)));
        p->restore();
    }

    bool editorEvent(QEvent* event, QAbstractItemModel* model, const QStyleOptionViewItem& option, const QModelIndex& index) override
    {
        auto* view = qobject_cast<QTreeView*>(parent());
        const QEvent::Type type = event->type();
        const QRect dots = dotsRect(body(option.rect, index));
        if (view && index.data(RowRole).isValid() && view->selectionModel()->isSelected(index) &&
            (type == QEvent::MouseButtonPress || type == QEvent::MouseButtonRelease || type == QEvent::MouseButtonDblClick) &&
            dots.adjusted(-4, -5, 4, 5).contains(static_cast<QMouseEvent*>(event)->position().toPoint())) {
            if (type == QEvent::MouseButtonRelease && static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton)
                emit view->customContextMenuRequested(dots.bottomLeft()); // as a right-click on the row
            return true;
        }
        return PanelDelegate::editorEvent(event, model, option, index);
    }

protected:
    std::optional<GuestRow> row(const QModelIndex&) const override { return std::nullopt; }

    QRect chevronRect(const QRect& row, const QModelIndex& index) const override
    {
        int depth = 0;
        for (QModelIndex i = index.parent(); i.isValid(); i = i.parent()) ++depth;
        const QRect b = body(row, index);
        return {b.left() + 4 + depth * indent, b.center().y() - 8, 16, 16};
    }

private:
    static constexpr int indent = 16, gap = 8;
    static bool spaced(const QModelIndex& index) { return !index.parent().isValid() && index.row() > 0; } // a gap above each next server
    static QRect body(const QRect& row, const QModelIndex& index) { return row.adjusted(0, spaced(index) ? gap : 0, 0, 0); }
    static QRect dotsRect(const QRect& body) { return {body.right() - 19, body.center().y() - 8, 16, 16}; }
};

} // namespace

ProxmoxView::ProxmoxView(QSettings* settings, QString configDir, QWidget* parent)
    : QWidget(parent), settings_(settings), configDir_(std::move(configDir))
{
    tree_ = new QTreeWidget;
    tree_->setHeaderHidden(true);
    tree_->setFrameShape(QFrame::NoFrame);
    setUpPanels(tree_, new ProxmoxDelegate(tree_));
    folding_ = new Folding(tree_, settings_, QStringLiteral("folded/proxmox"), KeyRole);
    note_ = new QLabel;
    note_->setWordWrap(true);
    note_->setContentsMargins(10, 6, 10, 6);
    search_ = new QLineEdit;
    search_->setPlaceholderText(tr("Filter resources…"));
    search_->setToolTip(tr("Shows the guests whose name or ID contains it, and all of a node or server whose name does"));
    search_->setClearButtonEnabled(true);
    search_->addAction(icons::lucide("search"), QLineEdit::LeadingPosition);
    connect(search_, &QLineEdit::textChanged, this, [this] { rebuild(); });
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    auto* searchRow = new QVBoxLayout;
    searchRow->setContentsMargins(8, 0, 6, 6);
    searchRow->addWidget(search_);
    layout->addLayout(searchRow);
    layout->addWidget(note_);
    layout->addWidget(tree_, 1);

    auto make = [this](const char* icon, const QString& text, std::function<void()> run) {
        auto* a = new QAction(icons::lucide(icon), text, this);
        connect(a, &QAction::triggered, this, run);
        return a;
    };
    add_ = make("plus", tr("&Add Server…"), [this] { editServer(nullptr); });
    refresh_ = make("refresh-cw", tr("Re&fresh"), [this] { refreshAll(); });
    auto shown = [this](const QString& text, const char* key, bool on) {
        auto* a = new QAction(text, this);
        a->setCheckable(true);
        a->setChecked(settings_->value(QLatin1String(key), on).toBool());
        connect(a, &QAction::toggled, this, [this, key](bool checked) {
            settings_->setValue(QLatin1String(key), checked);
            rebuild();
        });
        return a;
    };
    hideStopped_ = shown(tr("Hide &Stopped"), "hideStopped/proxmox", false);
    showVms_ = shown(tr("&Virtual Machines"), "proxmoxShow/vms", true);
    showCts_ = shown(tr("&Containers"), "proxmoxShow/containers", true);
    showTemplates_ = shown(tr("&Templates"), "proxmoxShow/templates", true);
    filter_ = new QAction(icons::lucide("funnel"), tr("Filter"), this);
    auto* filterMenu = new QMenu(this);
    filterMenu->addAction(hideStopped_);
    filterMenu->addSeparator();
    filterMenu->addActions({showVms_, showCts_, showTemplates_});
    filter_->setMenu(filterMenu);
    actions_ = makeActions(this, [this] { return std::pair(selectedClient(), selectedGuest()); });
    const Actions& a = actions_;
    edit_ = make("pencil", tr("&Edit Server…"), [this] {
        if (ProxmoxClient* c = selectedClient()) editServer(c);
    });
    web_ = make("globe", tr("Open &Web UI"), [this] { openWebUi(selectedClient() ? selectedClient() : clients_.size() == 1 ? clients_[0] : nullptr); });
    web_->setToolTip(tr("The selected server's web interface, in your web browser"));
    remove_ = make("trash", tr("Re&move Server"), [this] {
        if (ProxmoxClient* c = selectedClient()) removeServer(c);
    });
    auto separator = [this] {
        auto* s = new QAction(this);
        s->setSeparator(true);
        return s;
    };
    auto report = [this](const QString& text) { emit message(text); };
    createVm_ = make("monitor", tr("Create &VM…"), [this, report] {
        if (ProxmoxClient* c = selectedClient(); c && !selectedNode().isEmpty()) proxmox::createVm(c, selectedNode(), this, report);
    });
    createVm_->setToolTip(tr("A new virtual machine on this node, as the web UI's wizard"));
    createCt_ = make("box", tr("Create &CT…"), [this, report] {
        if (ProxmoxClient* c = selectedClient(); c && !selectedNode().isEmpty()) proxmox::createCt(c, selectedNode(), this, report);
    });
    createCt_->setToolTip(tr("A new container on this node, from a template"));
    upload_ = make("upload", tr("&Upload…"), [this, report] {
        if (ProxmoxClient* c = selectedClient(); c && !selectedNode().isEmpty()) proxmox::uploadToStorage(c, selectedNode(), this, report);
    });
    upload_->setToolTip(tr("An ISO image or container template from this computer, into one of the node's storages"));
    download_ = make("download", tr("&Download from URL…"), [this, report] {
        if (ProxmoxClient* c = selectedClient(); c && !selectedNode().isEmpty()) proxmox::downloadToStorage(c, selectedNode(), this, report);
    });
    download_->setToolTip(tr("The node fetches an ISO image or container template from the web into one of its storages"));
    more_ = new QAction(icons::lucide("ellipsis"), tr("More"), this);
    auto* moreMenu = new QMenu(this);
    moreMenu->addActions({web_, edit_, remove_});
    more_->setMenu(moreMenu);
    rowMenus(tree_, [this] { return selectedGuest().has_value(); },
             {a.open, separator(), a.start, a.suspend, a.resume, a.hibernate, separator(), a.shutdown, a.reboot,
              separator(), a.stop, a.reset, separator(), a.migrate, a.clone, a.toTemplate, a.destroy},
             {createVm_, createCt_, separator(), upload_, download_, separator(), web_, refresh_, edit_, remove_, separator(), add_}, {refresh_, add_});
    connect(tree_, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem* item) {
        if (selectedGuest()) return actions_.open->trigger(); // its tab, on Summary; Console connects when its page is opened
        if (ProxmoxClient* c = selectedClient(); c && c->problem() != Problem::None) return fix(c);
        foldLater(tree_, tree_->indexFromItem(item));
    });
    connect(tree_, &QTreeWidget::currentItemChanged, this, qOverload<>(&ProxmoxView::updateActions));

    poll_.setInterval(5000);
    connect(&poll_, &QTimer::timeout, this, [this] {
        if (!isVisible() && !following_) return;
        for (ProxmoxClient* c : clients_)
            if (c->hasSecret() && !c->rejected()) c->refresh();
    });
    poll_.start();
    load();
    rebuild();
}

QList<QAction*> ProxmoxView::titleActions() const { return {add_, refresh_, filter_, nullptr, more_}; }

ProxmoxView::Actions ProxmoxView::makeActions(QObject* owner, const Target& target)
{
    auto make = [this, owner, target](const char* icon, const QString& text, std::function<void(ProxmoxClient*, const Guest&)> run) {
        auto* a = new QAction(icons::lucide(icon), text, owner);
        connect(a, &QAction::triggered, this, [target, run] {
            const auto [client, g] = target();
            if (client && g) run(client, *g);
        });
        return a;
    };
    auto control = [this](const char* action) {
        return [this, action](ProxmoxClient* client, const Guest& g) { act(client, g, QLatin1String(action)); };
    };
    Actions a;
    a.start = make("play", tr("&Start"), control("start"));
    a.shutdown = make("power", tr("Shut &Down"), control("shutdown"));
    a.shutdown->setToolTip(tr("Asks the guest system to shut down"));
    a.stop = make("power-off", tr("S&top"), control("stop"));
    a.reboot = make("rotate-cw", tr("&Reboot"), control("reboot"));
    a.reset = make("rotate-ccw", tr("R&eset"), control("reset"));
    a.suspend = make("pause", tr("&Pause"), control("suspend"));
    a.resume = make("play", tr("Res&ume"), control("resume"));
    a.hibernate = make("moon", tr("&Hibernate"), control("hibernate"));
    a.hibernate->setToolTip(tr("Saves its memory to disk and stops it; Start resumes it"));
    a.open = make("panel-top-open", tr("&Open"), [this](ProxmoxClient* client, const Guest& g) {
        emit openRequested(QString::fromStdString(client->server().id + "/" + g.key()));
    });
    a.open->setToolTip(tr("Its tab, as the web interface's pages: summary, console, hardware, options, backups, snapshots, firewall…"));
    auto report = [this](const QString& text) { emit message(text); };
    a.clone = make("copy", tr("C&lone…"), [this, report](ProxmoxClient* client, const Guest& g) { proxmox::cloneGuest(client, g, this, report); });
    a.toTemplate = make("layout-template", tr("Convert to &Template…"), [this, report](ProxmoxClient* client, const Guest& g) {
        proxmox::convertToTemplate(client, g, this, report);
    });
    a.migrate = make("arrow-right-left", tr("&Migrate…"), [this, report](ProxmoxClient* client, const Guest& g) { proxmox::migrateGuest(client, g, this, report); });
    a.migrate->setToolTip(tr("Move it to another node of the cluster"));
    a.destroy = make("trash", tr("Remo&ve…"), [this, report](ProxmoxClient* client, const Guest& g) { proxmox::removeGuest(client, g, this, report); });
    a.destroy->setToolTip(tr("Delete it and its disks, after typing its ID"));
    return a;
}

std::pair<ProxmoxClient*, std::optional<Guest>> ProxmoxView::find(const QString& key) const
{
    const std::string serverId = key.section(QLatin1Char('/'), 0, 0).toStdString();
    const QString guestKey = key.section(QLatin1Char('/'), 1);
    const auto client = std::find_if(clients_.begin(), clients_.end(), [&](ProxmoxClient* c) { return c->server().id == serverId; });
    if (client == clients_.end()) return {nullptr, std::nullopt};
    for (const Guest& g : (*client)->resources().guests)
        if (QString::fromStdString(g.key()) == guestKey) return {*client, g};
    return {*client, std::nullopt};
}

ProxmoxSettings* ProxmoxView::guestTab(const QString& key, std::function<QWidget*(ProxmoxSettings*, const QString&)> makeConsole)
{
    const auto [client, g] = find(key);
    if (!client || !g) return nullptr;
    auto* tab = new ProxmoxSettings(client, *g, std::move(makeConsole));
    connect(client, &QObject::destroyed, tab, &QObject::deleteLater);
    connect(client, &ProxmoxClient::resourcesChanged, tab, [this, key, tab] {
        const auto [c, guest] = find(key);
        if (c && !guest && c->problem() == Problem::None && !c->resources().guests.empty()) tab->deleteLater(); // it was removed
    });
    const Actions a = makeActions(tab, [this, key] { return find(key); });
    tab->addActions({a.start, a.suspend, a.resume, a.hibernate, a.shutdown, a.reboot, a.stop});
    auto update = [this, a, key] { updateActions(a, find(key).second); };
    connect(client, &ProxmoxClient::resourcesChanged, tab, update);
    update();
    ++following_; // polled while its tab is open, the sidebar hidden or not
    connect(tab, &QObject::destroyed, this, [this] { --following_; });
    return tab;
}

VmConsole* ProxmoxView::console(const QString& key, const QString& serial)
{
    ProxmoxClient* client = find(key).first;
    if (!client) return nullptr;
    auto status = [this, key]() -> std::optional<VmConsole::Status> {
        const auto [client, g] = find(key);
        if (!client) return std::nullopt; // its server was removed
        if (!g) // deleted, or not listed yet
            return client->problem() == Problem::None && !client->resources().guests.empty() ? std::nullopt
                                                                                           : std::optional(VmConsole::Status{.known = false});
        VmConsole::Status s;
        s.name = QString::fromStdString(g->name);
        s.state = QString::fromStdString(g->status);
        if (!s.state.isEmpty()) s.state[0] = s.state[0].toUpper();
        const bool stopped = g->status == "stopped";
        s.startable = stopped && !g->isTemplate;
        if (g->lock == "suspended" && stopped) s.state = tr("Hibernated");
        s.text = g->isTemplate ? tr("A template: it does not run.")
                 : stopped     ? (g->lock == "suspended" ? tr("Hibernated. The button resumes it.") : tr("Stopped. The button starts it."))
                               : s.state;
        if (g->status == "running") s.display = QStringLiteral("running");
        return s;
    };
    auto self = std::make_shared<QPointer<VmConsole>>();
    auto start = [this, key, self] {
        const auto [client, g] = find(key);
        if (!client || !g) return;
        client->control(*g, QStringLiteral("start"), [this, self, name = g->name](const QString& error) {
            emit message(tr("%1: %2").arg(QString::fromStdString(name), error));
            if (*self) (*self)->startFailed();
        });
    };
    auto* console = new VmConsole(status, start, [this, key, serial](VmConsole* c) { requestConsole(key, c, serial); });
    *self = console;
    if (const auto g = find(key).second) console->setWindowTitle(QString::fromStdString(g->name));
    connect(client, &ProxmoxClient::resourcesChanged, console, &VmConsole::follow);
    connect(client, &QObject::destroyed, console, &VmConsole::closeRequested);
    return console;
}

bool ProxmoxView::event(QEvent* event)
{
    if (event->type() == QEvent::Show) refreshAll();
    return QWidget::event(event);
}

void ProxmoxView::load()
{
    const int n = settings_->beginReadArray(QStringLiteral("proxmox"));
    for (int i = 0; i < n; ++i) {
        settings_->setArrayIndex(i);
        Server s;
        s.id = settings_->value(QStringLiteral("id")).toString().toStdString();
        s.name = settings_->value(QStringLiteral("name")).toString().toStdString();
        s.host = settings_->value(QStringLiteral("host")).toString().toStdString();
        s.port = settings_->value(QStringLiteral("port"), 8006).toInt();
        s.user = settings_->value(QStringLiteral("user")).toString().toStdString();
        s.fingerprint = settings_->value(QStringLiteral("fingerprint")).toString().toStdString();
        if (!s.id.empty() && !s.host.empty()) addClient(s);
    }
    settings_->endArray();
}

void ProxmoxView::save() const
{
    settings_->remove(QStringLiteral("proxmox"));
    settings_->beginWriteArray(QStringLiteral("proxmox"), int(clients_.size()));
    for (size_t i = 0; i < clients_.size(); ++i) {
        settings_->setArrayIndex(int(i));
        const Server& s = clients_[i]->server();
        settings_->setValue(QStringLiteral("id"), QString::fromStdString(s.id));
        settings_->setValue(QStringLiteral("name"), QString::fromStdString(s.name));
        settings_->setValue(QStringLiteral("host"), QString::fromStdString(s.host));
        settings_->setValue(QStringLiteral("port"), s.port);
        settings_->setValue(QStringLiteral("user"), QString::fromStdString(s.user));
        settings_->setValue(QStringLiteral("fingerprint"), QString::fromStdString(s.fingerprint));
    }
    settings_->endArray();
}

void ProxmoxView::addClient(const Server& server)
{
    auto* client = new ProxmoxClient(server, this);
    clients_.push_back(client);
    connect(client, &ProxmoxClient::resourcesChanged, this, &ProxmoxView::rebuild);
    connect(client, &ProxmoxClient::failed, this, &ProxmoxView::rebuild);
    connect(client, &ProxmoxClient::certificateUnknown, this, [this, client](const QString& fingerprint, const QString& subject) {
        QString pairs;
        for (int i = 0; i < fingerprint.size(); i += 2) pairs += (i ? QStringLiteral(":") : QString()) + fingerprint.mid(i, 2).toUpper();
        const Server& s = client->server();
        const bool known = !s.fingerprint.empty();
        if (!prompts::trust(this,
                            known ? tr("WARNING: the certificate of %1 has CHANGED. Trust the new one?").arg(QString::fromStdString(s.host))
                                  : tr("The certificate of %1 is not known. Trust it?").arg(QString::fromStdString(s.host)),
                            tr("Server: %1:%2\nSubject: %3\nFingerprint (SHA-256):\n%4\n\nCompare it with the one Proxmox shows "
                               "under the node → System → Certificates.")
                                .arg(QString::fromStdString(s.host)).arg(s.port).arg(subject, pairs))) {
            rebuild();
            return;
        }
        Server trusted = s;
        trusted.fingerprint = fingerprint.toStdString();
        client->setServer(trusted);
        save();
        client->refresh();
    });
    secrets::read(keychainKey(server.id), client, [this, client](QString secret) {
        if (client->hasSecret()) return;
        client->setSecret(secret);
        client->refresh();
        rebuild();
    });
}

void ProxmoxView::editServer(ProxmoxClient* client)
{
    const Server old = client ? client->server() : Server{};
    QDialog dialog(this);
    dialog.setWindowTitle(client ? tr("Edit Proxmox Server") : tr("Add Proxmox Server"));
    auto* name = new QLineEdit(QString::fromStdString(old.name));
    auto* address = new QLineEdit(client ? QStringLiteral("%1:%2").arg(QString::fromStdString(old.host)).arg(old.port) : QString());
    auto* user = new QLineEdit(QString::fromStdString(client ? old.user : "root@pam"));
    auto* secret = new QLineEdit;
    secret->setEchoMode(QLineEdit::Password);
    auto* form = new QFormLayout;
    look::hintedRow(form, tr("&Name:"), name, tr("Leave empty to show the address."));
    look::hintedRow(form, tr("&Address:"), address, tr("A host name or address, with :port when not 8006."));
    look::hintedRow(form, tr("&User:"), user, tr("user@realm, or user@realm!tokenid for an API token."));
    look::hintedRow(form, tr("&Password:"), secret,
                    tr("Or the API token's secret. Accounts with a second factor need a token.") +
                        (client ? QLatin1Char(' ') + tr("Leave empty to keep the saved one.") : QString()));
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    auto validate = [&] {
        std::string h;
        int p = 0;
        buttons->button(QDialogButtonBox::Ok)->setEnabled(proxmox::parseAddress(address->text(), h, p) && !user->text().trimmed().isEmpty() &&
                                                          (client || !secret->text().isEmpty()));
    };
    for (QLineEdit* e : {address, user, secret}) connect(e, &QLineEdit::textChanged, &dialog, validate);
    validate();
    auto* layout = new QVBoxLayout(&dialog);
    layout->addLayout(form);
    layout->addWidget(buttons);
    dialog.resize(520, std::max(dialog.sizeHint().height(), dialog.heightForWidth(520))); // the hints wrapped
    if (dialog.exec() != QDialog::Accepted) return;

    Server s = old;
    if (s.id.empty()) s.id = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
    proxmox::parseAddress(address->text(), s.host, s.port);
    s.user = user->text().trimmed().toStdString();
    s.name = name->text().trimmed().isEmpty() ? s.host : name->text().trimmed().toStdString();
    if (s.host != old.host || s.port != old.port) s.fingerprint.clear();
    if (!client) {
        addClient(s);
        client = clients_.back();
    } else {
        client->setServer(s);
    }
    if (!secret->text().isEmpty()) storeSecret(client, secret->text());
    save();
    client->refresh();
    rebuild();
}

void ProxmoxView::storeSecret(ProxmoxClient* client, const QString& secret)
{
    client->setSecret(secret);
    secrets::write(keychainKey(client->server().id), secret, this, [this](QString error) {
        if (!error.isEmpty())
            QMessageBox::warning(this, tr("Passwords"), tr("The password was not saved: %1").arg(error));
    });
}

void ProxmoxView::fix(ProxmoxClient* client)
{
    const Server& s = client->server();
    if (client->problem() != Problem::NoSecret && client->problem() != Problem::Refused) return client->retry();
    bool ok = false;
    const QString user = QString::fromStdString(s.user);
    const QString secret = QInputDialog::getText(this, tr("Log In to %1").arg(QString::fromStdString(s.name)),
                                                 proxmox::isApiToken(s.user) ? tr("Secret of the API token %1:").arg(user)
                                                                             : tr("Password of %1:").arg(user),
                                                 QLineEdit::Password, {}, &ok);
    if (!ok || secret.isEmpty()) return;
    storeSecret(client, secret);
    client->refresh();
    rebuild();
}

void ProxmoxView::removeServer(ProxmoxClient* client)
{
    if (!prompts::confirm(this, tr("Remove Server"),
                          tr("Remove \"%1\" from the list? Nothing changes on the server.").arg(QString::fromStdString(client->server().name)),
                          tr("&Remove")))
        return;
    secrets::remove(keychainKey(client->server().id));
    QFile::remove(configDir_ + QStringLiteral("/proxmox/%1-ca.pem").arg(QString::fromStdString(client->server().id)));
    std::erase(clients_, client);
    client->deleteLater();
    save();
    rebuild();
}

void ProxmoxView::refreshAll()
{
    for (ProxmoxClient* c : clients_)
        if (c->hasSecret()) c->refresh();
}

void ProxmoxView::rebuild()
{
    const Rebuild quiet(tree_);
    const QTreeWidgetItem* current = tree_->currentItem();
    const QString keep = current ? current->data(0, KeyRole).toString() : QString();
    tree_->clear();
    const QString graphTip = tr("The graph: its CPU use over the last 200 seconds");
    const QString find = search_->text().trimmed();
    auto hit = [&find](const QString& text) { return !find.isEmpty() && text.contains(find, Qt::CaseInsensitive); };
    const bool filtered = hideStopped_->isChecked() || !showVms_->isChecked() || !showCts_->isChecked() || !showTemplates_->isChecked();
    filter_->setIcon(filtered ? icons::lucide("funnel", QPalette::Highlight) : icons::lucide("funnel")); // tinted while guests are hidden
    filter_->setToolTip(filtered ? tr("Filter: some guests are hidden") : tr("Filter"));
    const QColor grey = palette().color(QPalette::Disabled, QPalette::Text);
    for (ProxmoxClient* client : clients_) {
        const Server& s = client->server();
        const QString id = QString::fromStdString(s.id);
        const ServerState state = serverState(client, palette());
        auto* server = new QTreeWidgetItem(tree_, {QString::fromStdString(s.name)}); // drawn by ProxmoxDelegate; the text for type-ahead
        server->setData(0, KeyRole, QStringLiteral("server:") + id);
        Row header{Row::Server, "network", QString::fromStdString(s.name)};
        header.mark = client->problem() == Problem::None && client->loaded() ? green : state.color;
        server->setData(0, RowRole, QVariant::fromValue(header));
        QString tip = QStringLiteral("%1:%2 · %3").arg(QString::fromStdString(s.host)).arg(s.port).arg(QString::fromStdString(s.user));
        if (!state.word.isEmpty()) tip += QLatin1Char('\n') + state.word;
        if (!client->lastError().isEmpty()) tip += QLatin1Char('\n') + client->lastError();
        server->setToolTip(0, tip);
        if (!state.hint.isEmpty()) {
            auto* hint = new QTreeWidgetItem(server, {tr("%1 · %2").arg(state.word, state.hint)});
            hint->setData(0, KeyRole, QStringLiteral("hint:") + id);
            hint->setData(0, ColorRole, state.color);
            hint->setToolTip(0, tip);
        }
        auto history = [client](const std::string& key) {
            const std::deque<float>* cpu = client->cpu(key);
            return cpu ? std::vector<float>(cpu->begin(), cpu->end()) : std::vector<float>();
        };
        const bool serverHit = hit(QString::fromStdString(s.name));
        for (const proxmox::Node& n : client->problem() == Problem::None ? client->resources().nodes : std::vector<proxmox::Node>()) {
            const bool nodeHit = serverHit || hit(QString::fromStdString(n.name));
            auto* node = new QTreeWidgetItem(server, {QString::fromStdString(n.name)});
            node->setData(0, KeyRole, QStringLiteral("node:%1/%2").arg(id, QString::fromStdString(n.name)));
            Row nodeRow{Row::Node, "server", QString::fromStdString(n.name), n.online ? QString() : tr("Offline"), !n.online};
            if (n.online && n.maxmem) nodeRow.memory = double(n.mem) / double(n.maxmem);
            nodeRow.graph = n.online;
            if (n.online) nodeRow.cpu = history("node/" + n.name);
            node->setData(0, RowRole, QVariant::fromValue(nodeRow));
            QString nodeTip = tr("Node %1 · %2").arg(QString::fromStdString(n.name), n.online ? tr("online") : tr("offline"));
            if (n.online)
                nodeTip += tr("\nCPU %1% of %2 · RAM %3 of %4 GiB · up %5").arg(qRound(n.cpu * 100)).arg(n.maxcpu).arg(gib(n.mem), gib(n.maxmem),
                                                                                                          uptimeText(n.uptime)) +
                           tr("\nThe graph: its CPU use over the last 200 seconds; the bar: its memory use");
            node->setToolTip(0, nodeTip);
            for (const Guest& g : client->resources().guests) {
                if (g.node != n.name) continue;
                const bool running = g.status == "running", paused = g.status == "paused" || g.status == "suspended";
                const bool starting = g.status == "prelaunch", hibernated = g.status == "stopped" && g.lock == "suspended";
                if (hideStopped_->isChecked() && !running && !paused && !starting) continue;
                if (!(g.isTemplate ? showTemplates_ : g.type == "lxc" ? showCts_ : showVms_)->isChecked()) continue;
                const QString vmid = QString::number(g.vmid), name = QString::fromStdString(g.name);
                if (!find.isEmpty() && !nodeHit && !hit(name) && !hit(vmid)) continue;
                auto* guest = new QTreeWidgetItem(node, {vmid + QLatin1Char(' ') + name});
                guest->setData(0, KeyRole, id + QLatin1Char('/') + QString::fromStdString(g.key()));
                Row row{Row::Guest, g.isTemplate ? "copy" : g.type == "lxc" ? "box" : "monitor", name, vmid, !running && !paused && !starting};
                row.state = g.isTemplate ? nullptr
                            : running    ? "play"
                            : paused     ? "pause"
                            : starting   ? "hourglass"
                            : hibernated ? "moon"
                            : g.status == "stopped" ? "square"
                                                    : "circle-question-mark";
                row.mark = running ? green : paused || starting ? orange : g.status == "stopped" ? grey : red;
                row.graph = running;
                if (running) row.cpu = history(g.key());
                guest->setData(0, RowRole, QVariant::fromValue(row));
                QString guestTip = QStringLiteral("%1 %2 · %3").arg(g.isTemplate ? tr("Template") : g.type == "lxc" ? tr("Container") : tr("VM"))
                                       .arg(g.vmid).arg(guestState(g));
                if (running) guestTip += tr("\nCPU %1% · RAM %2 of %3 GiB").arg(qRound(g.cpu * 100)).arg(gib(g.mem), gib(g.maxmem)) +
                                         QLatin1Char('\n') + graphTip;
                guest->setToolTip(0, guestTip);
            }
            if (!find.isEmpty() && !nodeHit && node->childCount() == 0) delete node;
        }
    }
    for (QTreeWidgetItemIterator it(tree_); *it; ++it) {
        if (find.isEmpty()) folding_->apply(*it);
        else { // all open while filtering, the folds kept for after
            const QSignalBlocker blocker(tree_);
            (*it)->setExpanded(true);
        }
        if ((*it)->data(0, KeyRole).toString() == keep) tree_->setCurrentItem(*it);
    }
    note_->setText(clients_.empty() ? tr("Add a Proxmox VE server with + to see its VMs and containers here.") : QString());
    note_->setVisible(clients_.empty());
    updateActions();
}

ProxmoxClient* ProxmoxView::selectedClient() const
{
    const QTreeWidgetItem* item = tree_->currentItem();
    while (item && item->parent()) item = item->parent();
    if (!item) return nullptr;
    const QString id = item->data(0, KeyRole).toString().mid(int(qstrlen("server:")));
    for (ProxmoxClient* c : clients_)
        if (QString::fromStdString(c->server().id) == id) return c;
    return nullptr;
}

std::optional<Guest> ProxmoxView::selectedGuest() const
{
    const QTreeWidgetItem* item = tree_->currentItem();
    ProxmoxClient* client = selectedClient();
    if (!item || !client || !item->parent() || !item->parent()->parent()) return std::nullopt;
    const QString key = item->data(0, KeyRole).toString().section(QLatin1Char('/'), 1);
    for (const Guest& g : client->resources().guests)
        if (QString::fromStdString(g.key()) == key) return g;
    return std::nullopt;
}

QString ProxmoxView::selectedNode() const
{
    const QTreeWidgetItem* item = tree_->currentItem();
    const ProxmoxClient* c = selectedClient();
    if (!item || !c) return {};
    const QString key = item->data(0, KeyRole).toString();
    if (key.startsWith(QLatin1String("node:"))) return key.section(QLatin1Char('/'), 1);
    if (const auto g = selectedGuest()) return QString::fromStdString(g->node);
    for (const proxmox::Node& n : c->resources().nodes)
        if (n.online) return QString::fromStdString(n.name);
    return {};
}

void ProxmoxView::updateActions()
{
    updateActions(actions_, selectedGuest());
    for (QAction* a : {edit_, remove_}) a->setEnabled(selectedClient());
    const bool healthy = selectedClient() && selectedClient()->problem() == Problem::None && !selectedNode().isEmpty();
    for (QAction* a : {createVm_, createCt_, upload_, download_}) a->setEnabled(healthy);
    web_->setEnabled(selectedClient() || clients_.size() == 1);
    refresh_->setEnabled(!clients_.empty());
}

void ProxmoxView::updateActions(const Actions& a, const std::optional<Guest>& g) const
{
    const bool running = g && g->status == "running", stopped = g && g->status == "stopped" && !g->isTemplate;
    const bool vm = g && g->type == "qemu";
    a.start->setEnabled(stopped);
    a.shutdown->setEnabled(running);
    a.reboot->setEnabled(running);
    a.stop->setEnabled(g && !stopped && !g->isTemplate);
    a.reset->setEnabled(vm && running);
    a.suspend->setEnabled(running);
    a.resume->setEnabled(g && (g->status == "paused" || g->status == "suspended"));
    a.hibernate->setEnabled(vm && running);
    a.open->setEnabled(g.has_value());
    a.clone->setEnabled(g.has_value());
    a.toTemplate->setEnabled(stopped);
    const ProxmoxClient* c = selectedClient();
    const bool otherNode = c && std::count_if(c->resources().nodes.begin(), c->resources().nodes.end(), [](const proxmox::Node& n) { return n.online; }) > 1;
    a.migrate->setEnabled(g && otherNode);
    a.migrate->setToolTip(g && !otherNode ? tr("There is no other online node to move it to") : tr("Move it to another node of the cluster"));
    a.destroy->setEnabled(g && (stopped || g->isTemplate));
    a.destroy->setToolTip(g && !stopped && !g->isTemplate ? tr("Stop it first") : tr("Delete it and its disks, after typing its ID"));
}

void ProxmoxView::act(ProxmoxClient* client, const Guest& guest, const QString& action)
{
    if (action == QLatin1String("stop") || action == QLatin1String("reset")) {
        const bool stop = action == QLatin1String("stop");
        if (!prompts::confirm(this, stop ? tr("Stop") : tr("Reset"),
                              stop ? tr("Stop \"%1\"? It is like pulling the power plug: unsaved work in it is lost.").arg(QString::fromStdString(guest.name))
                                   : tr("Reset \"%1\"? It is like pressing its reset button: unsaved work in it is lost.").arg(QString::fromStdString(guest.name)),
                              stop ? tr("&Stop") : tr("R&eset"), QStyle::SP_MessageBoxWarning))
            return;
    }
    const bool hibernate = action == QLatin1String("hibernate");
    client->control(guest, hibernate ? QStringLiteral("suspend") : action, [this, name = guest.name](const QString& error) {
        emit message(tr("%1: %2").arg(QString::fromStdString(name), error));
    }, hibernate ? QByteArray("todisk=1") : QByteArray());
}

void ProxmoxView::requestConsole(const QString& key, QWidget* replace, const QString& serial)
{
    const auto [client, g] = find(key);
    if (!client || !g || g->isTemplate) return;
    Console console{client, *g, key, replace, replace != nullptr, serial};
    if (g->type == "lxc" || !serial.isEmpty()) return openTerminal(console);
    client->checkSpice(*g, [this, console](bool spice) { spice ? openSpice(console) : openVnc(console); },
                          [this, console](const QString& message) { consoleFailed(console, message); });
}

void ProxmoxView::consoleFailed(const Console& console, const QString& message)
{
    QMessageBox::warning(this, tr("Console"), tr("No console for %1: %2").arg(QString::fromStdString(console.guest.name), message));
}

QString ProxmoxView::consoleAddress(const Console& console) const
{
    return QStringLiteral("%1 · %2/%3").arg(QString::fromStdString(console.client->server().name), QString::fromStdString(console.guest.node))
        .arg(console.guest.vmid);
}

void ProxmoxView::openSpice(const Console& console)
{
    if (!console.client) return;
    console.client->requestSpice(console.guest, [this, console](const QByteArray& json) {
        if (!console.client || (console.reconnect && !console.replace)) return; // tab closed meanwhile
        const std::string id = console.client->server().id;
        QDir().mkpath(configDir_ + QStringLiteral("/proxmox"));
        const QString caPath = configDir_ + QStringLiteral("/proxmox/%1-ca.pem").arg(QString::fromStdString(id));
        const QByteArray ca = proxmox::spiceCa(json);
        if (!ca.isEmpty()) {
            QFile file(caPath);
            if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) file.write(ca);
        }
        QString error;
        const auto c = proxmox::spiceConnection(json, console.guest.name, ca.isEmpty() ? std::string() : caPath.toStdString(), &error);
        if (!c) return consoleFailed(console, error);
        emit consoleReady(*c, console.key, console.replace, consoleAddress(console), nullptr);
    }, [this, console](const QString& message) { consoleFailed(console, message); });
}

void ProxmoxView::openVnc(const Console& console)
{
    if (!console.client) return;
    console.client->requestVnc(console.guest, [this, console](const QByteArray& json) {
        if (!console.client || (console.reconnect && !console.replace)) return;
        QString error;
        const auto ticket = proxmox::parseVncProxy(json, &error);
        if (!ticket) return consoleFailed(console, error);
        QPointer<ProxmoxClient> client = console.client;
        auto* tunnel = new WebSocketTunnel(client->vncWebSocket(console.guest, ticket->port, QString::fromStdString(ticket->ticket)),
                                           {QStringLiteral("binary")}, // required by pveproxy
                                           [client](const QSslCertificate& cert) { return client && client->trusts(cert); }, this);
        if (!tunnel->isListening()) {
            delete tunnel;
            return consoleFailed(console, tr("No local port for the console."));
        }
        connect(tunnel, &WebSocketTunnel::failed, this, [this, name = console.guest.name](const QString& message) {
            emit this->message(tr("%1: %2").arg(QString::fromStdString(name), message));
        });
        rdc::Connection c;
        c.protocol = rdc::Protocol::VNC;
        c.name = console.guest.name;
        c.host = "127.0.0.1";
        c.port = tunnel->serverPort();
        c.password = ticket->password; // as noVNC
        emit consoleReady(c, console.key, console.replace, consoleAddress(console), tunnel);
    }, [this, console](const QString& message) { consoleFailed(console, message); });
}

void ProxmoxView::openTerminal(const Console& console)
{
    if (!console.client) return;
    console.client->requestTerminal(console.guest, console.serial, [this, console](const QByteArray& json) {
        if (!console.client || (console.reconnect && !console.replace)) return;
        QString error;
        const auto ticket = proxmox::parseVncProxy(json, &error);
        if (!ticket) return consoleFailed(console, error);
        QPointer<ProxmoxClient> client = console.client;
        const QNetworkRequest request = client->vncWebSocket(console.guest, ticket->port, QString::fromStdString(ticket->ticket));
        const QByteArray login = QByteArray::fromStdString((ticket->user.empty() ? client->server().user : ticket->user) + ':' + ticket->ticket + '\n');
        emit terminalReady(console.key, console.replace, QString::fromStdString(console.guest.name), consoleAddress(console),
                           [request, login, client](rdc::TerminalListener& listener) -> std::unique_ptr<rdc::TerminalSession> {
                               return std::make_unique<ProxmoxTerminal>(listener, request, login, [client](const QSslCertificate& cert) {
                                   return client && client->trusts(cert);
                               });
                           });
    }, [this, console](const QString& message) { consoleFailed(console, message); });
}
