#include "app/ProxmoxSummary.h"
#include "app/Icons.h"
#include "app/Look.h"
#include "app/ProxmoxClient.h"

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLocale>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QTextBrowser>
#include <QToolButton>
#include <QToolTip>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <cmath>
#include <memory>

// One of the web UI's graphs: fields over time, with a tooltip of the values under the mouse.
class RrdChart : public QWidget {
public:
    enum Unit { Percent, Bytes, Rate };
    struct Field {
        QString key, label;
        QColor color;
    };
    RrdChart(const QString& title, std::vector<Field> fields, Unit unit) : title_(title), fields_(std::move(fields)), unit_(unit)
    {
        setMouseTracking(true);
        setMinimumHeight(200);
    }
    void setData(std::shared_ptr<const proxmox::Rrd> rrd)
    {
        rrd_ = std::move(rrd);
        hover_ = -1;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void leaveEvent(QEvent*) override
    {
        hover_ = -1;
        update();
    }

private:
    QRect plot() const { return rect().adjusted(84, 30, -10, -24); }
    QString format(double v) const
    {
        if (unit_ == Percent) return QStringLiteral("%1%").arg(v * 100, 0, 'f', v * 100 < 10 ? 2 : 1);
        const QString size = proxmox::humanSize((long long)std::llround(v));
        return unit_ == Rate ? size + QStringLiteral("/s") : size;
    }
    double x(size_t i) const
    {
        const QRect r = plot();
        const double t0 = double(rrd_->times.front()), t1 = double(rrd_->times.back());
        return r.left() + (double(rrd_->times[i]) - t0) / std::max(1.0, t1 - t0) * r.width();
    }
    const std::vector<double>* values(const Field& f) const
    {
        const auto v = rrd_->values.constFind(f.key);
        return v == rrd_->values.constEnd() ? nullptr : &*v;
    }

    QString title_;
    std::vector<Field> fields_;
    Unit unit_;
    std::shared_ptr<const proxmox::Rrd> rrd_;
    double top_ = 1;
    int hover_ = -1;
};

void RrdChart::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const QColor text = palette().color(QPalette::WindowText), dim = palette().color(QPalette::PlaceholderText);
    QFont bold = font();
    bold.setBold(true);
    p.setFont(bold);
    p.setPen(text);
    p.drawText(QRect(4, 0, width(), 22), Qt::AlignLeft | Qt::AlignVCenter, title_);
    p.setFont(font());
    int lx = width() - 10;
    for (auto f = fields_.rbegin(); f != fields_.rend(); ++f) {
        const int w = fontMetrics().horizontalAdvance(f->label);
        lx -= w;
        p.setPen(text);
        p.drawText(QRect(lx, 0, w, 22), Qt::AlignVCenter, f->label);
        lx -= 16;
        p.fillRect(QRect(lx, 6, 10, 10), f->color);
        lx -= 14;
    }
    const QRect r = plot();
    if (!rrd_ || rrd_->times.size() < 2) {
        p.setPen(dim);
        p.drawText(r, Qt::AlignCenter, tr("No data"));
        return;
    }
    double most = 0;
    for (const Field& f : fields_)
        if (const auto* v = values(f))
            for (double d : *v)
                if (!std::isnan(d)) most = std::max(most, d);
    if (most <= 0) most = unit_ == Percent ? 0.01 : 1024;
    double base = 1; // sizes in steps of a whole unit, as 2 GiB
    if (unit_ != Percent)
        while (most / base >= 1024) base *= 1024;
    const double rough = most / base / 4, power = std::pow(10.0, std::floor(std::log10(rough))), m = rough / power;
    const double step = (m <= 1 ? 1 : m <= 2 ? 2 : m <= 2.5 ? 2.5 : m <= 5 ? 5 : 10) * power * base;
    top_ = step * 4;
    QColor grid = dim;
    grid.setAlpha(60);
    for (int i = 0; i <= 4; ++i) {
        const int y = r.bottom() - r.height() * i / 4;
        p.setPen(grid);
        p.drawLine(r.left(), y, r.right(), y);
        p.setPen(dim);
        static const QRegularExpression zeros(QStringLiteral("\\.0+(?=\\D|$)"));
        p.drawText(QRect(0, y - 10, r.left() - 6, 20), Qt::AlignRight | Qt::AlignVCenter, format(step * i).remove(zeros));
    }
    const qint64 t0 = rrd_->times.front(), t1 = rrd_->times.back();
    const QString timeFormat = t1 - t0 <= 2 * 86400 ? QStringLiteral("HH:mm") : t1 - t0 <= 62 * 86400 ? QStringLiteral("MMM d") : QStringLiteral("MMM yyyy");
    for (int i = 0; i <= 4; ++i) {
        const int px = r.left() + r.width() * i / 4;
        const QString label = QDateTime::fromSecsSinceEpoch(t0 + (t1 - t0) * i / 4).toString(timeFormat);
        const int w = fontMetrics().horizontalAdvance(label);
        p.drawText(QRect(std::clamp(px - w / 2, r.left() - 20, width() - w), r.bottom() + 4, w, 18), Qt::AlignCenter, label);
    }
    auto y = [&](double v) { return r.bottom() - v / top_ * r.height(); };
    for (const Field& f : fields_) {
        const auto* v = values(f);
        if (!v) continue;
        QPainterPath line, area;
        bool open = false;
        double startX = 0, lastX = 0;
        auto close = [&] {
            if (!open) return;
            area.lineTo(lastX, r.bottom());
            area.lineTo(startX, r.bottom());
            area.closeSubpath();
            open = false;
        };
        for (size_t i = 0; i < v->size(); ++i) {
            const double d = (*v)[i];
            if (std::isnan(d)) {
                close();
                continue;
            }
            const QPointF pt(x(i), y(d));
            if (!open) {
                line.moveTo(pt);
                area.moveTo(pt.x(), r.bottom());
                area.lineTo(pt);
                startX = pt.x();
                open = true;
            } else {
                line.lineTo(pt);
                area.lineTo(pt);
            }
            lastX = pt.x();
        }
        close();
        QColor fill = f.color;
        fill.setAlpha(70);
        p.fillPath(area, fill);
        p.setPen(QPen(f.color, 1.5));
        p.drawPath(line);
    }
    if (hover_ >= 0) {
        p.setPen(QPen(dim, 1, Qt::DashLine));
        p.drawLine(QPointF(x(size_t(hover_)), r.top()), QPointF(x(size_t(hover_)), r.bottom()));
    }
}

void RrdChart::mouseMoveEvent(QMouseEvent* event)
{
    const QRect r = plot();
    if (!rrd_ || rrd_->times.size() < 2 || !r.contains(event->position().toPoint())) {
        hover_ = -1;
        QToolTip::hideText();
        return update();
    }
    size_t best = 0;
    for (size_t i = 1; i < rrd_->times.size(); ++i)
        if (std::abs(x(i) - event->position().x()) < std::abs(x(best) - event->position().x())) best = i;
    hover_ = int(best);
    QStringList lines = {QLocale().toString(QDateTime::fromSecsSinceEpoch(rrd_->times[best]), QLocale::ShortFormat)};
    for (const Field& f : fields_)
        if (const auto* v = values(f); v && !std::isnan((*v)[best])) lines << QStringLiteral("%1: %2").arg(f.label, format((*v)[best]));
    QToolTip::showText(event->globalPosition().toPoint(), lines.join(QLatin1Char('\n')), this);
    update();
}

namespace {
QString usage(double used, double max)
{
    if (max <= 0) return proxmox::humanSize((long long)used);
    return QCoreApplication::translate("ProxmoxSummary", "%1% (%2 of %3)")
        .arg(used / max * 100, 0, 'f', 2)
        .arg(proxmox::humanSize((long long)used), proxmox::humanSize((long long)max));
}

QString duration(long long seconds)
{
    const long long days = seconds / 86400;
    const QString time = QStringLiteral("%1:%2:%3")
                             .arg(seconds / 3600 % 24, 2, 10, QLatin1Char('0'))
                             .arg(seconds / 60 % 60, 2, 10, QLatin1Char('0'))
                             .arg(seconds % 60, 2, 10, QLatin1Char('0'));
    if (!days) return time;
    return (days == 1 ? QCoreApplication::translate("ProxmoxSummary", "1 day %1") : QCoreApplication::translate("ProxmoxSummary", "%1 days %2").arg(days)).arg(time);
}

} // namespace

// A usage bar as the web UI's: amber over 75%, red over 90%
class UsageBar : public QWidget {
public:
    UsageBar() { setFixedHeight(5); }
    void set(double share)
    {
        share_ = share;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        QColor track = palette().color(QPalette::Text);
        track.setAlphaF(0.15);
        p.setBrush(track);
        p.drawRoundedRect(QRectF(rect()), 2.5, 2.5);
        p.setBrush(look::usageColor(share_, palette().color(QPalette::Highlight)));
        p.drawRoundedRect(QRectF(0, 0, width() * std::clamp(share_, 0.0, 1.0), height()), 2.5, 2.5);
    }

private:
    double share_ = 0;
};

namespace {
void setBar(UsageBar* bar, double used, double max)
{
    bar->setVisible(max > 0);
    bar->set(max > 0 ? used / max : 0);
}
} // namespace

ProxmoxSummary::ProxmoxSummary(ProxmoxClient* client, proxmox::Guest guest, QWidget* parent)
    : QWidget(parent), client_(client), guest_(std::move(guest)), container_(guest_.type == "lxc")
{
    statusBox_ = new QGroupBox(QString::fromStdString(guest_.name));
    auto* rows = new QGridLayout(statusBox_);
    rows->setColumnStretch(2, 1);
    rows->setVerticalSpacing(6);
    int at = 0;
    auto row = [&](const char* icon, const QString& title, bool bar) {
        auto* i = new QLabel;
        i->setPixmap(icons::lucide(icon).pixmap(16, 16));
        Row r{new QLabel(QStringLiteral("…"))};
        r.value->setTextInteractionFlags(Qt::TextSelectableByMouse);
        r.value->setWordWrap(true);
        rows->addWidget(i, at, 0);
        rows->addWidget(new QLabel(title), at, 1);
        rows->addWidget(r.value, at++, 2);
        if (bar) {
            r.bar = new UsageBar;
            rows->addWidget(r.bar, at++, 1, 1, 2);
        }
        return r;
    };
    auto gap = [&] { rows->setRowMinimumHeight(at++, 8); };
    status_ = row("info", tr("Status"), false);
    ha_ = row("heart-pulse", tr("HA State"), false);
    node_ = row("building", tr("Node"), false);
    node_.value->setText(QString::fromStdString(guest_.node));
    if (container_) unprivileged_ = row("lock", tr("Unprivileged"), false);
    gap();
    cpu_ = row("cpu", tr("CPU usage"), true);
    memory_ = row("memory-stick", tr("Memory usage"), true);
    if (container_) swap_ = row("refresh-cw", tr("SWAP usage"), true);
    else host_ = row("memory-stick", tr("Host memory usage"), false);
    disk_ = row("hard-drive", tr("Bootdisk size"), true);
    gap();
    ips_ = row("network", tr("IPs"), false);
    auto* ipBox = new QWidget; // the text without addresses, the addresses, More
    auto* ipColumn = new QVBoxLayout(ipBox);
    ipColumn->setContentsMargins(0, 0, 0, 0);
    ipColumn->setSpacing(0);
    rows->removeWidget(ips_.value);
    ipColumn->addWidget(ips_.value);
    ipLines_ = new QWidget;
    auto* lines = new QVBoxLayout(ipLines_);
    lines->setContentsMargins(0, 0, 0, 0);
    lines->setSpacing(0);
    ipColumn->addWidget(ipLines_);
    moreIps_ = new QPushButton(tr("More"));
    moreIps_->setToolTip(tr("Every network interface: name, MAC address, addresses"));
    moreIps_->hide();
    connect(moreIps_, &QPushButton::clicked, this, &ProxmoxSummary::showNics);
    ipColumn->addWidget(moreIps_, 0, Qt::AlignLeft);
    rows->addWidget(ipBox, at - 1, 2);
    rows->setRowStretch(at, 1);

    auto* notesBox = new QGroupBox(tr("Notes"));
    notes_ = new QTextBrowser;
    notes_->setOpenExternalLinks(true);
    notes_->setFrameShape(QFrame::NoFrame);
    auto* edit = new QPushButton(icons::lucide("pencil"), tr("&Edit"));
    edit->setAutoDefault(false);
    connect(edit, &QPushButton::clicked, this, &ProxmoxSummary::editNotes);
    auto* notesLayout = new QVBoxLayout(notesBox);
    notesLayout->addWidget(notes_, 1);
    notesLayout->addWidget(edit, 0, Qt::AlignRight);

    auto* top = new QHBoxLayout;
    top->addWidget(statusBox_, 1);
    top->addWidget(notesBox, 1);

    timeframe_ = new QComboBox;
    for (const char* t : {"hour", "day", "week", "month", "year"})
        for (const char* cf : {"AVERAGE", "MAX"}) {
            static const QHash<QString, const char*> names = {{"hour", QT_TR_NOOP("Hour")}, {"day", QT_TR_NOOP("Day")}, {"week", QT_TR_NOOP("Week")},
                                                              {"month", QT_TR_NOOP("Month")}, {"year", QT_TR_NOOP("Year")}};
            const QString name = tr(names.value(QLatin1String(t)));
            timeframe_->addItem(QLatin1String(cf) == QLatin1String("MAX") ? tr("%1 (maximum)").arg(name) : tr("%1 (average)").arg(name),
                                QStringLiteral("timeframe=%1&cf=%2").arg(QLatin1String(t), QLatin1String(cf)));
        }
    connect(timeframe_, &QComboBox::currentIndexChanged, this, &ProxmoxSummary::loadGraphs);
    auto* pick = new QHBoxLayout;
    pick->addStretch();
    pick->addWidget(new QLabel(tr("Timeframe:")));
    pick->addWidget(timeframe_);

    const QColor blue(0x11, 0x5f, 0xa6), green(0x94, 0xae, 0x0a), yellow(0xff, 0xd1, 0x3e), red(0xa6, 0x11, 0x20);
    charts_ = {new RrdChart(tr("CPU Usage"), {{QStringLiteral("cpu"), tr("CPU usage"), blue}}, RrdChart::Percent),
               new RrdChart(tr("Memory Usage"), {{QStringLiteral("maxmem"), tr("Total"), green}, {QStringLiteral("mem"), tr("Used"), blue}}, RrdChart::Bytes),
               new RrdChart(tr("Network Traffic"), {{QStringLiteral("netin"), tr("Incoming"), blue}, {QStringLiteral("netout"), tr("Outgoing"), green}}, RrdChart::Rate),
               new RrdChart(tr("Disk IO"), {{QStringLiteral("diskread"), tr("Reads"), blue}, {QStringLiteral("diskwrite"), tr("Writes"), green}}, RrdChart::Rate),
               new RrdChart(tr("CPU Pressure Stall"), {{QStringLiteral("pressurecpusome"), tr("Some"), yellow}, {QStringLiteral("pressurecpufull"), tr("Full"), red}}, RrdChart::Percent),
               new RrdChart(tr("IO Pressure Stall"), {{QStringLiteral("pressureiosome"), tr("Some"), yellow}, {QStringLiteral("pressureiofull"), tr("Full"), red}}, RrdChart::Percent),
               new RrdChart(tr("Memory Pressure Stall"), {{QStringLiteral("pressurememorysome"), tr("Some"), yellow}, {QStringLiteral("pressurememoryfull"), tr("Full"), red}}, RrdChart::Percent)};

    graphs_ = new QWidget;
    auto* graphs = new QVBoxLayout(graphs_);
    graphs->setContentsMargins(0, 0, 0, 0);
    graphs->addLayout(pick);
    for (RrdChart* c : charts_) graphs->addWidget(c);
    graphs_->setVisible(!guest_.isTemplate);

    auto* content = new QWidget;
    auto* layout = new QVBoxLayout(content);
    layout->setContentsMargins(0, 0, 8, 0);
    layout->addLayout(top);
    layout->addWidget(graphs_);
    layout->addStretch();
    auto* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(content);
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->addWidget(scroll);

    timer_.setInterval(5000);
    connect(&timer_, &QTimer::timeout, this, &ProxmoxSummary::refresh);
}

void ProxmoxSummary::setConfig(const QString& notes, bool unprivileged)
{
    notes_->setMarkdown(notes);
    notes_->setPlaceholderText(tr("No notes"));
    if (unprivileged_.value) unprivileged_.value->setText(unprivileged ? tr("Yes") : tr("No"));
}

void ProxmoxSummary::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    ticks_ = 0;
    refresh();
    timer_.start();
}

void ProxmoxSummary::hideEvent(QHideEvent* event)
{
    QWidget::hideEvent(event);
    timer_.stop();
}

void ProxmoxSummary::refresh()
{
    if (!client_) return;
    const QPointer<ProxmoxSummary> self = this;
    client_->call("GET", ProxmoxClient::guestPath(guest_, QStringLiteral("status/current")), {}, [self](const QByteArray& body) {
        if (self) self->showStatus(body);
    }, [self](const QString& error) {
        if (self) self->status_.value->setText(error);
    });
    if (ticks_++ % 6 == 0 && !guest_.isTemplate) loadGraphs(); // every 30 s
}

void ProxmoxSummary::loadGraphs()
{
    if (!client_) return;
    const QPointer<ProxmoxSummary> self = this;
    client_->call("GET", ProxmoxClient::guestPath(guest_, QStringLiteral("rrddata?") + timeframe_->currentData().toString()), {},
                  [self](const QByteArray& body) {
                      if (!self) return;
                      auto rrd = std::make_shared<const proxmox::Rrd>(proxmox::parseRrd(body));
                      for (RrdChart* c : self->charts_) c->setData(rrd);
                  }, [](const QString&) {});
}

void ProxmoxSummary::showStatus(const QByteArray& json)
{
    const QJsonObject o = QJsonDocument::fromJson(json).object().value(QLatin1String("data")).toObject();
    auto n = [&o](const char* key) { return o.value(QLatin1String(key)).toDouble(); };
    const QString status = o.value(QLatin1String("status")).toString(), qmp = o.value(QLatin1String("qmpstatus")).toString();
    const long long uptime = (long long)n("uptime");
    statusBox_->setTitle(uptime > 0 ? tr("%1 (Uptime: %2)").arg(QString::fromStdString(guest_.name), duration(uptime)) : QString::fromStdString(guest_.name));
    status_.value->setText(guest_.isTemplate ? tr("template") : !qmp.isEmpty() && qmp != status ? QStringLiteral("%1 (%2)").arg(status, qmp) : status);
    const QJsonObject ha = o.value(QLatin1String("ha")).toObject();
    ha_.value->setText(ha.value(QLatin1String("managed")).toInt() ? ha.value(QLatin1String("state")).toString() : tr("none"));
    cpu_.value->setText(tr("%1% of %n CPU(s)", nullptr, int(n("cpus"))).arg(n("cpu") * 100, 0, 'f', 2));
    setBar(cpu_.bar, n("cpu"), 1);
    memory_.value->setText(usage(n("mem"), n("maxmem")));
    setBar(memory_.bar, n("mem"), n("maxmem"));
    if (host_.value) host_.value->setText(proxmox::humanSize((long long)n("memhost")));
    if (swap_.value) {
        swap_.value->setText(usage(n("swap"), n("maxswap")));
        setBar(swap_.bar, n("swap"), n("maxswap"));
    }
    disk_.value->setText(n("disk") > 0 ? usage(n("disk"), n("maxdisk")) : proxmox::humanSize((long long)n("maxdisk")));
    setBar(disk_.bar, n("disk"), n("disk") > 0 ? n("maxdisk") : 0); // a VM's use isn't reported: no bar, as the web UI's

    if (status != QLatin1String("running")) return showAddresses({}, QStringLiteral("—"));
    if (!container_ && !o.value(QLatin1String("agent")).toVariant().toBool()) return showAddresses({}, tr("Guest Agent not configured"));
    if (!client_ || ticks_ % 6 != 1) return; // every 30 s
    const QPointer<ProxmoxSummary> self = this;
    client_->call("GET", ProxmoxClient::guestPath(guest_, container_ ? QStringLiteral("interfaces") : QStringLiteral("agent/network-get-interfaces")), {},
                  [self](const QByteArray& body) {
                      if (!self) return;
                      self->showAddresses(proxmox::guestNics(body), tr("No network information"));
                  }, [self, this](const QString&) {
                      if (self) showAddresses({}, container_ ? tr("No network information") : tr("Guest Agent not running"));
                  });
}

void ProxmoxSummary::showAddresses(const std::vector<proxmox::GuestNic>& nics, const QString& none)
{
    nics_ = nics;
    moreIps_->setVisible(!nics.empty());
    const QStringList ips = proxmox::defaultAddresses(nics);
    ips_.value->setText(none);
    ips_.value->setVisible(ips.isEmpty());
    if (ips == shownIps_) return; // the lines kept: a selection or hover in them stays
    shownIps_ = ips;
    QLayout* lines = ipLines_->layout();
    while (lines->count() > 0) {
        QLayoutItem* item = lines->takeAt(0);
        delete item->widget();
        delete item;
    }
    for (const QString& ip : ips) {
        auto* line = new QWidget;
        auto* layout = new QHBoxLayout(line);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(2);
        auto* address = new QLabel(ip);
        address->setTextInteractionFlags(Qt::TextSelectableByMouse);
        auto* copy = new QToolButton;
        copy->setIcon(icons::lucide("copy"));
        copy->setIconSize(QSize(14, 14));
        copy->setAutoRaise(true);
        copy->setToolTip(tr("Copy %1").arg(ip));
        connect(copy, &QToolButton::clicked, copy, [copy, ip] {
            QGuiApplication::clipboard()->setText(ip);
            QToolTip::showText(copy->mapToGlobal(QPoint(0, copy->height())), tr("Copied"), copy);
        });
        layout->addWidget(address);
        layout->addWidget(copy);
        layout->addStretch();
        lines->addWidget(line);
    }
}

void ProxmoxSummary::showNics()
{
    auto* dialog = new QDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(tr("Network Information"));
    auto* list = new QTreeWidget;
    list->setHeaderLabels({tr("Name"), tr("MAC address"), tr("IP address")});
    list->setRootIsDecorated(false);
    list->setSelectionBehavior(QAbstractItemView::SelectItems);
    for (const proxmox::GuestNic& nic : nics_) {
        auto* item = new QTreeWidgetItem(list, {nic.name, nic.mac, nic.addresses.join(QLatin1Char('\n'))});
        item->setTextAlignment(2, Qt::AlignRight | Qt::AlignVCenter);
    }
    list->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    list->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    list->header()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    list->headerItem()->setTextAlignment(2, Qt::AlignRight | Qt::AlignVCenter);
    auto* copy = new QAction(icons::lucide("copy"), tr("&Copy"), list);
    copy->setShortcut(QKeySequence::Copy);
    copy->setShortcutContext(Qt::WidgetShortcut);
    connect(copy, &QAction::triggered, list, [list] {
        if (const QTreeWidgetItem* item = list->currentItem()) QGuiApplication::clipboard()->setText(item->text(list->currentColumn()));
    });
    list->addAction(copy);
    list->setContextMenuPolicy(Qt::ActionsContextMenu);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    auto* layout = new QVBoxLayout(dialog);
    layout->addWidget(list);
    layout->addWidget(buttons);
    dialog->resize(600, 300);
    dialog->show();
}
