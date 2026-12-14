#include "app/VmView.h"
#include "app/Prompts.h"

#include "app/ConnectionStore.h"
#include "app/PanelTree.h"
#include "app/TreeRows.h"
#include "app/Icons.h"
#include "app/Look.h"
#include "app/SshServers.h"
#include "app/KvmActions.h"
#include "app/KvmGuest.h"
#include "ssh/SshTunnel.h"

#include <QAction>
#include <QComboBox>
#include <QDir>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QSettings>
#include <QLineEdit>
#include <QFormLayout>
#include <QDialogButtonBox>
#include <QDialog>
#include <QApplication>
#include <QHeaderView>
#include <QLabel>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QStandardPaths>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <tuple>

using Action = LibvirtVms::Action;
using State = LibvirtVms::State;
using Vm = LibvirtVms::Vm;

QString VmView::stateText(State s)
{
    switch (s) {
    case State::Running: return tr("Running");
    case State::Paused: return tr("Paused");
    case State::ShuttingDown: return tr("Shutting down");
    case State::ShutOff: return tr("Shut off");
    case State::Saved: return tr("Saved");
    case State::Crashed: return tr("Crashed");
    case State::Suspended: return tr("Suspended");
    case State::Other: break;
    }
    return tr("Unknown");
}

namespace {

bool powered(State s) { return s == State::Running || s == State::Paused || s == State::ShuttingDown || s == State::Suspended; }

constexpr int HostRole = Qt::UserRole + 3; // its LibvirtVms; Qt::UserRole: the VM's uuid, empty on a host row
constexpr int FoldRole = Qt::UserRole + 4; // a host row's uri
constexpr int RowRole = TreeDelegate::RowRole, ColorRole = TreeDelegate::ColorRole;
const QColor green(0x27, 0xae, 0x60), orange(0xf6, 0x74, 0x00), red(0xda, 0x44, 0x53);

LibvirtVms* hostOf(const QTreeWidgetItem* item) { return reinterpret_cast<LibvirtVms*>(item->data(0, HostRole).value<quintptr>()); }

struct SshLogin {
    QString user, host, keyFile;
    int port = 22;
};

SshLogin loginOf(const SshServer& s)
{
    const rdc::SshConnection::Params p = rdc::SshTunnel::parse(s.address().toStdString());
    return {QString::fromStdString(p.user), QString::fromStdString(p.host),
            s.auth == QLatin1String("publicKey") ? s.keyFile : QString(), p.port};
}

// qemu+ssh://[user@]host[:port]/system?keyfile=…; other query items as in `base`
QString libvirtUri(const SshLogin& login, const QString& machines, const QUrl& base)
{
    QUrlQuery query(base);
    query.removeAllQueryItems(QStringLiteral("keyfile"));
    QString key = login.keyFile.trimmed();
    if (key.startsWith(QLatin1String("~/"))) key = QDir::homePath() + key.mid(1); // libvirt doesn't expand it
    if (!key.isEmpty()) query.addQueryItem(QStringLiteral("keyfile"), key);
    QUrl url;
    url.setScheme(QStringLiteral("qemu+ssh"));
    if (!login.user.trimmed().isEmpty()) url.setUserName(login.user.trimmed()); // else qemu+ssh://@host
    url.setHost(login.host.trimmed());
    if (login.port != 22) url.setPort(login.port);
    url.setPath(QLatin1Char('/') + machines);
    url.setQuery(query);
    return url.toString(QUrl::FullyEncoded); // libvirt's parser takes no spaces
}

QString machinesOf(const QUrl& url) { return url.path() == QLatin1String("/session") ? QStringLiteral("session") : QStringLiteral("system"); }

} // namespace

VmView::VmView(QSettings* settings, QWidget* parent) : QWidget(parent), settings_(settings)
{
    tree_ = new QTreeWidget;
    tree_->setHeaderHidden(true);
    tree_->setFrameShape(QFrame::NoFrame);
    setUpPanels(tree_, new TreeDelegate(tree_));
    folding_ = new Folding(tree_, settings_, QStringLiteral("folded/kvm"), FoldRole);
    note_ = new QLabel(tr("Add a KVM host with +: libvirt over SSH (qemu+ssh://)."));
    note_->setWordWrap(true);
    note_->setContentsMargins(10, 6, 10, 6);
    note_->hide();
    search_ = filterBox([this] { rebuild(); });
    search_->setToolTip(tr("Shows the VMs whose name contains it, and all of a host whose name does"));
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    auto* searchRow = new QVBoxLayout;
    searchRow->setContentsMargins(8, 0, 6, 6);
    searchRow->addWidget(search_);
    layout->addLayout(searchRow);
    layout->addWidget(note_);
    layout->addWidget(tree_, 1);

    actions_ = makeActions(this, [this] { return std::pair<LibvirtVms*, const Vm*>(selectedHost(), selected()); });
    auto make = [this](const char* icon, const QString& text, std::function<void()> run) {
        auto* a = new QAction(icons::lucide(icon), text, this);
        connect(a, &QAction::triggered, this, run);
        return a;
    };
    addHost_ = make("plus", tr("&Add Host…"), [this] { editHost(nullptr); });
    addHost_->setToolTip(tr("A libvirt host over SSH"));
    editHost_ = make("pencil", tr("&Edit Host…"), [this] { editHost(selectedHost()); });
    removeHost_ = make("trash", tr("Re&move Host"), [this] { removeHost(selectedHost()); });
    newVm_ = make("monitor", tr("&New Virtual Machine…"), [this] {
        if (LibvirtVms* host = selectedHost()) kvm::newVm(host, this, [this, host](const std::string& uuid) { openWhenListed(host, uuid); });
    });
    newVm_->setToolTip(tr("A new virtual machine on this host, as virt-manager's wizard"));
    openHost_ = make("server", tr("&Open"), [this] {
        if (LibvirtVms* host = selectedHost()) emit hostRequested(host);
    });
    openHost_->setToolTip(tr("The host's tab: its summary, virtual networks and storage"));
    hideStopped_ = new QAction(tr("Hide &Stopped"), this);
    hideStopped_->setCheckable(true);
    hideStopped_->setChecked(settings_->value(QStringLiteral("hideStopped/kvm")).toBool());
    connect(hideStopped_, &QAction::toggled, this, [this](bool on) {
        settings_->setValue(QStringLiteral("hideStopped/kvm"), on);
        rebuild();
    });
    filter_ = menuAction("funnel", tr("Filter"), {hideStopped_}, this);
    auto separator = [this] {
        auto* s = new QAction(this);
        s->setSeparator(true);
        return s;
    };
    const Actions& a = actions_;
    rowMenus(tree_, [this] { return selected() != nullptr; },
             {a.open, separator(), a.start, a.pause, separator(), a.shutdown, a.reboot, a.save, separator(),
              a.forceOff, a.reset, separator(), a.clone, a.remove},
             {openHost_, newVm_, separator(), editHost_, removeHost_, separator(), addHost_}, {addHost_});

    connect(tree_, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem* item) {
        if (!item->data(0, Qt::UserRole).toString().isEmpty()) actions_.open->trigger();
        else foldLater(tree_, tree_->indexFromItem(item));
    });
    connect(tree_, &QTreeWidget::currentItemChanged, this, qOverload<>(&VmView::updateActions));

    const char* testUri = std::getenv("PORTAL_MUX_LIBVIRT_URI"); // test:///<file>: fake VMs for UI tests
#if defined(_WIN32) || defined(Q_OS_MACOS)
    local_ = testUri && *testUri;
#endif
    if (local_) addHost(tr("This computer"), testUri && *testUri ? testUri : "qemu:///system");
    const int n = settings_->beginReadArray(QStringLiteral("libvirtHosts"));
    std::vector<std::tuple<QString, QString, QString>> saved;
    for (int i = 0; i < n; ++i) {
        settings_->setArrayIndex(i);
        saved.emplace_back(settings_->value(QStringLiteral("name")).toString(), settings_->value(QStringLiteral("uri")).toString(),
                           settings_->value(QStringLiteral("server")).toString());
    }
    settings_->endArray();
    const std::vector<SshServer> servers = loadSshServers(settings_);
    for (const auto& [name, uri, server] : saved) {
        const auto s = std::find_if(servers.begin(), servers.end(), [&](const SshServer& s) { return s.id == server; });
        if (s == servers.end()) { // none, or removed in Settings: its last address
            if (!uri.isEmpty()) addHost(name, uri.toStdString());
            continue;
        }
        servers_[addHost(name, libvirtUri(loginOf(*s), machinesOf(QUrl(uri)), QUrl(uri)).toStdString())] = server;
    }
    rebuild();
}

QList<QAction*> VmView::titleActions() const { return {addHost_, filter_}; }

VmView::Actions VmView::makeActions(QObject* owner, const Target& target)
{
    auto make = [this, owner, target](const char* icon, const QString& text, std::function<void(LibvirtVms*, const Vm&)> run) {
        auto* a = new QAction(icons::lucide(icon), text, owner);
        connect(a, &QAction::triggered, this, [target, run] {
            const auto [host, vm] = target();
            if (host && vm) run(host, *vm);
        });
        return a;
    };
    Actions a;
    a.open = make("monitor", tr("&Open"), [this](LibvirtVms* host, const Vm& vm) { emit openRequested(host, vm.uuid); });
    a.open->setToolTip(tr("Its tab: overview, console, hardware, options, snapshots"));
    a.start = make("play", tr("&Start"), [this](LibvirtVms* host, const Vm& vm) { // Resume while paused, as virt-manager's Run
        act(host, vm, LibvirtVms::allowed(Action::Resume, vm.state) ? Action::Resume : Action::Start);
    });
    auto control = [this](Action action) { return [this, action](LibvirtVms* host, const Vm& vm) { act(host, vm, action); }; };
    a.pause = make("pause", tr("&Pause"), control(Action::Pause));
    a.shutdown = make("power", tr("Shut &Down"), control(Action::Shutdown));
    a.shutdown->setToolTip(tr("Asks the guest system to shut down"));
    a.reboot = make("rotate-cw", tr("&Reboot"), control(Action::Reboot));
    a.save = make("save", tr("Sa&ve"), control(Action::Save));
    a.save->setToolTip(tr("Saves its memory to disk and stops it; Start continues where it was"));
    a.forceOff = make("power-off", tr("Force &Off"), control(Action::ForceOff));
    a.reset = make("rotate-ccw", tr("R&eset"), control(Action::Reset));
    a.clone = make("copy", tr("&Clone…"), [this](LibvirtVms* host, const Vm& vm) { kvm::cloneVm(host, vm.uuid, this); });
    a.clone->setToolTip(tr("A copy with its own disks, MAC addresses and UUID; while it is off or paused"));
    a.remove = make("trash", tr("&Delete…"), [this](LibvirtVms* host, const Vm& vm) { kvm::deleteVm(host, vm.uuid, this); });
    a.remove->setToolTip(tr("Its definition, and the disks you tick"));
    return a;
}

VmConsole* VmView::console(LibvirtVms* host, const std::string& uuid, VmConsole::Open openDisplay, bool serial)
{
    auto find = [host, uuid]() -> const Vm* {
        const auto& vms = host->vms();
        const auto it = std::find_if(vms.begin(), vms.end(), [&](const Vm& v) { return v.uuid == uuid; });
        return it == vms.end() ? nullptr : &*it;
    };
    auto status = [host, find, serial]() -> std::optional<VmConsole::Status> {
        const Vm* vm = find();
        if (!vm) return host->connected() ? std::nullopt : std::optional(VmConsole::Status{.known = false});
        VmConsole::Status s;
        s.name = QString::fromStdString(vm->name);
        s.state = stateText(vm->state);
        const bool control = host->connected() && !host->readOnly();
        switch (vm->state) {
        case State::ShutOff: s.text = tr("Shut off. The button starts it."); break;
        case State::Saved: s.text = tr("Saved. The button starts it where it was."); break;
        case State::Crashed: s.text = tr("Crashed. The button starts it again."); break;
        case State::ShuttingDown: s.text = tr("Shutting down…"); break;
        default: s.text = tr("%1, without a SPICE or VNC display on the network.").arg(stateText(vm->state)); break;
        }
        if (!control) s.text = tr("Read-only access to libvirt: it cannot be started from here.");
        s.startable = control && LibvirtVms::allowed(Action::Start, vm->state);
        if (serial) s.display = vm->state == State::Running || vm->state == State::Paused ? QStringLiteral("serial") : QString();
        else if (const auto& d = vm->display)
            s.display = QStringLiteral("%1:%2:%3:%4").arg(QString::fromStdString(d->host)).arg(d->port)
                            .arg(QString::fromStdString(d->option("tlsPort")), QString::fromStdString(d->password));
        return s;
    };
    auto* console = new VmConsole(status, [host, uuid] { host->control(uuid, Action::Start); }, std::move(openDisplay));
    if (const Vm* vm = find()) console->setWindowTitle(QString::fromStdString(vm->name));
    connect(host, &LibvirtVms::changed, console, &VmConsole::follow);
    connect(host, &QObject::destroyed, console, &VmConsole::closeRequested); // its host was removed
    connect(host, &LibvirtVms::failed, console, [console, uuid](const QString& failed) { // the error itself: this view's dialog
        if (failed.toStdString() == uuid) console->startFailed();
    });
    return console;
}

KvmGuest* VmView::guestTab(LibvirtVms* host, const std::string& uuid, GuestTab::MakeConsole makeConsole)
{
    auto find = [host, uuid]() -> const Vm* {
        const auto& vms = host->vms();
        const auto it = std::find_if(vms.begin(), vms.end(), [&](const Vm& v) { return v.uuid == uuid; });
        return it == vms.end() ? nullptr : &*it;
    };
    if (!find()) return nullptr;
    auto* tab = new KvmGuest(host, uuid, std::move(makeConsole));
    connect(host, &QObject::destroyed, tab, &QObject::deleteLater); // its host was removed
    connect(host, &LibvirtVms::changed, tab, [host, find, tab] {
        if (host->connected() && !find()) tab->deleteLater(); // it was undefined
    });
    const Actions a = makeActions(tab, [host, find] { return std::pair<LibvirtVms*, const Vm*>(host, find()); });
    auto line = [tab] { // the row menu's groups
        auto* s = new QAction(tab);
        s->setSeparator(true);
        return s;
    };
    tab->addActions({a.start, a.pause, line(), a.shutdown, a.reboot, a.save, line(), a.forceOff, a.reset, line(), a.clone, a.remove});
    auto update = [this, a, host, find] { updateActions(a, host, find()); };
    connect(host, &LibvirtVms::changed, tab, update);
    update();
    return tab;
}

LibvirtVms* VmView::addHost(const QString& name, const std::string& uri)
{
    auto* host = new LibvirtVms(name, uri, this);
    hosts_.push_back(host);
    connect(host, &LibvirtVms::changed, this, &VmView::rebuild);
    connect(host, &LibvirtVms::changed, this, &VmView::vmsChanged);
    connect(host, &LibvirtVms::statsChanged, this, &VmView::rebuild); // its CPU graphs
    connect(host, &LibvirtVms::failed, this, [this](const QString&, const QString& name, const QString& text) {
        QMessageBox::warning(this, tr("Virtual machine"), name.isEmpty() ? text : tr("%1: %2").arg(name, text));
    });
    return host;
}

void VmView::putHost(LibvirtVms* old, const QString& name, const std::string& uri, const QString& server)
{
    const auto at = std::find(hosts_.begin(), hosts_.end(), old) - hosts_.begin();
    LibvirtVms* host = addHost(name, uri);
    if (!server.isEmpty()) servers_[host] = server;
    if (old) { // in its place; its consoles close with it
        std::rotate(hosts_.begin() + at, hosts_.end() - 1, hosts_.end());
        std::erase(hosts_, old);
        servers_.erase(old);
        delete old;
    }
    save();
    rebuild();
}

void VmView::reloadServers()
{
    const std::vector<SshServer> servers = loadSshServers(settings_);
    for (LibvirtVms* host : std::vector(hosts_)) {
        const auto linked = servers_.find(host);
        if (linked == servers_.end()) continue;
        const auto s = std::find_if(servers.begin(), servers.end(), [&](const SshServer& s) { return s.id == linked->second; });
        if (s == servers.end()) { // removed: its last address stays
            servers_.erase(linked);
            continue;
        }
        const QUrl uri(host->uri());
        if (const QString now = libvirtUri(loginOf(*s), machinesOf(uri), uri); now != host->uri())
            putHost(host, host->name(), now.toStdString(), s->id);
    }
    save();
}

void VmView::save() const
{
    settings_->remove(QStringLiteral("libvirtHosts"));
    const size_t first = local_ ? 1 : 0;
    settings_->beginWriteArray(QStringLiteral("libvirtHosts"), int(hosts_.size() - first));
    for (size_t i = first; i < hosts_.size(); ++i) {
        settings_->setArrayIndex(int(i - first));
        settings_->setValue(QStringLiteral("name"), hosts_[i]->name());
        settings_->setValue(QStringLiteral("uri"), hosts_[i]->uri());
        if (const auto server = servers_.find(hosts_[i]); server != servers_.end()) settings_->setValue(QStringLiteral("server"), server->second);
    }
    settings_->endArray();
}

void VmView::editHost(LibvirtVms* host)
{
    if (host && !host->remote()) return;
    const QUrl old(host ? host->uri() : QString());
    QDialog dialog(this);
    dialog.setWindowTitle(host ? tr("Edit libvirt Host") : tr("Add libvirt Host"));
    auto* name = new QLineEdit(host ? host->name() : QString());
    auto* server = new QComboBox;
    auto* hostName = new QLineEdit(old.host());
    auto* port = new QSpinBox;
    port->setRange(1, 65535);
    port->setValue(old.port(22));
    auto* user = new QLineEdit(old.userName());
    auto* keyFile = new QLineEdit(QUrlQuery(old).queryItemValue(QStringLiteral("keyfile"), QUrl::FullyDecoded));
    auto* browse = new QPushButton(tr("Browse…"));
    auto* keyRow = new QWidget;
    auto* keyLayout = new QHBoxLayout(keyRow);
    keyLayout->setContentsMargins(0, 0, 0, 0);
    keyLayout->addWidget(keyFile, 1);
    keyLayout->addWidget(browse);
    auto* machines = new QComboBox;
    machines->addItem(tr("System"), QStringLiteral("system"));
    machines->setItemData(0, tr("The machines libvirt runs for the whole host (/system)"), Qt::ToolTipRole);
    machines->addItem(tr("User session"), QStringLiteral("session"));
    machines->setItemData(1, tr("The user's own machines, run as that user (/session)"), Qt::ToolTipRole);
    machines->setCurrentIndex(machines->findData(machinesOf(old)));
    auto* address = new QLineEdit;
    address->setReadOnly(true);
    auto* form = new QFormLayout;
    auto* layout = new QVBoxLayout(&dialog); // before hints are shown: a widget without a parent would be a window
    layout->addLayout(form);
    QLabel* nameHint = look::hintedRow(form, tr("&Name:"), name).hint;
    QLabel* serverHint = look::hintedRow(form, tr("&SSH server:"), server).hint;
    look::hintedRow(form, tr("&Host:"), hostName,
                    tr("A host name, an address or a Host of ~/.ssh/config. Its key must be known here: ssh to it once."));
    form->addRow(tr("&Port:"), port);
    look::hintedRow(form, tr("&User name:"), user,
                    tr("Leave empty for your user name on this computer. It must be allowed to use libvirt there: in the libvirt group."));
    QLabel* keyLabel = look::hintedRow(form, tr("Private &key:"), keyRow,
                                       tr("Leave empty for your SSH agent and ~/.ssh default keys. libvirt can't type a passphrase: "
                                          "use a key without one, or one in your SSH agent."))
                           .label;
    keyLabel->setBuddy(keyFile);
    form->addRow(tr("&Machines:"), machines);
    look::hintedRow(form, tr("&Address:"), address, tr("Made of the fields above."));
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QPushButton* ok = buttons->button(QDialogButtonBox::Ok);

    std::vector<SshServer> servers;
    auto chosen = [&]() -> const SshServer* {
        const QString id = server->currentData().toString();
        const auto s = std::find_if(servers.begin(), servers.end(), [&](const SshServer& s) { return s.id == id; });
        return id.isEmpty() || s == servers.end() ? nullptr : &*s;
    };
    auto useServer = [&] { // its login in the fields, not editable here
        const SshServer* s = chosen();
        if (s) {
            const SshLogin login = loginOf(*s);
            hostName->setText(login.host);
            port->setValue(login.port);
            user->setText(login.user);
            keyFile->setText(login.keyFile);
        }
        for (QWidget* w : {static_cast<QWidget*>(hostName), static_cast<QWidget*>(port), static_cast<QWidget*>(user), keyRow}) w->setEnabled(!s);
        look::setHint(nameHint, s ? tr("Leave empty to show the server's name.") : tr("Leave empty to show the host."));
        look::setHint(serverHint, s && s->auth != QLatin1String("publicKey")
                                      ? tr("This server logs in with a password, which libvirt can't type: it tries your SSH agent "
                                           "and ~/.ssh default keys instead.")
                                      : QString());
        if (dialog.isVisible()) dialog.resize(dialog.width(), dialog.layout()->totalHeightForWidth(dialog.width())); // the hint's lines
    };
    SshServersRefill fill = [&](const QString& select, const std::vector<SshServer>& list) {
        servers = list;
        {
            const QSignalBlocker block(server);
            server->clear();
            server->addItem(tr("None: the fields below"), QString());
            for (const SshServer& s : servers) server->addItem(icons::lucide("server"), s.name + QStringLiteral("  (") + s.address() + QLatin1Char(')'), s.id);
            offerNewSshServer(server, fill);
            server->setCurrentIndex(std::max(0, server->findData(select)));
        }
        useServer();
    };
    const auto linked = servers_.find(host);
    fill(linked != servers_.end() ? linked->second : QString(), loadSshServers(settings_));
    connect(server, &QComboBox::currentIndexChanged, &dialog, useServer);
    auto update = [&] {
        const bool any = !hostName->text().trimmed().isEmpty();
        address->setText(any ? libvirtUri({user->text(), hostName->text(), keyFile->text(), port->value()}, machines->currentData().toString(), old) : QString());
        address->setCursorPosition(0);
        ok->setEnabled(any);
    };
    for (QLineEdit* e : {hostName, user, keyFile}) connect(e, &QLineEdit::textChanged, &dialog, update);
    connect(port, &QSpinBox::valueChanged, &dialog, update);
    connect(machines, &QComboBox::currentIndexChanged, &dialog, update);
    connect(browse, &QPushButton::clicked, &dialog, [&] {
        const QString path = QFileDialog::getOpenFileName(&dialog, tr("Private Key"), keyFile->text().isEmpty() ? QDir::homePath() + QStringLiteral("/.ssh") : keyFile->text());
        if (!path.isEmpty()) keyFile->setText(path);
    });
    update();
    layout->addWidget(buttons);
    dialog.resize(560, std::max(dialog.sizeHint().height(), dialog.heightForWidth(560))); // the hints wrapped
    if (dialog.exec() != QDialog::Accepted) return;
    const SshServer* s = chosen();
    const QString title = !name->text().trimmed().isEmpty() ? name->text().trimmed() : s ? s->name : hostName->text().trimmed();
    putHost(host, title, address->text().toStdString(), s ? s->id : QString());
}

void VmView::removeHost(LibvirtVms* host, bool ask)
{
    if (!host || !host->remote()) return;
    if (ask) {
        if (!prompts::confirm(this, tr("Remove Host"),
                              tr("Remove \"%1\" from the list? Nothing changes on the host; its open consoles close.").arg(host->name()), tr("&Remove")))
            return;
    }
    std::erase(hosts_, host);
    servers_.erase(host);
    delete host;
    save();
    rebuild();
}

LibvirtVms* VmView::selectedHost() const
{
    const QTreeWidgetItem* item = tree_->currentItem();
    LibvirtVms* host = item ? hostOf(item) : nullptr;
    return std::find(hosts_.begin(), hosts_.end(), host) != hosts_.end() ? host : nullptr; // its rows outlive it until rebuild()
}

const Vm* VmView::selected() const
{
    const QTreeWidgetItem* item = tree_->currentItem();
    LibvirtVms* host = selectedHost();
    if (!item || !host) return nullptr;
    const std::string uuid = item->data(0, Qt::UserRole).toString().toStdString();
    for (const Vm& vm : host->vms())
        if (vm.uuid == uuid) return &vm;
    return nullptr;
}

static QString hostState(const LibvirtVms* host)
{
    if (host->connecting() && !host->connected()) return VmView::tr("Connecting…");
    if (!host->connected()) return VmView::tr("Not reachable");
    if (host->readOnly()) return VmView::tr("Read-only");
    return {};
}

void VmView::rebuild()
{
    const Rebuild quiet(tree_);
    const Vm* current = selected();
    const std::string keep = current ? current->uuid : std::string();
    LibvirtVms* keepHost = selectedHost();
    tree_->clear();
    const QString find = search_->text().trimmed();
    auto hit = [&find](const QString& text) { return !find.isEmpty() && text.contains(find, Qt::CaseInsensitive); };
    const bool hide = hideStopped_->isChecked();
    filter_->setIcon(hide ? icons::lucide("funnel", QPalette::Highlight) : icons::lucide("funnel")); // tinted while VMs are hidden
    filter_->setToolTip(hide ? tr("Filter: the stopped VMs are hidden") : tr("Filter"));
    const QColor grey = palette().color(QPalette::Disabled, QPalette::Text);
    for (LibvirtVms* host : hosts_) {
        auto* parent = new QTreeWidgetItem(tree_, {host->name()}); // drawn by TreeDelegate; the text for type-ahead
        TreeRow header{TreeRow::Header, "server", host->name()};
        header.mark = host->connected() ? (host->readOnly() ? orange : green) : host->connecting() ? grey : red;
        parent->setData(0, RowRole, QVariant::fromValue(header));
        parent->setData(0, HostRole, QVariant::fromValue(quintptr(host)));
        parent->setData(0, FoldRole, host->uri());
        const QString tip = host->uri() + (host->lastError().isEmpty() ? QString() : QLatin1Char('\n') + host->lastError());
        parent->setToolTip(0, tip);
        if (host == keepHost && keep.empty()) tree_->setCurrentItem(parent);
        const bool none = std::none_of(host->vms().begin(), host->vms().end(), [&](const Vm& vm) { return !hide || powered(vm.state); });
        const QString state = hostState(host);
        const QString hint = !host->connected() && !host->connecting() ? tr("%1 · Trying again every 5 seconds").arg(state)
                             : !host->connected()                      ? state
                             : host->vms().empty()                     ? tr("No virtual machines")
                             : none && find.isEmpty()                  ? tr("No running virtual machines")
                             : host->readOnly()                        ? tr("Read-only: listed only")
                                                                       : QString();
        if (!hint.isEmpty()) {
            auto* item = new QTreeWidgetItem(parent, {hint});
            item->setData(0, HostRole, QVariant::fromValue(quintptr(host)));
            item->setData(0, ColorRole, host->connected() ? (host->readOnly() ? orange : grey) : host->connecting() ? grey : red);
            item->setToolTip(0, tip);
        }
        const bool hostHit = hit(host->name());
        for (const Vm& vm : host->vms()) {
            const QString name = QString::fromStdString(vm.name);
            if (hide && !powered(vm.state)) continue;
            if (!find.isEmpty() && !hostHit && !hit(name)) continue;
            auto* item = new QTreeWidgetItem(parent, {name});
            item->setData(0, Qt::UserRole, QString::fromStdString(vm.uuid));
            item->setData(0, HostRole, QVariant::fromValue(quintptr(host)));
            const bool running = vm.state == State::Running;
            const bool busy = vm.state == State::Paused || vm.state == State::ShuttingDown || vm.state == State::Suspended;
            TreeRow row{TreeRow::Item, "monitor", name, {}, !powered(vm.state)};
            switch (vm.state) {
            case State::Running: row.state = "play"; break;
            case State::Paused:
            case State::Suspended: row.state = "pause"; break;
            case State::ShuttingDown: row.state = "hourglass"; break;
            case State::Saved: row.state = "moon"; break;
            case State::ShutOff: row.state = "square"; break;
            case State::Crashed: row.state = "triangle-alert"; break;
            case State::Other: row.state = "circle-question-mark"; break;
            }
            row.mark = running ? green : busy ? orange : vm.state == State::Crashed || vm.state == State::Other ? red : grey;
            row.graph = running;
            if (const std::deque<float>* cpu = host->cpu(vm.uuid); cpu && running) row.cpu.assign(cpu->begin(), cpu->end());
            item->setData(0, RowRole, QVariant::fromValue(row));
            QString vmTip = name + QLatin1Char('\n') + stateText(vm.state);
            if (const auto& d = vm.display)
                vmTip += QStringLiteral("\n%1://%2:%3").arg(QLatin1String(protocolName(d->protocol)), QString::fromStdString(d->host))
                             .arg(d->port > 0 ? d->port : d->number("tlsPort"));
            if (running) vmTip += QLatin1Char('\n') + tr("The graph: its CPU use over the last 80 seconds");
            item->setToolTip(0, vmTip);
            if (host == keepHost && vm.uuid == keep) tree_->setCurrentItem(item);
        }
        if (!find.isEmpty() && !hostHit && parent->childCount() == 0 && host->connected()) {
            delete parent;
            continue;
        }
        if (find.isEmpty()) folding_->apply(parent);
        else { // all open while filtering, the folds kept for after
            const QSignalBlocker blocker(tree_);
            parent->setExpanded(true);
        }
    }
    if (!tree_->currentItem() && tree_->topLevelItemCount()) tree_->setCurrentItem(tree_->topLevelItem(0));
    note_->setVisible(hosts_.empty());
    updateActions();
}

void VmView::updateActions()
{
    LibvirtVms* host = selectedHost();
    const Vm* vm = selected();
    updateActions(actions_, host, vm);
    const bool remoteRow = host && host->remote() && !vm;
    newVm_->setEnabled(host && host->connected() && !host->readOnly());
    openHost_->setEnabled(host && host->connected());
    editHost_->setEnabled(remoteRow);
    removeHost_->setEnabled(remoteRow);
}

void VmView::updateActions(const Actions& a, LibvirtVms* host, const Vm* vm) const
{
    const bool control = vm && host && host->connected() && !host->readOnly();
    const State s = vm ? vm->state : State::Other;
    auto allowed = [&](Action a) { return control && LibvirtVms::allowed(a, s); };
    const bool resume = LibvirtVms::allowed(Action::Resume, s);
    a.start->setText(resume ? tr("&Resume") : tr("&Start"));
    a.start->setEnabled(allowed(Action::Start) || allowed(Action::Resume));
    a.pause->setEnabled(allowed(Action::Pause));
    a.shutdown->setEnabled(allowed(Action::Shutdown));
    a.reboot->setEnabled(allowed(Action::Reboot));
    a.save->setEnabled(allowed(Action::Save));
    a.forceOff->setEnabled(allowed(Action::ForceOff));
    a.reset->setEnabled(allowed(Action::Reset));
    a.open->setEnabled(vm);
    a.clone->setEnabled(control && (!powered(s) || s == State::Paused));
    a.remove->setEnabled(control);
}

void VmView::openWhenListed(LibvirtVms* host, const std::string& uuid)
{
    auto listed = [host, uuid] { return std::any_of(host->vms().begin(), host->vms().end(), [&](const Vm& v) { return v.uuid == uuid; }); };
    if (listed()) return emit openRequested(host, uuid);
    auto* once = new QObject(this);
    connect(host, &LibvirtVms::changed, once, [this, host, uuid, listed, once] {
        if (!listed()) return;
        once->deleteLater();
        emit openRequested(host, uuid);
    });
    QTimer::singleShot(10000, once, &QObject::deleteLater); // never listed: given up
}

void VmView::act(LibvirtVms* host, const Vm& vm, Action action)
{
    const QString name = QString::fromStdString(vm.name);
    const std::string uuid = vm.uuid; // vm may be gone after the question below
    if (action == Action::ForceOff || action == Action::Reset) {
        const bool off = action == Action::ForceOff;
        if (!prompts::confirm(this, off ? tr("Force Off") : tr("Reset"),
                              off ? tr("Force off \"%1\"? It is like pulling the power plug: unsaved work in it is lost.").arg(name)
                                  : tr("Reset \"%1\"? It is like pressing its reset button: unsaved work in it is lost.").arg(name),
                              off ? tr("&Force Off") : tr("R&eset"), QStyle::SP_MessageBoxWarning))
            return;
    }
    host->control(uuid, action);
}

