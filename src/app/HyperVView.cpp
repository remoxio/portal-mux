#include "app/HyperVView.h"
#include "app/TreeRows.h"
#include "app/Prompts.h"

#include "app/Icons.h"
#include "app/GuestCharts.h"
#include "app/Look.h"
#include "app/PanelTree.h"
#include "app/Secrets.h"
#include "app/SshServers.h"

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QSignalBlocker>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>

using hyperv::Action;
using hyperv::State;
using hyperv::Vm;
using Status = HyperVHost::Status;

QString HyperVView::stateText(State s)
{
    switch (s) {
    case State::Running: return tr("Running");
    case State::Off: return tr("Off");
    case State::Saved: return tr("Saved");
    case State::Paused: return tr("Paused");
    case State::Starting: return tr("Starting");
    case State::Stopping: return tr("Shutting down");
    case State::Saving: return tr("Saving");
    case State::Pausing: return tr("Pausing");
    case State::Resuming: return tr("Resuming");
    case State::Resetting: return tr("Resetting");
    case State::Other: break;
    }
    return tr("Unknown");
}

namespace {

// Breeze: positive, neutral, focus; dimmed text
QColor stateColor(State s, const QPalette& palette)
{
    switch (s) {
    case State::Running: return QColor(0x27, 0xae, 0x60);
    case State::Paused:
    case State::Pausing:
    case State::Resuming:
    case State::Starting:
    case State::Stopping:
    case State::Resetting: return QColor(0xf6, 0x74, 0x00);
    case State::Saved:
    case State::Saving: return QColor(0x3d, 0xae, 0xe9);
    default: return palette.color(QPalette::Disabled, QPalette::Text);
    }
}

const char* stateGlyph(State s)
{
    switch (s) {
    case State::Running:
    case State::Resuming: return "play";
    case State::Paused:
    case State::Pausing: return "pause";
    case State::Starting:
    case State::Stopping:
    case State::Resetting: return "power";
    case State::Saved:
    case State::Saving: return "save";
    default: return nullptr;
    }
}

bool active(State s) { return s != State::Off && s != State::Saved && s != State::Other; }

constexpr int HostRole = Qt::UserRole + 3; // the SSH server's id; Qt::UserRole: the VM's id, empty on other rows
constexpr int RowRole = TreeDelegate::RowRole, ColorRole = TreeDelegate::ColorRole;
const QColor green(0x27, 0xae, 0x60), red(0xda, 0x44, 0x53);

} // namespace

HyperVView::HyperVView(QSettings* settings, QString configDir, QWidget* parent)
    : QWidget(parent), settings_(settings), configDir_(std::move(configDir))
{
    tree_ = new QTreeWidget;
    tree_->setHeaderHidden(true);
    tree_->setFrameShape(QFrame::NoFrame);
    setUpPanels(tree_, new TreeDelegate(tree_));
    folding_ = new Folding(tree_, settings_, QStringLiteral("folded/hyperv"), HostRole);
    note_ = new QLabel(tr("Add a Hyper-V host with +: a server of Settings → SSH Servers, with an administrator's account."));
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

    auto make = [this](const char* icon, const QString& text, std::function<void()> run) {
        auto* a = new QAction(icons::lucide(icon), text, this);
        connect(a, &QAction::triggered, this, run);
        return a;
    };
    actions_ = makeActions(this, [this] { return std::pair<HyperVHost*, const Vm*>(selectedHost(), selected()); });
    const Actions& a = actions_;
    addHost_ = make("plus", tr("&Add Host…"), [this] { addHost(); });
    addHost_->setToolTip(tr("A Hyper-V host from Settings → SSH Servers"));
    removeHost_ = make("trash", tr("Re&move Host"), [this] { removeHost(selectedHost()); });
    hideStopped_ = hideStoppedAction(this, settings_, QStringLiteral("hideStopped/hyperv"), [this] { rebuild(); });
    filter_ = menuAction("funnel", tr("Filter"), {hideStopped_}, this);
    auto separator = [this] {
        auto* s = new QAction(this);
        s->setSeparator(true);
        return s;
    };
    rowMenus(tree_, [this] { return selected() != nullptr; },
             {a.open, separator(), a.start, a.pause, separator(), a.shutdown, a.reboot, a.save, separator(), a.turnOff, a.reset},
             {removeHost_, separator(), addHost_}, {addHost_});

    connect(tree_, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem* item) {
        if (!item->data(0, Qt::UserRole).toString().isEmpty()) return actions_.open->trigger();
        if (!item->parent()) return foldLater(tree_, tree_->indexFromItem(item));
        HyperVHost* host = selectedHost(); // a hint row
        if (!host) return;
        if (host->status() == Status::LoginFailed) {
            connectHost(host->server().id);
        } else if (host->status() == Status::Unreachable) {
            host->reconnect();
        } else if (host->status() == Status::NoModule) {
            QMessageBox box(QMessageBox::Question, tr("Hyper-V PowerShell Module"),
                            tr("Install Hyper-V's PowerShell module on \"%1\"? It is a Windows feature (Hyper-V-PowerShell); "
                               "it takes a minute or two and needs no restart.").arg(host->server().name),
                            QMessageBox::Yes | QMessageBox::No, this);
            box.setOption(QMessageBox::Option::DontUseNativeDialog); // KDE's box: Enter presses the first button
            if (box.exec() != QMessageBox::Yes) return;
            host->installModule();
            emit message(tr("Installing Hyper-V's PowerShell module on %1…").arg(host->server().name));
        }
    });
    connect(tree_, &QTreeWidget::currentItemChanged, this, qOverload<>(&HyperVView::updateActions));

    const int n = settings_->beginReadArray(QStringLiteral("hypervHosts"));
    for (int i = 0; i < n; ++i) {
        settings_->setArrayIndex(i);
        if (const QString id = settings_->value(QStringLiteral("server")).toString(); !id.isEmpty() && !ids_.contains(id)) ids_ << id;
    }
    settings_->endArray();
    reloadServers();
    for (const QString& id : std::as_const(ids_)) connectHost(id);
}

QList<QAction*> HyperVView::titleActions() const { return {addHost_, filter_}; }

HyperVView::Actions HyperVView::makeActions(QObject* owner, const Target& target)
{
    auto make = [this, owner, target](const char* icon, const QString& text, std::function<void(HyperVHost*, const Vm&)> run) {
        auto* a = new QAction(icons::lucide(icon), text, owner);
        connect(a, &QAction::triggered, this, [target, run] {
            const auto [host, vm] = target();
            if (host && vm) run(host, *vm);
        });
        return a;
    };
    auto control = [this](Action action) { return [this, action](HyperVHost* host, const Vm& vm) { act(host, vm, action); }; };
    Actions a;
    a.open = make("monitor", tr("&Open"), [this](HyperVHost* host, const Vm& vm) { emit openRequested(host->server().id, vm.id); });
    a.open->setToolTip(tr("Its tab: the console, or a power button while it is off"));
    a.start = make("play", tr("&Start"), [this](HyperVHost* host, const Vm& vm) {
        act(host, vm, hyperv::allowed(Action::Resume, vm.state) ? Action::Resume : Action::Start);
    });
    a.pause = make("pause", tr("&Pause"), control(Action::Pause));
    a.shutdown = make("power", tr("Shut &Down"), control(Action::Shutdown));
    a.shutdown->setToolTip(tr("Asks the guest system to shut down (needs Hyper-V's integration services in it)"));
    a.reboot = make("rotate-cw", tr("&Restart"), control(Action::Reboot));
    a.save = make("save", tr("Sa&ve"), control(Action::Save));
    a.save->setToolTip(tr("Saves its memory to disk and stops it; Start continues where it was"));
    a.turnOff = make("power-off", tr("&Turn Off"), control(Action::TurnOff));
    a.reset = make("rotate-ccw", tr("R&eset"), control(Action::Reset));
    return a;
}

std::pair<HyperVHost*, const Vm*> HyperVView::find(const QString& hostId, const std::string& vmId) const
{
    const auto host = hosts_.find(hostId);
    if (host == hosts_.end()) return {nullptr, nullptr};
    for (const Vm& vm : host->second->vms())
        if (vm.id == vmId) return {host->second, &vm};
    return {host->second, nullptr};
}

VmConsole* HyperVView::console(const QString& hostId, const std::string& vmId, std::function<void(VmConsole*, const rdc::Connection&)> open)
{
    const auto [host, vm] = find(hostId, vmId);
    if (!host || !vm) return nullptr;
    auto status = [this, hostId, vmId]() -> std::optional<VmConsole::Status> {
        if (!ids_.contains(hostId)) return std::nullopt; // its host was removed
        const auto [host, vm] = find(hostId, vmId);
        if (!vm) return host && host->status() == Status::Connected ? std::nullopt : std::optional(VmConsole::Status{.known = false});
        VmConsole::Status s;
        s.name = QString::fromStdString(vm->name);
        s.state = stateText(vm->state);
        switch (vm->state) {
        case State::Off: s.text = tr("Off. The button starts it."); break;
        case State::Saved: s.text = tr("Saved. The button starts it where it was."); break;
        default: s.text = s.state; break;
        }
        s.startable = host->status() == Status::Connected && hyperv::allowed(Action::Start, vm->state);
        if (vm->state == State::Running || vm->state == State::Paused) s.display = QStringLiteral("running");
        return s;
    };
    auto start = [this, hostId, vmId] {
        if (const auto [host, vm] = find(hostId, vmId); host && vm) host->control(vm->id, Action::Start);
    };
    auto openDisplay = [this, hostId, vmId, open = std::move(open)](VmConsole* console) {
        if (const auto [host, vm] = find(hostId, vmId); host && vm) open(console, connection(host, *vm));
    };
    auto* console = new VmConsole(status, start, openDisplay);
    console->setWindowTitle(QString::fromStdString(vm->name));
    connect(this, &HyperVView::changed, console, &VmConsole::follow);
    connect(this, &HyperVView::hostFailed, console, [console, hostId](const QString& id) {
        if (id == hostId) console->startFailed();
    });
    const Actions a = makeActions(console, [this, hostId, vmId] { return find(hostId, vmId); });
    console->addAction(menuAction("power", tr("Power"), {a.start, a.pause, nullptr, a.shutdown, a.reboot, a.save, nullptr, a.turnOff, a.reset}, console));
    auto update = [this, a, hostId, vmId] {
        const auto [host, vm] = find(hostId, vmId);
        updateActions(a, host, vm);
    };
    connect(this, &HyperVView::changed, console, update);
    update();
    return console;
}

void HyperVView::save() const
{
    settings_->remove(QStringLiteral("hypervHosts"));
    settings_->beginWriteArray(QStringLiteral("hypervHosts"), int(ids_.size()));
    for (int i = 0; i < ids_.size(); ++i) {
        settings_->setArrayIndex(i);
        settings_->setValue(QStringLiteral("server"), ids_[i]);
    }
    settings_->endArray();
}

void HyperVView::connectHost(const QString& id)
{
    const auto server = findSshServer(settings_, id);
    if (!server) return;
    auto create = [this, server = *server](const QString& password) {
        if (!ids_.contains(server.id)) return; // removed meanwhile
        if (const auto old = hosts_.find(server.id); old != hosts_.end()) {
            delete old->second;
            hosts_.erase(old);
        }
        auto* host = new HyperVHost(server, password, (configDir_ + QStringLiteral("/known_hosts")).toStdString(), this, this);
        hosts_[server.id] = host;
        connect(host, &HyperVHost::changed, this, [this, host] { hostChanged(host); });
        connect(host, &HyperVHost::failed, this, [this, host](const QString& text) {
            emit hostFailed(host->server().id);
            QMessageBox::warning(this, tr("Hyper-V"), tr("%1: %2").arg(host->server().name, text));
        });
        rebuild();
    };
    if (server->auth == QLatin1String("password")) secrets::read(sshServerSecret(id), this, create);
    else create({});
}

void HyperVView::reloadServers()
{
    for (const QString& id : QStringList(ids_)) {
        const auto server = findSshServer(settings_, id);
        const auto host = hosts_.find(id);
        if (!server) {
            ids_.removeAll(id);
            if (host != hosts_.end()) {
                delete host->second;
                hosts_.erase(host);
            }
            continue;
        }
        if (host == hosts_.end()) continue; // its password is still being read
        const SshServer& s = host->second->server();
        if (s.name != server->name || s.host != server->host || s.user != server->user || s.auth != server->auth || s.keyFile != server->keyFile)
            connectHost(id);
    }
    save();
    rebuild();
}

void HyperVView::addHost()
{
    QDialog dialog(this);
    dialog.setWindowTitle(tr("Add Hyper-V Host"));
    auto* server = new QComboBox;
    server->setSizeAdjustPolicy(QComboBox::AdjustToContents); // refilled after New SSH Server…
    SshServersRefill fill = [&](const QString& select, const std::vector<SshServer>& servers) {
        server->clear();
        for (const SshServer& s : servers)
            if (!ids_.contains(s.id)) server->addItem(icons::lucide("server"), s.name + QStringLiteral("  (") + s.address() + QLatin1Char(')'), s.id);
        offerNewSshServer(server, fill);
        const int chosen = server->findData(select);
        server->setCurrentIndex(chosen >= 0 ? chosen : 0); // else the first server, or New SSH Server… while there is none
    };
    fill({}, loadSshServers(settings_));
    auto* form = new QFormLayout;
    look::hintedRow(form, tr("&SSH server:"), server,
                    tr("Portal Mux runs PowerShell on it over SSH: it needs OpenSSH Server (an optional feature of Windows), "
                       "and the account must be an administrator or in Hyper-V Administrators."));
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QPushButton* ok = buttons->button(QDialogButtonBox::Ok);
    auto validate = [server, ok] { ok->setEnabled(!server->currentData().toString().isEmpty()); };
    connect(server, &QComboBox::currentIndexChanged, &dialog, validate);
    validate();
    auto* layout = new QVBoxLayout(&dialog);
    layout->addLayout(form);
    layout->addWidget(buttons);
    dialog.resize(520, std::max(dialog.sizeHint().height(), dialog.heightForWidth(520))); // the hint wrapped
    if (dialog.exec() != QDialog::Accepted) return;
    const QString id = server->currentData().toString();
    ids_ << id;
    save();
    connectHost(id);
}

void HyperVView::removeHost(HyperVHost* host)
{
    if (!host) return;
    if (!prompts::confirm(this, tr("Remove Host"),
                          tr("Remove \"%1\" from the list? Nothing changes on the host; it stays in Settings → SSH Servers.").arg(host->server().name),
                          tr("&Remove")))
        return;
    ids_.removeAll(host->server().id);
    hosts_.erase(host->server().id);
    delete host;
    save();
    rebuild();
    emit changed(); // its VM tabs close
}

HyperVHost* HyperVView::selectedHost() const
{
    const QTreeWidgetItem* item = tree_->currentItem();
    if (!item) return nullptr;
    const auto it = hosts_.find(item->data(0, HostRole).toString());
    return it == hosts_.end() ? nullptr : it->second;
}

const Vm* HyperVView::selected() const
{
    const QTreeWidgetItem* item = tree_->currentItem();
    const HyperVHost* host = selectedHost();
    if (!item || !host) return nullptr;
    const std::string id = item->data(0, Qt::UserRole).toString().toStdString();
    for (const Vm& vm : host->vms())
        if (vm.id == id) return &vm;
    return nullptr;
}

void HyperVView::hostChanged(HyperVHost*)
{
    rebuild();
    emit changed();
}

void HyperVView::rebuild()
{
    const Rebuild quiet(tree_);
    const Vm* current = selected();
    const std::string keep = current ? current->id : std::string();
    const HyperVHost* keepHost = selectedHost();
    tree_->clear();
    const QString find = search_->text().trimmed();
    auto hit = [&find](const QString& text) { return !find.isEmpty() && text.contains(find, Qt::CaseInsensitive); };
    const bool hide = hideStopped_->isChecked();
    filter_->setIcon(hide ? icons::lucide("funnel", QPalette::Highlight) : icons::lucide("funnel")); // tinted while VMs are hidden
    filter_->setToolTip(hide ? tr("Filter: the stopped VMs are hidden") : tr("Filter"));
    const QColor grey = palette().color(QPalette::Disabled, QPalette::Text);
    for (const QString& id : std::as_const(ids_)) {
        const auto found = hosts_.find(id);
        if (found == hosts_.end()) continue;
        const HyperVHost* host = found->second;
        QString hint;
        switch (host->status()) {
        case Status::Connecting: hint = tr("Connecting…"); break;
        case Status::Connected:
            if (host->vms().empty()) hint = tr("No virtual machines");
            else if (hide && find.isEmpty() && std::none_of(host->vms().begin(), host->vms().end(), [](const Vm& vm) { return active(vm.state); }))
                hint = tr("No running virtual machines");
            break;
        case Status::Unreachable: hint = tr("Not reachable · Trying again every 5 seconds"); break;
        case Status::LoginFailed: hint = tr("Login failed · Double-click to connect again"); break;
        case Status::NoModule: hint = tr("No PowerShell module · Double-click to install it"); break;
        case Status::Refused: hint = tr("Error: %1").arg(host->lastError().section(QLatin1Char('\n'), 0, 0)); break;
        }
        const bool bad = host->status() != Status::Connecting && host->status() != Status::Connected;
        const QString name = host->server().name;
        auto* parent = new QTreeWidgetItem(tree_, {name}); // drawn by TreeDelegate; the text for type-ahead
        TreeRow header{TreeRow::Header, "server", name};
        header.mark = bad ? red : host->status() == Status::Connected ? green : grey;
        parent->setData(0, RowRole, QVariant::fromValue(header));
        parent->setData(0, HostRole, id);
        const QString tip = host->server().address() + (host->lastError().isEmpty() ? QString() : QLatin1Char('\n') + host->lastError());
        parent->setToolTip(0, tip);
        if (host == keepHost && keep.empty()) tree_->setCurrentItem(parent);
        if (!hint.isEmpty()) {
            auto* item = new QTreeWidgetItem(parent, {hint});
            item->setData(0, HostRole, id);
            item->setData(0, ColorRole, bad ? red : grey);
            item->setToolTip(0, tip);
        }
        const bool hostHit = hit(name);
        for (const Vm& vm : host->vms()) {
            const QString vmName = QString::fromStdString(vm.name);
            if (hide && !active(vm.state)) continue;
            if (!find.isEmpty() && !hostHit && !hit(vmName)) continue;
            auto* item = new QTreeWidgetItem(parent, {vmName});
            item->setData(0, Qt::UserRole, QString::fromStdString(vm.id));
            item->setData(0, HostRole, id);
            TreeRow row{TreeRow::Item, "monitor", vmName, {}, !active(vm.state)};
            row.state = vm.state == State::Off ? "square" : stateGlyph(vm.state);
            row.mark = stateColor(vm.state, palette());
            item->setData(0, RowRole, QVariant::fromValue(row));
            QStringList vmTip{vmName, stateText(vm.state)};
            if (active(vm.state)) {
                vmTip << tr("Memory: %1").arg(QLocale().formattedDataSize(vm.memory)) << tr("Up for %1").arg(uptimeText(vm.uptime));
                if (!vm.ip.empty()) vmTip << tr("Address: %1").arg(QString::fromStdString(vm.ip));
            }
            vmTip << tr("Generation %1").arg(vm.generation) << QString::fromStdString(vm.status);
            item->setToolTip(0, vmTip.join(QLatin1Char('\n')));
            if (host == keepHost && vm.id == keep) tree_->setCurrentItem(item);
        }
        if (!find.isEmpty() && !hostHit && parent->childCount() == 0 && host->status() == Status::Connected) {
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
    note_->setVisible(ids_.isEmpty());
    updateActions();
}

void HyperVView::updateActions()
{
    const Vm* vm = selected();
    const HyperVHost* host = selectedHost();
    updateActions(actions_, host, vm);
    removeHost_->setEnabled(host && !vm);
}

void HyperVView::updateActions(const Actions& a, const HyperVHost* host, const Vm* vm) const
{
    const bool control = vm && host && host->status() == Status::Connected;
    const State s = vm ? vm->state : State::Other;
    auto allowed = [&](Action a) { return control && hyperv::allowed(a, s); };
    a.start->setText(hyperv::allowed(Action::Resume, s) ? tr("&Resume") : tr("&Start"));
    a.start->setEnabled(allowed(Action::Start) || allowed(Action::Resume));
    a.pause->setEnabled(allowed(Action::Pause));
    a.shutdown->setEnabled(allowed(Action::Shutdown));
    a.reboot->setEnabled(allowed(Action::Reboot));
    a.save->setEnabled(allowed(Action::Save));
    a.turnOff->setEnabled(allowed(Action::TurnOff));
    a.reset->setEnabled(allowed(Action::Reset));
    a.open->setEnabled(vm);
}

void HyperVView::act(HyperVHost* host, const Vm& vm, Action action)
{
    const QString name = QString::fromStdString(vm.name);
    const std::string id = vm.id; // vm may be gone after the question below
    if (action == Action::TurnOff || action == Action::Reset) {
        const bool off = action == Action::TurnOff;
        if (!prompts::confirm(this, off ? tr("Turn Off") : tr("Reset"),
                              off ? tr("Turn off \"%1\"? It is like pulling the power plug: unsaved work in it is lost.").arg(name)
                                  : tr("Reset \"%1\"? It is like pressing its reset button: unsaved work in it is lost.").arg(name),
                              off ? tr("&Turn Off") : tr("R&eset"), QStyle::SP_MessageBoxWarning))
            return;
    }
    host->control(id, action);
}

rdc::Connection HyperVView::connection(const HyperVHost* host, const Vm& vm) const
{
    const SshServer& server = host->server();
    rdc::Connection c;
    c.id = "hyperv/" + server.id.toStdString() + "/" + vm.id; // also keys the tunnel's local port: one certificate prompt
    c.name = vm.name;
    c.protocol = rdc::Protocol::RDP;
    c.host = "localhost"; // from the server, through its SSH
    c.port = 2179;        // VMConnect
    c.username = server.user.toStdString();
    c.options["tunnel"] = server.id.toStdString();
    c.options["vmConnect"] = "true";
    c.options["preconnectionBlob"] = vm.id;
    c.options["security"] = "nla";
    c.options["address"] = tr("%1 · Hyper-V").arg(server.name).toStdString();
    return c;
}
