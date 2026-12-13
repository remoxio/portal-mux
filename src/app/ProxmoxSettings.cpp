#include "app/ProxmoxSettings.h"
#include "app/Icons.h"
#include "app/PageRail.h"
#include "app/Prompts.h"
#include "app/ProxmoxBackups.h"
#include "app/ProxmoxMonitor.h"
#include "app/ProxmoxPermissions.h"
#include "app/ProxmoxReplication.h"
#include "app/ProxmoxSnapshots.h"
#include "app/ProxmoxTasks.h"
#include "app/ProxmoxFirewall.h"
#include "app/ProxmoxClient.h"
#include "app/ProxmoxForm.h"
#include "app/ProxmoxSummary.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>
#include <optional>

using proxmox::ConfigRow;
using proxmox::GridRow;
using proxmox::Item;
using proxmox::joinProps;
using proxmox::prop;
using proxmox::Props;
using proxmox::setProp;
using proxmox::splitProps;
using namespace proxmox::form;

namespace {
const QStringList booleans = {"onboot", "tablet", "acpi", "kvm", "freeze", "localtime", "protection", "console", "unprivileged", "ciupgrade"};
const QStringList yesByDefault = {"tablet", "acpi", "kvm", "console", "ciupgrade"};
const QStringList fixedKeys = {"memory", "processors", "cores", "bios", "vga", "machine", "scsihw", "swap", "rootfs"}; // edited, not removed
const QStringList driveBuses = {"ide", "sata", "scsi", "virtio"};
const QColor waiting(0xE6, 0x8A, 0x00);

int busSlots(const QString& bus) { return bus == QLatin1String("ide") ? 4 : bus == QLatin1String("sata") ? 6 : bus == QLatin1String("virtio") ? 16 : 31; }
QString busOf(const QString& key) { return key.left(key.indexOf(QRegularExpression(QStringLiteral("\\d")))); }
bool isCloudInit(const QString& value) { return value.contains(QLatin1String("cloudinit")); }
QString mib(long long n) { return proxmox::humanSize(n << 20); }

QString volume(const Props& p, const QString& name)
{
    const QString size = prop(p, QStringLiteral("size"));
    return size.isEmpty() ? head(p, name) : head(p, name) + QStringLiteral(", ") + size;
}

const char* iconOf(const QString& key, const QString& value)
{
    static const QHash<QString, const char*> fixed = {
        {"memory", "memory-stick"}, {"swap", "memory-stick"}, {"processors", "cpu"},     {"cores", "cpu"},     {"bios", "microchip"},
        {"vga", "monitor"},         {"machine", "server"},    {"scsihw", "database"},    {"efidisk0", "hard-drive"},
        {"tpmstate0", "shield-check"}, {"audio0", "volume-2"}, {"rng0", "dices"},        {"rootfs", "hard-drive"}};
    static const QHash<QString, const char*> numbered = {{"net", "network"},   {"usb", "usb"},           {"hostpci", "circuit-board"},
                                                         {"serial", "terminal"}, {"parallel", "terminal"}, {"unused", "hard-drive"},
                                                         {"mp", "hard-drive"}, {"virtiofs", "folder"},   {"dev", "plug"}, {"numa", "cpu"}};
    if (const char* icon = fixed.value(key)) return icon;
    const QString bus = busOf(key);
    if (driveBuses.contains(bus)) return isCloudInit(value) ? "cloud" : value.contains(QLatin1String("media=cdrom")) ? "disc" : "hard-drive";
    return numbered.value(bus);
}

const proxmox::Storage* storageNamed(const std::vector<proxmox::Storage>& storages, const QString& name)
{
    const auto s = std::find_if(storages.begin(), storages.end(), [&](const proxmox::Storage& s) { return s.name == name; });
    return s == storages.end() ? nullptr : &*s;
}

QString textOf(const Items& list, const QString& value)
{
    for (const auto& [v, text] : list)
        if (v == value) return text;
    return value;
}

// A static address, DHCP, or for IPv6 SLAAC: a container's network device's or cloud-init's, both as ip, gw, ip6, gw6
struct IpFields {
    QComboBox *mode4, *mode6;
    QLineEdit *ip4, *gw4, *ip6, *gw6;
    void apply(Props& p) const
    {
        auto set = [&p](QComboBox* mode, QLineEdit* ip, QLineEdit* gw, const QString& ipName, const QString& gwName) {
            if (!changed(mode) && !changed(ip) && !changed(gw)) return;
            const QString m = picked(mode);
            setProp(p, ipName, m == QLatin1String("static") ? ip->text().trimmed() : m);
            setProp(p, gwName, m == QLatin1String("static") ? gw->text().trimmed() : QString());
        };
        set(mode4, ip4, gw4, QStringLiteral("ip"), QStringLiteral("gw"));
        set(mode6, ip6, gw6, QStringLiteral("ip6"), QStringLiteral("gw6"));
    }
};

IpFields ipFields(Window& w, const Props& p, Window::Column v4, Window::Column v6)
{
    auto tr = [](const char* text) { return QCoreApplication::translate("ProxmoxSettings", text); };
    auto mode = [](const QString& ip, bool slaac) {
        Items list = items({{"static", QT_TR_NOOP("Static")}, {"dhcp", "DHCP"}});
        if (slaac) list.append({QStringLiteral("auto"), QStringLiteral("SLAAC")});
        return choice(list, ip == QLatin1String("dhcp") || (slaac && ip == QLatin1String("auto")) ? ip : QStringLiteral("static"));
    };
    const QString ip = prop(p, QStringLiteral("ip")), ip6 = prop(p, QStringLiteral("ip6"));
    const bool static4 = ip != QLatin1String("dhcp"), static6 = ip6 != QLatin1String("dhcp") && ip6 != QLatin1String("auto");
    IpFields f{mode(ip, false), mode(ip6, true), line(static4 ? ip : QString(), tr("none")), line(prop(p, QStringLiteral("gw"))),
               line(static6 ? ip6 : QString(), tr("none")), line(prop(p, QStringLiteral("gw6")))};
    w.add(v4, tr("IPv&4:"), f.mode4);
    w.add(v4, tr("IPv4/CIDR:"), f.ip4, tr("An address with its prefix length, as 192.168.1.20/24"));
    w.add(v4, tr("Gateway (IPv4):"), f.gw4);
    w.add(v6, tr("IPv&6:"), f.mode6);
    w.add(v6, tr("IPv6/CIDR:"), f.ip6, tr("An address with its prefix length, as 2001:db8::20/64"));
    w.add(v6, tr("Gateway (IPv6):"), f.gw6);
    auto follow = [](QComboBox* mode, QLineEdit* ip, QLineEdit* gw) {
        auto update = [mode, ip, gw] {
            ip->setEnabled(picked(mode) == QLatin1String("static"));
            gw->setEnabled(ip->isEnabled());
        };
        QObject::connect(mode, &QComboBox::currentIndexChanged, ip, update);
        update();
    };
    follow(f.mode4, f.ip4, f.gw4);
    follow(f.mode6, f.ip6, f.gw6);
    return f;
}
} // namespace

QString ProxmoxSettings::Slot::key() const { return bus->currentData().toString() + QString::number(number->value()); }

ProxmoxSettings::ProxmoxSettings(ProxmoxClient* client, proxmox::Guest guest, MakeConsole makeConsole, QWidget* parent)
    : QWidget(parent), client_(client), guest_(std::move(guest)), container_(guest_.type == "lxc"), makeConsole_(std::move(makeConsole))
{
    const QString name = QString::fromStdString(guest_.name), node = QString::fromStdString(guest_.node);
    setWindowTitle((container_ ? tr("Container %1 (%2) on %3") : tr("Virtual machine %1 (%2) on %3")).arg(guest_.vmid).arg(name, node));
    rail_ = new QListWidget;
    stack_ = new QStackedWidget;
    summary_ = new ProxmoxSummary(client, guest_);
    connect(summary_, &ProxmoxSummary::editNotes, this, [this] { editText(QStringLiteral("description")); });
    addWidgetPage(tr("Summary"), "info", summary_);
    if (!guest_.isTemplate && makeConsole_) {
        consolePage_ = new QWidget;
        new QVBoxLayout(consolePage_);
        consolePage_->layout()->setContentsMargins(0, 0, 0, 0);
        addWidgetPage(tr("Console"), "terminal", consolePage_);
    }
    if (container_) {
        addPage(QStringLiteral("resources"), tr("Resources"), "cpu");
        addPage(QStringLiteral("network"), tr("Network"), "network");
        addPage(QStringLiteral("dns"), tr("DNS"), "globe");
    } else {
        addPage(QStringLiteral("hardware"), tr("Hardware"), "monitor");
        addPage(QStringLiteral("cloudinit"), tr("Cloud-Init"), "cloud");
    }
    addPage(QStringLiteral("options"), tr("Options"), "settings");
    addWidgetPage(tr("Task History"), "list", new ProxmoxTasks(client, guest_));
    if (!container_ && !guest_.isTemplate) addWidgetPage(tr("Monitor"), "eye", new ProxmoxMonitor(client, guest_));
    addWidgetPage(tr("Backup"), "archive", new ProxmoxBackups(client, guest_));
    addWidgetPage(tr("Replication"), "repeat", new ProxmoxReplication(client, guest_));
    if (!guest_.isTemplate) addWidgetPage(tr("Snapshots"), "rotate-ccw-clock", new ProxmoxSnapshots(client, guest_));
    addWidgetPage(tr("Firewall"), "brick-wall-fire", new ProxmoxFirewall(client, guest_));
    addWidgetPage(tr("Permissions"), "lock-open", new ProxmoxPermissions(client, guest_));
    connect(rail_, &QListWidget::currentRowChanged, this, [this](int row) {
        for (int i = 0; i < stack_->count(); ++i) // only the shown page's width counts: the scroll bar is for it alone
            stack_->widget(i)->setSizePolicy(i == row ? QSizePolicy::Preferred : QSizePolicy::Ignored, QSizePolicy::Preferred);
        stack_->setCurrentIndex(row);
        if (QWidget* page = stack_->currentWidget(); consoleShown() && page->layout()->isEmpty())
            if (QWidget* console = makeConsole_(this, page == serialPage_ ? serialPort_ : QString())) page->layout()->addWidget(console);
        emit pageChanged();
        note_->setVisible(!note_->text().isEmpty() && std::any_of(pages_.begin(), pages_.end(), [this](const Page& p) { return p.widget == stack_->currentWidget(); }));
        updateButtons();
    });
    note_ = new QLabel;
    note_->setWordWrap(true);
    auto* right = new QVBoxLayout;
    auto* scroll = new QScrollArea; // a narrow window scrolls the page rather than growing past the screen
    scroll->setWidget(stack_);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    right->addWidget(scroll, 1);
    right->addWidget(note_);
    auto* body = new QHBoxLayout;
    body->setSpacing(12);
    railBox_ = pageRail(rail_);
    body->addWidget(railBox_);
    body->addLayout(right, 1);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 12, 12, 12);
    layout->addLayout(body, 1);
    rail_->setCurrentRow(0);

    // what the edit windows offer; a login without the right to see them gets none
    const QPointer<ProxmoxSettings> self = this;
    const QPointer<ProxmoxClient> c = client_;
    const QString at = QStringLiteral("/nodes/") + node;
    using Got = std::function<void(ProxmoxSettings&, const QByteArray&)>;
    std::function<void(const QString&, Got)> get = [c, self, at](const QString& path, Got got) {
        if (c) c->call("GET", at + path, {}, [self, got](const QByteArray& body) {
            if (self) got(*self, body);
        }, [](const QString&) {});
    };
    get(QStringLiteral("/storage?content=%1&enabled=1").arg(container_ ? "rootdir" : "images"),
        [](ProxmoxSettings& d, const QByteArray& body) { d.storages_ = proxmox::parseStorages(body); });
    get(QStringLiteral("/network?type=any_bridge"), [](ProxmoxSettings& d, const QByteArray& body) { d.bridges_ = proxmox::bridgeNames(body); });
    if (!container_) {
        get(QStringLiteral("/storage?content=iso&enabled=1"), [get](ProxmoxSettings& d, const QByteArray& body) {
            d.isoStorages_ = proxmox::parseStorages(body);
            for (const proxmox::Storage& s : d.isoStorages_)
                get(QStringLiteral("/storage/%1/content?content=iso").arg(s.name), [](ProxmoxSettings& d, const QByteArray& body) {
                    for (GridRow& r : proxmox::isoImages(body)) d.isos_.push_back(std::move(r));
                });
        });
        get(QStringLiteral("/hardware/usb"), [](ProxmoxSettings& d, const QByteArray& body) {
            d.usb_ = proxmox::usbDevices(body, false);
            d.usbPorts_ = proxmox::usbDevices(body, true);
        });
        get(QStringLiteral("/hardware/pci"), [](ProxmoxSettings& d, const QByteArray& body) { d.pci_ = proxmox::pciDevices(body); });
        get(QStringLiteral("/capabilities/qemu/cpu"), [](ProxmoxSettings& d, const QByteArray& body) { d.cpus_ = proxmox::cpuModels(body); });
        get(QStringLiteral("/capabilities/qemu/machines"), [](ProxmoxSettings& d, const QByteArray& body) { d.machines_ = proxmox::machineVersions(body); });
    }
    load();
}

void ProxmoxSettings::showConsole()
{
    if (consolePage_) rail_->setCurrentRow(stack_->indexOf(consolePage_));
}

bool ProxmoxSettings::consoleShown() const
{
    const QWidget* page = stack_->currentWidget();
    return page && (page == consolePage_ || page == serialPage_);
}

QWidget* ProxmoxSettings::shownConsole() const
{
    QLayoutItem* item = consoleShown() ? stack_->currentWidget()->layout()->itemAt(0) : nullptr;
    return item ? item->widget() : nullptr;
}

void ProxmoxSettings::addSerialPage()
{
    if (container_ || !consolePage_ || serialPage_) return;
    for (const proxmox::ConfigRow& r : all_)
        if (r.hasValue && QRegularExpression(QStringLiteral("^serial\\d$")).match(r.key).hasMatch()) {
            serialPort_ = r.key;
            break;
        }
    if (serialPort_.isEmpty()) return;
    serialPage_ = new QWidget;
    (new QVBoxLayout(serialPage_))->setContentsMargins(0, 0, 0, 0);
    serialPage_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    const int at = stack_->indexOf(consolePage_) + 1; // the stack first: the rail's shifted row then shows the same page
    stack_->insertWidget(at, serialPage_);
    rail_->insertItem(at, new QListWidgetItem(icons::lucide("square-terminal"), tr("Serial Console")));
    rail_->item(at)->setToolTip(tr("Its %1 as a text terminal, as the web console's xterm.js").arg(serialPort_));
}

void ProxmoxSettings::setFullScreen(bool on)
{
    railBox_->setVisible(!on);
    layout()->setContentsMargins(on ? QMargins() : QMargins(12, 12, 12, 12));
}

void ProxmoxSettings::addWidgetPage(const QString& title, const char* icon, QWidget* widget)
{
    new QListWidgetItem(icons::lucide(icon), title, rail_);
    stack_->addWidget(widget);
}

void ProxmoxSettings::addPage(const QString& id, const QString& title, const char* icon)
{
    new QListWidgetItem(icons::lucide(icon), title, rail_);
    Page p;
    p.id = id;
    auto* widget = new QWidget;
    p.widget = widget;
    auto* layout = new QVBoxLayout(widget);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* bar = new QHBoxLayout;
    auto button = [this, bar](const QString& text, auto run) {
        auto* b = new QPushButton(text);
        b->setAutoDefault(false);
        connect(b, &QPushButton::clicked, this, run);
        bar->addWidget(b);
        return b;
    };
    const bool devices = id == QLatin1String("hardware") || id == QLatin1String("resources") || id == QLatin1String("network");
    if (id == QLatin1String("network")) {
        p.add = button(tr("&Add"), [this] { editNet({}); });
    } else if (devices) {
        p.add = button(tr("&Add"), [] {});
        auto* menu = new QMenu(p.add);
        if (container_) {
            menu->addAction(tr("&Mount Point…"), this, [this] { editMount({}); });
        } else {
            menu->addAction(icons::lucide("hard-drive"), tr("&Hard Disk…"), this, [this] { editDisk({}); });
            menu->addAction(icons::lucide("disc"), tr("&CD/DVD Drive…"), this, [this] { editCd({}); });
            menu->addAction(icons::lucide("network"), tr("&Network Device…"), this, [this] { editNet({}); });
            QAction* efi = menu->addAction(icons::lucide("hard-drive"), tr("&EFI Disk…"), this, [this] { addStateDisk(false); });
            QAction* tpm = menu->addAction(icons::lucide("shield-check"), tr("&TPM State…"), this, [this] { addStateDisk(true); });
            menu->addAction(icons::lucide("usb"), tr("&USB Device…"), this, [this] { editUsb({}); });
            menu->addAction(icons::lucide("circuit-board"), tr("&PCI Device…"), this, [this] { editPci({}); });
            menu->addAction(icons::lucide("terminal"), tr("&Serial Port…"), this, [this] { editSerial({}); });
            QAction* cloud = menu->addAction(icons::lucide("cloud"), tr("C&loudInit Drive…"), this, &ProxmoxSettings::addCloudInit);
            QAction* audio = menu->addAction(icons::lucide("volume-2"), tr("&Audio Device…"), this, &ProxmoxSettings::editAudio);
            QAction* rng = menu->addAction(icons::lucide("dices"), tr("&VirtIO RNG…"), this, &ProxmoxSettings::editRng);
            connect(menu, &QMenu::aboutToShow, this, [this, efi, tpm, cloud, audio, rng] { // one of each
                efi->setEnabled(valueOf(QStringLiteral("efidisk0")).isEmpty());
                tpm->setEnabled(valueOf(QStringLiteral("tpmstate0")).isEmpty());
                cloud->setEnabled(cloudInitDrive().isEmpty());
                audio->setEnabled(valueOf(QStringLiteral("audio0")).isEmpty());
                rng->setEnabled(valueOf(QStringLiteral("rng0")).isEmpty());
            });
        }
        p.add->setMenu(menu);
    }
    if (devices) p.remove = button(tr("&Remove"), [this] { remove(); });
    p.edit = button(tr("&Edit"), [this] { edit(); });
    if (id == QLatin1String("hardware") || id == QLatin1String("resources")) {
        p.disk = button(container_ ? tr("V&olume Action") : tr("&Disk Action"), [] {});
        auto* menu = new QMenu(p.disk);
        p.resize = menu->addAction(tr("Re&size…"), this, &ProxmoxSettings::resizeDisk);
        menu->addAction(tr("&Move Storage…"), this, &ProxmoxSettings::moveDisk);
        p.reassign = menu->addAction(tr("Re&assign Owner…"), this, &ProxmoxSettings::reassignDisk);
        p.disk->setMenu(menu);
    }
    p.revert = button(tr("Re&vert"), [this] { revert(); });
    p.revert->setToolTip(tr("Drops the change that waits for its next start"));
    if (id == QLatin1String("cloudinit")) {
        p.regenerate = button(tr("Re&generate Image"), [this] { regenerate(); });
        p.regenerate->setToolTip(tr("Writes these settings to its CloudInit drive now"));
    }
    bar->addStretch();
    p.table = new QTreeWidget;
    p.table->setColumnCount(2);
    p.table->setHeaderHidden(true);
    p.table->setRootIsDecorated(false);
    p.table->setUniformRowHeights(true);
    p.table->setAllColumnsShowFocus(true);
    p.table->setIconSize(QSize(16, 16));
    connect(p.table, &QTreeWidget::itemSelectionChanged, this, &ProxmoxSettings::updateButtons);
    connect(p.table, &QTreeWidget::itemActivated, this, [this] {
        if (page().edit->isEnabled()) edit();
    });
    layout->addLayout(bar);
    layout->addWidget(p.table, 1);
    stack_->addWidget(widget);
    pages_.push_back(std::move(p));
}

ProxmoxSettings::Page& ProxmoxSettings::page()
{
    for (Page& p : pages_)
        if (p.widget == stack_->currentWidget()) return p;
    return pages_.front(); // shortcut: only the settings pages' buttons ask for it
}

const Item* ProxmoxSettings::itemOf(const Page& p) const
{
    const int i = p.table->indexOfTopLevelItem(p.table->currentItem());
    return i >= 0 && i < int(p.items.size()) ? &p.items[size_t(i)] : nullptr;
}

void ProxmoxSettings::load()
{
    if (!client_) return;
    busy(tr("Loading…"));
    const QPointer<ProxmoxSettings> self = this;
    client_->call("GET", ProxmoxClient::guestPath(guest_, QStringLiteral("pending")), {}, [self](const QByteArray& body) {
        if (!self) return;
        self->all_ = proxmox::configRows(body, &self->digest_);
        self->addSerialPage();
        self->fill();
    }, [self](const QString& error) {
        if (!self) return;
        self->working_ = false;
        self->note_->setText(error);
        self->note_->show();
        self->updateButtons();
    });
}

void ProxmoxSettings::fill()
{
    bool waits = false;
    for (Page& p : pages_) {
        const QTreeWidgetItem* current = p.table->currentItem();
        const QString was = current ? current->data(0, Qt::UserRole).toString() : QString();
        p.items = proxmox::pageItems(all_, container_, p.id);
        p.table->clear();
        for (const Item& i : p.items) {
            auto* row = new QTreeWidgetItem(p.table, {title(i.id), shown(i)});
            row->setData(0, Qt::UserRole, i.id);
            if (const char* icon = iconOf(i.id, valueOf(i.id))) row->setIcon(0, icons::lucide(icon));
            QStringList later;
            bool set = false, gone = false;
            for (const QString& key : i.keys) {
                const ConfigRow* r = rowOf(key);
                if (!r) continue;
                set = true;
                gone = r->deleting && i.keys.size() == 1;
                if (r->deleting) later << tr("%1: removed at its next start").arg(key);
                else if (r->hasPending) later << (r->hasValue ? tr("%1: now %2").arg(key, r->value) : tr("%1: added at its next start").arg(key));
            }
            if (!later.isEmpty()) {
                waits = true;
                row->setForeground(1, waiting);
                QFont font = row->font(1);
                font.setStrikeOut(gone);
                row->setFont(1, font);
                row->setToolTip(1, later.join(QLatin1Char('\n')));
            } else if (!set) {
                row->setForeground(1, p.table->palette().color(QPalette::PlaceholderText));
            }
            if (i.id == was) p.table->setCurrentItem(row);
        }
        p.table->resizeColumnToContents(0);
        p.table->setColumnWidth(0, p.table->columnWidth(0) + 24);
    }
    summary_->setConfig(valueOf(QStringLiteral("description")), valueOf(QStringLiteral("unprivileged")) == QLatin1String("1"));
    note_->setText(waits ? tr("Orange: waits for its next start.") : QString());
    note_->setVisible(waits);
    working_ = false;
    updateButtons();
}

void ProxmoxSettings::updateButtons()
{
    for (Page& p : pages_) {
        const Item* i = working_ ? nullptr : itemOf(p);
        const ConfigRow* r = i && i->keys.size() == 1 ? rowOf(i->id) : nullptr;
        bool later = false;
        for (const QString& key : i ? i->keys : QStringList())
            if (const ConfigRow* k = rowOf(key); k && (k->hasPending || k->deleting)) later = true;
        const bool gone = r && r->deleting;
        bool editable = i && !gone;
        if (editable) {
            const QString& key = i->id;
            editable = key != QLatin1String("efidisk0") && key != QLatin1String("tpmstate0") && key != QLatin1String("unprivileged") &&
                       !(container_ && key.startsWith(QLatin1String("unused"))) && !(driveBuses.contains(busOf(key)) && isCloudInit(valueOf(key)));
        }
        const bool volume = r && !gone && !r->hasPending && !r->key.startsWith(QLatin1String("unused")) &&
                            (proxmox::isDisk(*r) || r->key == QLatin1String("efidisk0") || r->key == QLatin1String("tpmstate0"));
        if (p.add) p.add->setEnabled(!working_);
        p.edit->setEnabled(editable);
        if (p.remove) p.remove->setEnabled(r && !gone && !fixedKeys.contains(i->id));
        const bool unused = r && !gone && r->key.startsWith(QLatin1String("unused"));
        if (p.disk) p.disk->setEnabled(volume || unused);
        if (p.resize) p.resize->setEnabled(volume && proxmox::isDisk(*r));
        if (p.reassign) p.reassign->setEnabled((volume && proxmox::isDisk(*r) && r->key != QLatin1String("rootfs")) || unused);
        p.revert->setEnabled(later);
        if (p.regenerate) p.regenerate->setEnabled(!working_ && !cloudInitDrive().isEmpty());
    }
}

void ProxmoxSettings::edit()
{
    const Item* i = itemOf(page());
    if (!i) return;
    const QString key = i->id;
    const QString prefix = busOf(key);
    if (key == QLatin1String("memory") || key == QLatin1String("swap")) return editMemory();
    if (key == QLatin1String("processors") || (container_ && key == QLatin1String("cores"))) return editProcessors();
    if (prefix == QLatin1String("net")) return editNet(key);
    if (prefix == QLatin1String("ipconfig")) return editIpConfig(key);
    if (prefix == QLatin1String("unused")) return editDisk(key);
    if (key == QLatin1String("rootfs") || prefix == QLatin1String("mp")) return editMount(key);
    if (driveBuses.contains(prefix)) return valueOf(key).contains(QLatin1String("media=cdrom")) ? editCd(key) : editDisk(key);
    if (prefix == QLatin1String("usb")) return editUsb(key);
    if (prefix == QLatin1String("hostpci")) return editPci(key);
    if (prefix == QLatin1String("serial")) return editSerial(key);
    if (key == QLatin1String("audio0")) return editAudio();
    if (key == QLatin1String("rng0")) return editRng();
    if (key == QLatin1String("vga")) return editDisplay();
    if (key == QLatin1String("machine")) return editMachine();
    if (key == QLatin1String("startup")) return editStartup();
    if (key == QLatin1String("boot")) return editBoot();
    if (key == QLatin1String("hotplug")) return editHotplug();
    if (key == QLatin1String("agent")) return editAgent();
    if (key == QLatin1String("spice_enhancements")) return editSpice();
    if (key == QLatin1String("features")) return editFeatures();
    if (key == QLatin1String("smbios1")) return editSmbios();
    if (key == QLatin1String("searchdomain") || key == QLatin1String("nameserver")) return editDns();
    if (key == QLatin1String("sshkeys")) return editSshKeys();
    if (key == QLatin1String("cipassword")) return editPassword();
    if (key == QLatin1String("tty")) return editNumber(key, 0, 6, 2);
    if (booleans.contains(key)) return editBool(key);
    if (!choices(key).isEmpty()) return editChoice(key);
    editText(key);
}

void ProxmoxSettings::editMemory()
{
    const proxmox::Node node = host();
    const int top = node.maxmem > 0 ? int(node.maxmem >> 20) : 4 << 20;
    const QString wasMemory = valueOf(QStringLiteral("memory"));
    const QString current = head(splitProps(wasMemory), QStringLiteral("current"));
    const int memory = current.isEmpty() ? 512 : current.toInt();
    Window w(this, tr("Edit: Memory"));
    auto* size = number(16, top, memory);
    size->setSingleStep(256);
    w.add(Window::Left, tr("&Memory (MiB):"), size);
    if (container_) {
        const QString wasSwap = valueOf(QStringLiteral("swap"));
        auto* swap = number(0, top, wasSwap.isEmpty() ? 512 : wasSwap.toInt());
        swap->setSingleStep(256);
        w.add(Window::Right, tr("&Swap (MiB):"), swap);
        if (w.run()) save({{QStringLiteral("memory"), keep(size, wasMemory)}, {QStringLiteral("swap"), keep(swap, wasSwap)}});
        return;
    }
    const QString wasBalloon = valueOf(QStringLiteral("balloon")), wasShares = valueOf(QStringLiteral("shares"));
    auto* minimum = number(16, top, wasBalloon.toInt() > 0 ? wasBalloon.toInt() : memory);
    minimum->setSingleStep(256);
    auto* shares = number(0, 50000, wasShares.isEmpty() ? 1000 : wasShares.toInt());
    auto* balloon = check(tr("&Ballooning Device"), wasBalloon != QLatin1String("0"));
    w.add(Window::Left, tr("M&inimum memory (MiB):"), minimum, tr("When the host runs short, the guest gives memory back down to this"), true);
    w.add(Window::Left, tr("S&hares:"), shares, tr("Its weight against the other guests then; 0: it gives none back"), true);
    w.add(Window::Right, QString(), balloon, tr("Lets the host see how much memory the guest uses"), true);
    auto enable = [balloon, minimum, shares] {
        minimum->setEnabled(balloon->isChecked());
        shares->setEnabled(balloon->isChecked());
    };
    connect(balloon, &QCheckBox::toggled, &w, enable);
    enable();
    if (!w.run()) return;
    QString min; // empty: as much as it has
    if (!balloon->isChecked()) min = QStringLiteral("0");
    else if (minimum->value() < size->value()) min = wasBalloon.toInt() == minimum->value() ? wasBalloon : QString::number(minimum->value());
    save({{QStringLiteral("memory"), keep(size, wasMemory)}, {QStringLiteral("balloon"), min},
          {QStringLiteral("shares"), balloon->isChecked() ? keep(shares, wasShares) : wasShares}});
}

void ProxmoxSettings::editProcessors()
{
    const int top = host().maxcpu > 0 ? host().maxcpu : 512;
    const QString wasCores = valueOf(QStringLiteral("cores")), wasLimit = valueOf(QStringLiteral("cpulimit")), wasUnits = valueOf(QStringLiteral("cpuunits"));
    Window w(this, container_ ? tr("Edit: CPU") : tr("Edit: Processors"));
    auto* limit = new QDoubleSpinBox;
    limit->setRange(0, 128);
    limit->setSingleStep(0.5);
    limit->setSpecialValueText(tr("unlimited"));
    limit->setValue(wasLimit.toDouble());
    limit->setProperty("was", limit->value());
    auto* units = number(0, 262144, wasUnits.toInt(), tr("Default (100)"));
    auto cpulimit = [limit, wasLimit] { return limit->value() == wasLimit.toDouble() ? wasLimit : limit->value() > 0 ? QString::number(limit->value()) : QString(); };
    if (container_) {
        auto* cores = number(0, top, wasCores.toInt(), tr("unlimited"));
        w.add(Window::Left, tr("&Cores:"), cores);
        w.add(Window::Left, tr("CPU &limit:"), limit, tr("At most this many processors' time"), true);
        w.add(Window::Left, tr("CPU &units:"), units, tr("Its weight against the other guests"), true);
        if (w.run())
            save({{QStringLiteral("cores"), keep(cores, wasCores)}, {QStringLiteral("cpulimit"), cpulimit()}, {QStringLiteral("cpuunits"), keep(units, wasUnits)}});
        return;
    }
    const QString wasSockets = valueOf(QStringLiteral("sockets")), wasVcpus = valueOf(QStringLiteral("vcpus")), wasNuma = valueOf(QStringLiteral("numa"));
    const QString wasAffinity = valueOf(QStringLiteral("affinity"));
    Props cpu = splitProps(valueOf(QStringLiteral("cpu")));
    auto* sockets = number(1, 4, wasSockets.isEmpty() ? 1 : wasSockets.toInt());
    auto* cores = number(1, top, wasCores.isEmpty() ? 1 : wasCores.toInt());
    std::vector<GridRow> models = {{QString(), {tr("Default (kvm64)"), QString()}}};
    if (cpus_.empty())
        for (const char* name : {"x86-64-v2-AES", "x86-64-v3", "x86-64-v4", "host", "max", "kvm64", "qemu64"})
            models.push_back({QLatin1String(name), {QLatin1String(name), QString()}});
    models.insert(models.end(), cpus_.begin(), cpus_.end());
    auto* type = grid({tr("Model"), tr("Vendor")}, models, head(cpu, QStringLiteral("cputype")), true);
    auto* total = new QLabel;
    auto count = [sockets, cores, total] { total->setText(QString::number(sockets->value() * cores->value())); };
    connect(sockets, &QSpinBox::valueChanged, total, count);
    connect(cores, &QSpinBox::valueChanged, total, count);
    count();
    w.add(Window::Left, tr("&Sockets:"), sockets);
    w.add(Window::Left, tr("&Cores:"), cores);
    w.add(Window::Right, tr("&Type:"), type, tr("host: all of the host's features; x86-64-v2-AES runs on most hosts, for moving it between them"));
    w.add(Window::Right, tr("Total cores:"), total);
    auto* vcpus = number(0, 4 * top, wasVcpus.toInt(), tr("All"));
    auto* affinity = line(wasAffinity, tr("any"));
    auto* numa = check(tr("Enable &NUMA"), wasNuma == QLatin1String("1"));
    auto* flags = line(prop(cpu, QStringLiteral("flags")), tr("none"));
    w.add(Window::Left, tr("v&CPUs:"), vcpus, tr("How many of them it starts with; more can be added while it runs"), true);
    w.add(Window::Left, tr("CPU &limit:"), limit, tr("At most this many processors' time"), true);
    w.add(Window::Left, tr("CPU &affinity:"), affinity, tr("The host's cores it may run on, as 0-3,8"), true);
    w.add(Window::Right, tr("CPU &units:"), units, tr("Its weight against the other guests"), true);
    w.add(Window::Right, QString(), numa, {}, true);
    w.add(Window::Wide, tr("E&xtra CPU flags:"), flags, tr("Turned on or off, as +aes;-pcid"), true);
    if (!w.run()) return;
    putHead(cpu, type, QStringLiteral("cputype"));
    put(cpu, flags, QStringLiteral("flags"));
    save({{QStringLiteral("sockets"), keep(sockets, wasSockets)}, {QStringLiteral("cores"), keep(cores, wasCores)},
          {QStringLiteral("cpu"), joinProps(cpu)}, {QStringLiteral("vcpus"), keep(vcpus, wasVcpus)}, {QStringLiteral("numa"), keep(numa, wasNuma)},
          {QStringLiteral("affinity"), keep(affinity, wasAffinity)}, {QStringLiteral("cpulimit"), cpulimit()},
          {QStringLiteral("cpuunits"), keep(units, wasUnits)}});
}

ProxmoxSettings::Slot ProxmoxSettings::slot(Window& w, const QStringList& buses, const QString& bus)
{
    auto* widget = new QWidget;
    auto* row = new QHBoxLayout(widget);
    row->setContentsMargins(0, 0, 0, 0);
    auto* box = new QComboBox;
    for (const QString& b : buses) box->addItem(b == QLatin1String("virtio") ? QStringLiteral("VirtIO Block") : b.toUpper(), b);
    box->setCurrentIndex(std::max(0, box->findData(bus)));
    auto* n = new QSpinBox;
    auto free = [this, box, n] {
        const QString b = box->currentData().toString();
        n->setRange(0, busSlots(b) - 1);
        const QString key = proxmox::freeKey(all_, b, busSlots(b));
        n->setValue(key.isEmpty() ? 0 : key.mid(b.size()).toInt());
    };
    connect(box, &QComboBox::currentIndexChanged, n, free);
    free();
    row->addWidget(box, 1);
    row->addWidget(n);
    w.add(Window::Left, tr("&Bus/Device:"), widget);
    return {widget, box, n};
}

void ProxmoxSettings::editDisk(const QString& key)
{
    const bool fresh = key.isEmpty(), unused = key.startsWith(QLatin1String("unused"));
    if (fresh && storages_.empty())
        return warn(tr("No storage of %1 takes disk images that this login may use.").arg(QString::fromStdString(guest_.node)));
    Props p = fresh ? Props() : unused ? Props{{QString(), valueOf(key)}} : splitProps(valueOf(key));
    Window w(this, fresh ? tr("Add: Hard Disk") : unused ? tr("Add: %1").arg(title(key)) : tr("Edit: %1").arg(title(key)));
    std::optional<Slot> at;
    if (fresh || unused) {
        const auto disk = std::find_if(all_.begin(), all_.end(), [](const ConfigRow& r) { return proxmox::isDisk(r); });
        at = slot(w, {"scsi", "virtio", "sata", "ide"}, disk != all_.end() ? busOf(disk->key) : QStringLiteral("scsi"));
    } else {
        w.add(Window::Left, tr("Bus/Device:"), new QLabel(key));
    }
    QComboBox* storage = nullptr;
    QSpinBox* size = nullptr;
    if (fresh) {
        storage = storageGrid(storages_, {});
        size = number(1, 65536, 32);
        w.add(Window::Left, tr("S&torage:"), storage);
        w.add(Window::Left, tr("Disk si&ze (GiB):"), size);
    } else {
        w.add(Window::Left, tr("Disk image:"), new QLabel(volume(p, QStringLiteral("file"))));
    }
    auto* cache = choice(choicesOf(QStringLiteral("cache"), false), prop(p, QStringLiteral("cache")));
    auto* discard = check(tr("D&iscard"), prop(p, QStringLiteral("discard")) == QLatin1String("on"));
    auto* iothread = check(tr("IO t&hread"), fresh || prop(p, QStringLiteral("iothread")) == QLatin1String("1"));
    w.add(Window::Right, tr("&Cache:"), cache);
    w.add(Window::Right, QString(), discard, tr("The storage frees what the guest deletes"));
    w.add(Window::Right, QString(), iothread);
    auto* ssd = check(tr("SSD &emulation"), prop(p, QStringLiteral("ssd")) == QLatin1String("1"));
    auto* readOnly = check(tr("Read-&only"), prop(p, QStringLiteral("ro")) == QLatin1String("1"));
    auto* backup = check(tr("Bac&kup"), prop(p, QStringLiteral("backup")) != QLatin1String("0"));
    auto* replicate = check(tr("Skip re&plication"), prop(p, QStringLiteral("replicate")) == QLatin1String("0"));
    auto* aio = choice(items({{"", QT_TR_NOOP("Default (io_uring)")}, {"io_uring", "io_uring"}, {"native", "native"}, {"threads", "threads"}}),
                       prop(p, QStringLiteral("aio")));
    w.add(Window::Left, QString(), ssd, {}, true);
    w.add(Window::Left, QString(), readOnly, {}, true);
    w.add(Window::Right, QString(), backup, tr("Included in the guest's backups"), true);
    w.add(Window::Right, QString(), replicate, {}, true);
    w.add(Window::Right, tr("&Async IO:"), aio, {}, true);
    auto limit = [&p](const char* name) { return number(0, 1000000, prop(p, QLatin1String(name)).toInt(), QCoreApplication::translate("ProxmoxSettings", "unlimited")); };
    const std::pair<const char*, QSpinBox*> limits[] = {{"mbps_rd", limit("mbps_rd")}, {"mbps_wr", limit("mbps_wr")}, {"iops_rd", limit("iops_rd")}, {"iops_wr", limit("iops_wr")}};
    w.add(Window::Left, tr("Read limit (MB/s):"), limits[0].second, {}, true);
    w.add(Window::Left, tr("Write limit (MB/s):"), limits[1].second, {}, true);
    w.add(Window::Right, tr("Read limit (ops/s):"), limits[2].second, {}, true);
    w.add(Window::Right, tr("Write limit (ops/s):"), limits[3].second, {}, true);
    auto adapt = [&at, key, iothread, ssd, readOnly] { // what its bus has
        const QString bus = at ? at->bus->currentData().toString() : busOf(key);
        const bool fast = bus == QLatin1String("scsi") || bus == QLatin1String("virtio");
        iothread->setEnabled(fast);
        readOnly->setEnabled(fast);
        ssd->setEnabled(bus != QLatin1String("virtio"));
    };
    if (at) connect(at->bus, &QComboBox::currentIndexChanged, &w, adapt);
    adapt();
    if (!w.run()) return;
    put(p, cache, QStringLiteral("cache"));
    put(p, discard, QStringLiteral("discard"), QStringLiteral("on"));
    for (const auto& [box, name] : {std::pair{iothread, "iothread"}, {ssd, "ssd"}, {readOnly, "ro"}})
        if (box->isEnabled() && (fresh ? box->isChecked() : changed(box))) setProp(p, QLatin1String(name), box->isChecked() ? QStringLiteral("1") : QString());
    put(p, backup, QStringLiteral("backup"), {}, QStringLiteral("0"));
    put(p, replicate, QStringLiteral("replicate"), QStringLiteral("0"), {});
    put(p, aio, QStringLiteral("aio"));
    for (const auto& [name, box] : limits) put(p, box, QLatin1String(name), 0);
    if (!at) return save({{key, joinProps(p)}});
    const QString slotKey = at->key();
    if (!valueOf(slotKey).isEmpty()) return warn(tr("%1 is in use.").arg(slotKey));
    if (fresh) {
        const proxmox::Storage* s = storageNamed(storages_, picked(storage));
        if (!s) return;
        const QString rest = joinProps(p);
        return save({{slotKey, proxmox::newDisk(*s, size->value(), {}) + (rest.isEmpty() ? QString() : QLatin1Char(',') + rest)}});
    }
    save({{slotKey, joinProps(p)}});
}

std::vector<GridRow> ProxmoxSettings::isosOn(const QString& storage) const
{
    std::vector<GridRow> out;
    for (const GridRow& r : isos_)
        if (r.value.startsWith(storage + QLatin1Char(':'))) out.push_back(r);
    return out;
}

void ProxmoxSettings::editCd(const QString& key)
{
    const bool fresh = key.isEmpty();
    Props p = splitProps(valueOf(key));
    const QString file = head(p, QStringLiteral("file"));
    Window w(this, fresh ? tr("Add: CD/DVD Drive") : tr("Edit: %1").arg(title(key)));
    std::optional<Slot> at;
    if (fresh) at = slot(w, {"ide", "sata", "scsi"}, QStringLiteral("ide"));
    const bool image = file != QLatin1String("cdrom") && file != QLatin1String("none");
    auto* media = choice(items({{"iso", QT_TR_NOOP("A disc image file (ISO)")}, {"cdrom", QT_TR_NOOP("The host's CD/DVD drive")}, {"none", QT_TR_NOOP("No media")}}),
                         image ? QStringLiteral("iso") : file);
    const QString wasStorage = file.contains(QLatin1Char(':')) ? file.section(QLatin1Char(':'), 0, 0) : isoStorages_.empty() ? QString() : isoStorages_.front().name;
    auto* storage = storageGrid(isoStorages_, wasStorage);
    const auto list = isosOn(wasStorage);
    auto* iso = grid({tr("Name"), tr("Size")}, list, image && !file.isEmpty() ? file : list.empty() ? QString() : list.front().value);
    w.add(Window::Left, tr("&Media:"), media);
    w.add(Window::Left, tr("S&torage:"), storage);
    w.add(Window::Left, tr("&ISO image:"), iso);
    connect(storage, &QComboBox::currentIndexChanged, iso, [this, storage, iso] {
        const auto list = isosOn(picked(storage));
        setRows(iso, list, list.empty() ? QString() : list.front().value);
    });
    auto follow = [media, storage, iso] {
        storage->setEnabled(picked(media) == QLatin1String("iso"));
        iso->setEnabled(storage->isEnabled());
    };
    connect(media, &QComboBox::currentIndexChanged, &w, follow);
    follow();
    if (!w.run()) return;
    const QString now = picked(media) == QLatin1String("iso") ? picked(iso) : picked(media);
    if (now.isEmpty()) return warn(tr("No ISO image was picked."));
    if (fresh) {
        if (!valueOf(at->key()).isEmpty()) return warn(tr("%1 is in use.").arg(at->key()));
        return save({{at->key(), now + QStringLiteral(",media=cdrom")}});
    }
    if (now == file) return;
    setHead(p, QStringLiteral("file"), now);
    setProp(p, QStringLiteral("size"), {});
    save({{key, joinProps(p)}});
}

QString ProxmoxSettings::cloudInitDrive() const
{
    for (const ConfigRow& r : all_)
        if (driveBuses.contains(busOf(r.key)) && isCloudInit(r.shown()) && !r.deleting) return r.key;
    return {};
}

void ProxmoxSettings::addCloudInit()
{
    if (storages_.empty()) return warn(tr("No storage of %1 takes disk images that this login may use.").arg(QString::fromStdString(guest_.node)));
    Window w(this, tr("Add: CloudInit Drive"));
    const Slot at = slot(w, {"ide", "sata", "scsi"}, QStringLiteral("ide"));
    auto* storage = storageGrid(storages_, {});
    w.add(Window::Left, tr("S&torage:"), storage);
    if (!w.run()) return;
    if (!valueOf(at.key()).isEmpty()) return warn(tr("%1 is in use.").arg(at.key()));
    save({{at.key(), picked(storage) + QStringLiteral(":cloudinit")}});
}

void ProxmoxSettings::editNet(const QString& was)
{
    const QString key = was.isEmpty() ? proxmox::freeKey(all_, QStringLiteral("net"), 32) : was;
    if (key.isEmpty()) return warn(tr("It has all the network devices it can have."));
    const bool fresh = was.isEmpty();
    Props p = splitProps(valueOf(key));
    Window w(this, fresh ? tr("Add: Network Device") : tr("Edit: %1").arg(title(key)));
    QString mac = prop(p, QStringLiteral("hwaddr")), id = QStringLiteral("virtio");
    if (!container_ && !p.isEmpty()) { // the first item: "virtio=BC:24:…", or "virtio" for a new address
        const auto [n, v] = p.takeFirst();
        id = n.isEmpty() ? v : n;
        mac = n.isEmpty() ? QString() : v;
    }
    QLineEdit* name = nullptr;
    if (container_) {
        const QString n = prop(p, QStringLiteral("name"));
        name = line(n.isEmpty() ? QStringLiteral("eth") + key.mid(3) : n);
        w.add(Window::Left, tr("&Name:"), name);
    }
    auto* address = line(mac, tr("auto"));
    if (container_) w.add(Window::Left, tr("M&AC address:"), address);
    Items bridges;
    for (const QString& b : bridges_) bridges.append({b, b});
    const QString wasBridge = prop(p, QStringLiteral("bridge"));
    auto* bridge = choice(bridges, !wasBridge.isEmpty() ? wasBridge : bridges_.isEmpty() ? QStringLiteral("vmbr0") : bridges_.first(), true);
    auto* vlan = number(0, 4094, prop(p, QStringLiteral("tag")).toInt(), tr("no VLAN"));
    auto* firewall = check(tr("&Firewall"), fresh || prop(p, QStringLiteral("firewall")) == QLatin1String("1"));
    w.add(Window::Left, tr("&Bridge:"), bridge);
    w.add(Window::Left, tr("&VLAN tag:"), vlan);
    w.add(Window::Left, QString(), firewall);
    QComboBox* model = nullptr;
    std::optional<IpFields> ips;
    if (container_) {
        ips = ipFields(w, p, Window::Right, Window::Right);
    } else {
        model = choice(choicesOf(QStringLiteral("model"), false), id);
        w.add(Window::Right, tr("&Model:"), model);
        w.add(Window::Right, tr("M&AC address:"), address);
    }
    auto* down = check(tr("&Disconnect"), prop(p, QStringLiteral("link_down")) == QLatin1String("1"));
    auto* mtu = number(0, 65520, prop(p, QStringLiteral("mtu")).toInt(), tr("Same as bridge"));
    auto* rate = number(0, 100000, prop(p, QStringLiteral("rate")).toInt(), tr("unlimited"));
    w.add(Window::Left, QString(), down, {}, true);
    w.add(Window::Left, tr("MT&U:"), mtu, {}, true);
    w.add(Window::Right, tr("&Rate limit (MB/s):"), rate, {}, true);
    QSpinBox* queues = nullptr;
    if (!container_) {
        queues = number(0, 64, prop(p, QStringLiteral("queues")).toInt(), tr("Default"));
        w.add(Window::Right, tr("Multi&queue:"), queues, {}, true);
    }
    if (!w.run()) return;

    const QString newMac = address->text().trimmed();
    if (container_) {
        put(p, name, QStringLiteral("name"));
        put(p, address, QStringLiteral("hwaddr"));
        ips->apply(p);
    } else {
        const QString now = picked(model);
        p.prepend(newMac.isEmpty() ? std::pair{QString(), now} : std::pair{now, newMac});
    }
    if (fresh || changed(bridge)) setProp(p, QStringLiteral("bridge"), picked(bridge));
    put(p, vlan, QStringLiteral("tag"), 0);
    if (fresh ? firewall->isChecked() : changed(firewall)) setProp(p, QStringLiteral("firewall"), firewall->isChecked() ? QStringLiteral("1") : QString());
    put(p, down, QStringLiteral("link_down"));
    put(p, mtu, QStringLiteral("mtu"), 0);
    put(p, rate, QStringLiteral("rate"), 0);
    if (queues) put(p, queues, QStringLiteral("queues"), 0);
    save({{key, joinProps(p)}});
}

void ProxmoxSettings::editIpConfig(const QString& key)
{
    Props p = splitProps(valueOf(key));
    Window w(this, tr("Edit: %1").arg(title(key)));
    const IpFields ips = ipFields(w, p, Window::Left, Window::Right);
    if (!w.run()) return;
    ips.apply(p);
    save({{key, joinProps(p)}});
}

void ProxmoxSettings::editUsb(const QString& was)
{
    const QString key = was.isEmpty() ? proxmox::freeKey(all_, QStringLiteral("usb"), 15) : was;
    if (key.isEmpty()) return warn(tr("It has all the USB devices it can have."));
    Props p = splitProps(valueOf(key));
    const QString mapping = prop(p, QStringLiteral("mapping")), hostDevice = was.isEmpty() ? QStringLiteral("spice") : head(p, QStringLiteral("host"));
    Items modes = items({{"spice", QT_TR_NOOP("SPICE port")}, {"device", QT_TR_NOOP("A host's device, by vendor and product ID")},
                         {"port", QT_TR_NOOP("A host's USB port")}});
    if (!mapping.isEmpty()) modes.append({QStringLiteral("mapping"), tr("A mapped device")});
    const QString mode = !mapping.isEmpty() ? QStringLiteral("mapping") : hostDevice == QLatin1String("spice") || hostDevice.isEmpty() ? QStringLiteral("spice")
                         : hostDevice.contains(QLatin1Char(':'))                                                                    ? QStringLiteral("device")
                                                                                                                                    : QStringLiteral("port");
    Window w(this, was.isEmpty() ? tr("Add: USB Device") : tr("Edit: %1").arg(title(key)));
    auto* kind = choice(modes, mode);
    const QStringList headers = {tr("Device"), tr("Manufacturer"), tr("Product"), tr("Speed")};
    auto* device = grid(headers, usb_, mode == QLatin1String("device") ? hostDevice : usb_.empty() ? QString() : usb_.front().value, true);
    auto* port = grid({tr("Port"), headers[1], headers[2], headers[3]}, usbPorts_,
                      mode == QLatin1String("port") ? hostDevice : usbPorts_.empty() ? QString() : usbPorts_.front().value, true);
    auto* mapped = line(mapping);
    auto* usb3 = check(tr("Use USB&3"), prop(p, QStringLiteral("usb3")) == QLatin1String("1"));
    w.add(Window::Left, tr("&Passthrough:"), kind);
    w.add(Window::Left, tr("&Device:"), device, tr("Or its vendor:product, as 046d:c52b"));
    w.add(Window::Left, tr("P&ort:"), port, tr("Or a bus and port, as 1-2.3"));
    if (!mapping.isEmpty()) w.add(Window::Left, tr("&Mapping:"), mapped);
    else w.keepHidden(mapped);
    w.add(Window::Left, QString(), usb3);
    auto follow = [kind, device, port, mapped] {
        const QString now = picked(kind);
        device->setEnabled(now == QLatin1String("device"));
        port->setEnabled(now == QLatin1String("port"));
        mapped->setEnabled(now == QLatin1String("mapping"));
    };
    connect(kind, &QComboBox::currentIndexChanged, &w, follow);
    follow();
    if (!w.run()) return;
    const QString now = picked(kind);
    const QString value = now == QLatin1String("device") ? picked(device) : now == QLatin1String("port") ? picked(port) : now;
    if (now == QLatin1String("mapping")) {
        setHead(p, QStringLiteral("host"), {});
        setProp(p, QStringLiteral("mapping"), mapped->text().trimmed());
    } else {
        if (value.isEmpty()) return warn(tr("No device was picked."));
        setProp(p, QStringLiteral("mapping"), {});
        setHead(p, QStringLiteral("host"), value);
    }
    put(p, usb3, QStringLiteral("usb3"));
    save({{key, joinProps(p)}});
}

void ProxmoxSettings::editPci(const QString& was)
{
    const QString key = was.isEmpty() ? proxmox::freeKey(all_, QStringLiteral("hostpci"), 16) : was;
    if (key.isEmpty()) return warn(tr("It has all the PCI devices it can have."));
    Props p = splitProps(valueOf(key));
    const QString mapping = prop(p, QStringLiteral("mapping")), hostDevice = head(p, QStringLiteral("host"));
    const bool all = mapping.isEmpty() && !hostDevice.isEmpty() && !hostDevice.contains(QLatin1Char('.')) && !hostDevice.contains(QLatin1Char(';'));
    std::vector<GridRow> rows = pci_;
    if (!mapping.isEmpty()) rows.push_back({QStringLiteral("mapping=") + mapping, {QStringLiteral("mapping=") + mapping, {}, {}, tr("A mapped device")}});
    const QString current = !mapping.isEmpty() ? QStringLiteral("mapping=") + mapping : all ? hostDevice + QStringLiteral(".0") : hostDevice;
    Window w(this, was.isEmpty() ? tr("Add: PCI Device") : tr("Edit: %1").arg(title(key)));
    auto* device = grid({tr("ID"), tr("IOMMU group"), tr("Vendor"), tr("Device"), tr("Mediated devices")}, rows,
                        !was.isEmpty() || rows.empty() ? current : rows.front().value, true);
    auto* functions = check(tr("All &Functions"), all);
    auto* gpu = check(tr("Primary &GPU"), prop(p, QStringLiteral("x-vga")) == QLatin1String("1"));
    auto* rombar = check(tr("&ROM-Bar"), prop(p, QStringLiteral("rombar")) != QLatin1String("0"));
    auto* pcie = check(tr("PCI-&Express"), prop(p, QStringLiteral("pcie")) == QLatin1String("1"));
    w.add(Window::Left, tr("&Device:"), device, tr("One of the host's, as 0000:01:00.0"));
    w.add(Window::Right, QString(), functions);
    w.add(Window::Right, QString(), gpu);
    w.add(Window::Left, QString(), rombar, {}, true);
    w.add(Window::Right, QString(), pcie, tr("Needs the q35 machine"), true);
    if (!w.run()) return;
    QString now = picked(device);
    if (now.isEmpty()) return warn(tr("No device was picked."));
    if (now.startsWith(QLatin1String("mapping="))) {
        setHead(p, QStringLiteral("host"), {});
        setProp(p, QStringLiteral("mapping"), now.mid(8));
    } else {
        if (!now.contains(QLatin1Char(';'))) {
            now.remove(QRegularExpression(QStringLiteral("\\.\\d$")));
            if (!functions->isChecked()) now += QStringLiteral(".0");
        }
        setProp(p, QStringLiteral("mapping"), {});
        setHead(p, QStringLiteral("host"), now);
    }
    put(p, rombar, QStringLiteral("rombar"), {}, QStringLiteral("0"));
    put(p, gpu, QStringLiteral("x-vga"));
    put(p, pcie, QStringLiteral("pcie"));
    save({{key, joinProps(p)}});
}

void ProxmoxSettings::editSerial(const QString& was)
{
    const QString key = was.isEmpty() ? proxmox::freeKey(all_, QStringLiteral("serial"), 4) : was;
    if (key.isEmpty()) return warn(tr("It has all the serial ports it can have."));
    Window w(this, was.isEmpty() ? tr("Add: Serial Port") : tr("Edit: %1").arg(title(key)));
    w.add(Window::Left, tr("Serial port:"), new QLabel(key.mid(6)));
    auto* port = choice(items({{"socket", QT_TR_NOOP("Socket: for a serial console")}, {"/dev/ttyS0", "/dev/ttyS0"}, {"/dev/ttyS1", "/dev/ttyS1"},
                               {"/dev/ttyUSB0", "/dev/ttyUSB0"}}),
                        was.isEmpty() ? QStringLiteral("socket") : valueOf(key), true);
    w.add(Window::Left, tr("&Port:"), port, tr("A socket, or one of the host's serial devices"));
    if (!w.run()) return;
    const QString now = picked(port);
    if (now != QLatin1String("socket") && !now.startsWith(QLatin1String("/dev/"))) return warn(tr("A host's device starts with /dev/."));
    save({{key, now}});
}

void ProxmoxSettings::editAudio()
{
    Props p = splitProps(valueOf(QStringLiteral("audio0")));
    const QString device = prop(p, QStringLiteral("device")), driver = prop(p, QStringLiteral("driver"));
    Window w(this, p.isEmpty() ? tr("Add: Audio Device") : tr("Edit: Audio Device"));
    auto* model = choice(items({{"ich9-intel-hda", "ich9-intel-hda"}, {"intel-hda", "intel-hda"}, {"AC97", "AC97"}}),
                         device.isEmpty() ? QStringLiteral("ich9-intel-hda") : device);
    auto* backend = choice(items({{"spice", "SPICE"}, {"none", QT_TR_NOOP("None")}}), driver.isEmpty() ? QStringLiteral("spice") : driver);
    w.add(Window::Left, tr("Audio &device:"), model);
    w.add(Window::Right, tr("Backend d&river:"), backend, tr("SPICE plays it on the computer showing its console"));
    if (!w.run()) return;
    setProp(p, QStringLiteral("device"), picked(model));
    put(p, backend, QStringLiteral("driver"));
    save({{QStringLiteral("audio0"), joinProps(p)}});
}

void ProxmoxSettings::editRng()
{
    const QString was = valueOf(QStringLiteral("rng0"));
    Props p = splitProps(was);
    const QString bytes = prop(p, QStringLiteral("max_bytes")), period = prop(p, QStringLiteral("period"));
    Window w(this, was.isEmpty() ? tr("Add: VirtIO RNG") : tr("Edit: VirtIO RNG"));
    auto* source = choice(items({{"/dev/urandom", "/dev/urandom"}, {"/dev/random", "/dev/random"}, {"/dev/hwrng", "/dev/hwrng"}}),
                          was.isEmpty() ? QStringLiteral("/dev/urandom") : head(p, QStringLiteral("source")));
    auto* limit = number(0, 1 << 30, bytes.isEmpty() ? 1024 : bytes.toInt(), tr("unlimited"));
    auto* every = number(1, 3600000, period.isEmpty() ? 1000 : period.toInt());
    w.add(Window::Left, tr("Entropy &source:"), source, tr("/dev/hwrng: the host's hardware"));
    w.add(Window::Left, tr("&Limit (bytes/period):"), limit, {}, true);
    w.add(Window::Right, tr("&Period (ms):"), every, {}, true);
    if (!w.run()) return;
    setHead(p, QStringLiteral("source"), picked(source));
    put(p, limit, QStringLiteral("max_bytes"), 1024);
    put(p, every, QStringLiteral("period"), 1000);
    save({{QStringLiteral("rng0"), joinProps(p)}});
}

void ProxmoxSettings::addStateDisk(bool tpm)
{
    if (storages_.empty()) return warn(tr("No storage of %1 takes disk images that this login may use.").arg(QString::fromStdString(guest_.node)));
    Window w(this, tpm ? tr("Add: TPM State") : tr("Add: EFI Disk"));
    auto* storage = storageGrid(storages_, {});
    w.add(Window::Left, tr("S&torage:"), storage);
    QComboBox* version = nullptr;
    QCheckBox* keys = nullptr;
    if (tpm) {
        version = choice(items({{"v2.0", "v2.0"}, {"v1.2", "v1.2"}}), QStringLiteral("v2.0"));
        w.add(Window::Right, tr("&Version:"), version);
    } else {
        keys = check(tr("&Pre-Enroll keys"), true);
        w.add(Window::Right, QString(), keys, tr("Secure Boot with Microsoft's and the distributions' keys"));
        if (valueOf(QStringLiteral("bios")) != QLatin1String("ovmf")) w.add(Window::Wide, QString(), new QLabel(tr("It's used only with the OVMF (UEFI) BIOS.")));
    }
    if (!w.run()) return;
    const QString name = picked(storage);
    const QString value = tpm ? QStringLiteral("%1:1,version=%2").arg(name, picked(version))
                              : QStringLiteral("%1:1,efitype=4m,pre-enrolled-keys=%2").arg(name, keys->isChecked() ? QStringLiteral("1") : QStringLiteral("0"));
    save({{tpm ? QStringLiteral("tpmstate0") : QStringLiteral("efidisk0"), value}});
}

void ProxmoxSettings::editMount(const QString& was)
{
    const bool fresh = was.isEmpty(), root = was == QLatin1String("rootfs");
    if (fresh && storages_.empty())
        return warn(tr("No storage of %1 takes containers' disks that this login may use.").arg(QString::fromStdString(guest_.node)));
    const QString key = fresh ? proxmox::freeKey(all_, QStringLiteral("mp"), 256) : was;
    if (key.isEmpty()) return warn(tr("It has all the mount points it can have."));
    Props p = splitProps(valueOf(key));
    Window w(this, fresh ? tr("Add: Mount Point") : tr("Edit: %1").arg(title(key)));
    QComboBox* storage = nullptr;
    QSpinBox* size = nullptr;
    if (fresh) {
        storage = storageGrid(storages_, {});
        size = number(1, 65536, 8);
        w.add(Window::Left, tr("Mount point ID:"), new QLabel(key.mid(2)));
        w.add(Window::Left, tr("S&torage:"), storage);
        w.add(Window::Left, tr("Disk si&ze (GiB):"), size);
    } else {
        w.add(Window::Left, tr("Disk:"), new QLabel(volume(p, QStringLiteral("volume"))));
    }
    auto* path = line(prop(p, QStringLiteral("mp")), QStringLiteral("/mnt/data"));
    auto* backup = check(tr("Bac&kup"), prop(p, QStringLiteral("backup")) == QLatin1String("1"));
    auto* readOnly = check(tr("Read-&only"), prop(p, QStringLiteral("ro")) == QLatin1String("1"));
    if (!root) {
        w.add(Window::Right, tr("&Path:"), path, tr("Where it shows in the container"));
        w.add(Window::Right, QString(), backup, tr("Included in the container's backups"));
        w.add(Window::Right, QString(), readOnly);
    } else {
        for (QWidget* hidden : std::initializer_list<QWidget*>{path, backup, readOnly}) w.keepHidden(hidden);
    }
    auto* acl = choice(items({{"", QT_TR_NOOP("Default")}, {"1", QT_TR_NOOP("On")}, {"0", QT_TR_NOOP("Off")}}), prop(p, QStringLiteral("acl")));
    auto* options = line(prop(p, QStringLiteral("mountoptions")), tr("none"));
    auto* replicate = check(tr("Skip re&plication"), prop(p, QStringLiteral("replicate")) == QLatin1String("0"));
    auto* quota = check(tr("Enable &quota"), prop(p, QStringLiteral("quota")) == QLatin1String("1"));
    w.add(Window::Left, tr("&ACLs:"), acl, {}, true);
    w.add(Window::Left, tr("&Mount options:"), options, tr("Of noatime, nodev, noexec, nosuid, lazytime, discard; as noatime;nosuid"), true);
    w.add(Window::Right, QString(), replicate, {}, true);
    w.add(Window::Right, QString(), quota, {}, true);
    if (!w.run()) return;
    if (!root && !path->text().trimmed().startsWith(QLatin1Char('/'))) return warn(tr("The path must start with /."));
    if (!root) put(p, path, QStringLiteral("mp"));
    put(p, backup, QStringLiteral("backup"));
    put(p, readOnly, QStringLiteral("ro"));
    put(p, acl, QStringLiteral("acl"));
    put(p, options, QStringLiteral("mountoptions"));
    put(p, replicate, QStringLiteral("replicate"), QStringLiteral("0"), {});
    put(p, quota, QStringLiteral("quota"));
    if (!fresh) return save({{key, joinProps(p)}});
    const proxmox::Storage* s = storageNamed(storages_, picked(storage));
    if (!s) return;
    setProp(p, QStringLiteral("mp"), {});
    const QString rest = joinProps(p);
    save({{key, proxmox::newDisk(*s, size->value(), path->text().trimmed()) + (rest.isEmpty() ? QString() : QLatin1Char(',') + rest)}});
}

void ProxmoxSettings::editDisplay()
{
    Props p = splitProps(valueOf(QStringLiteral("vga")));
    Window w(this, tr("Edit: Display"));
    auto* type = choice(displayTypes(), head(p, QStringLiteral("type")));
    auto* memory = number(0, 512, prop(p, QStringLiteral("memory")).toInt(), tr("Default"));
    auto* clipboard = choice(items({{"", QT_TR_NOOP("Default")}, {"vnc", "VNC"}}), prop(p, QStringLiteral("clipboard")));
    w.add(Window::Left, tr("&Graphic card:"), type);
    w.add(Window::Right, tr("&Memory (MiB):"), memory);
    w.add(Window::Left, tr("&Clipboard:"), clipboard, tr("VNC: the clipboard of the web console's VNC"), true);
    if (!w.run()) return;
    putHead(p, type, QStringLiteral("type"));
    put(p, memory, QStringLiteral("memory"), 0);
    put(p, clipboard, QStringLiteral("clipboard"));
    save({{QStringLiteral("vga"), joinProps(p)}});
}

void ProxmoxSettings::editMachine()
{
    Props p = splitProps(valueOf(QStringLiteral("machine")));
    const QString was = head(p, QStringLiteral("type"));
    const bool q35 = was.contains(QLatin1String("q35"));
    auto versions = [this](bool q35) {
        std::vector<GridRow> rows = {{QString(), {tr("Latest"), QString(), QString()}}};
        for (const GridRow& r : machines_)
            if ((r.columns.value(1) == QLatin1String("q35")) == q35) rows.push_back(r);
        return rows;
    };
    Window w(this, tr("Edit: Machine"));
    auto* kind = choice(items({{"", QT_TR_NOOP("Default (i440fx)")}, {"q35", "q35"}}), q35 ? QStringLiteral("q35") : QString());
    auto* version = grid({tr("Version"), tr("Type"), tr("Changes")}, versions(q35), was.startsWith(QLatin1String("pc-")) ? was : QString(), true);
    auto* viommu = choice(items({{"", QT_TR_NOOP("Default (None)")}, {"intel", QT_TR_NOOP("Intel (AMD compatible)")}, {"virtio", "VirtIO"}}),
                          prop(p, QStringLiteral("viommu")));
    w.add(Window::Left, tr("&Machine:"), kind);
    w.add(Window::Left, tr("&Version:"), version, tr("A version to keep, as Windows wants; Latest: the newest at each start"), true);
    w.add(Window::Right, tr("v&IOMMU:"), viommu, tr("Needs q35"), true);
    connect(kind, &QComboBox::currentIndexChanged, version, [kind, version, versions] { setRows(version, versions(!picked(kind).isEmpty()), {}); });
    if (!w.run()) return;
    const QString pinned = picked(version);
    const QString now = !pinned.isEmpty() ? pinned : picked(kind);
    if (now != was) setHead(p, QStringLiteral("type"), now);
    put(p, viommu, QStringLiteral("viommu"));
    save({{QStringLiteral("machine"), joinProps(p)}});
}

void ProxmoxSettings::editStartup()
{
    const Props p = splitProps(valueOf(QStringLiteral("startup")));
    auto spin = [](const QString& value, const QString& special) { return number(-1, 1000000, value.isEmpty() ? -1 : value.toInt(), special); };
    Window w(this, tr("Edit: %1").arg(title(QStringLiteral("startup"))));
    auto* order = spin(head(p, QStringLiteral("order")), tr("any"));
    auto* up = spin(prop(p, QStringLiteral("up")), tr("default"));
    auto* down = spin(prop(p, QStringLiteral("down")), tr("default"));
    w.add(Window::Left, tr("&Start/Shutdown order:"), order, tr("Lower starts first at the host's start, and stops last"));
    w.add(Window::Right, tr("Startup &delay (s):"), up, tr("How long to wait after its start before starting the next one"));
    w.add(Window::Right, tr("Shutdown &timeout (s):"), down, tr("How long to wait for it to shut down"));
    if (!w.run()) return;
    const std::pair<const char*, QSpinBox*> fields[] = {{"order", order}, {"up", up}, {"down", down}};
    if (std::none_of(std::begin(fields), std::end(fields), [](const auto& field) { return changed(field.second); })) return;
    Props now;
    for (const auto& [name, box] : fields)
        if (box->value() >= 0) now.append({QLatin1String(name), QString::number(box->value())});
    save({{QStringLiteral("startup"), joinProps(now)}});
}

void ProxmoxSettings::editBoot()
{
    const Props p = splitProps(valueOf(QStringLiteral("boot")));
    const QString order = prop(p, QStringLiteral("order"));
    static const QRegularExpression bootable(QStringLiteral("^(ide|sata|scsi|virtio|net|hostpci|usb)\\d+$"));
    std::vector<const ConfigRow*> devices;
    for (const ConfigRow& r : all_)
        if (!r.deleting && bootable.match(r.key).hasMatch() && !isCloudInit(r.shown())) devices.push_back(&r);
    QStringList first = order.split(QLatin1Char(';'), Qt::SkipEmptyParts);
    auto kind = [](const ConfigRow& r) {
        const QString bus = busOf(r.key);
        return bus == QLatin1String("net") ? 2 : bus == QLatin1String("hostpci") || bus == QLatin1String("usb") ? 3 : proxmox::isDisk(r) ? 0 : 1;
    };
    const QString legacy = order.isEmpty() ? head(p, QStringLiteral("legacy")) : QString();
    if (order.isEmpty()) // the old letters, as Proxmox's default "cdn": c its disks, d CD/DVD drives, n network
        for (const QChar c : QRegularExpression(QStringLiteral("^[acdn]+$")).match(legacy).hasMatch() ? legacy : QStringLiteral("cdn"))
            for (const ConfigRow* r : devices)
                if (kind(*r) == int(QStringLiteral("cdn").indexOf(c))) first << r->key;
    auto* list = new QListWidget;
    list->setDragDropMode(QAbstractItemView::InternalMove);
    list->setMinimumWidth(520);
    auto add = [list, this](const ConfigRow& r, bool on) {
        auto* item = new QListWidgetItem(icons::lucide(iconOf(r.key, r.shown())), tr("%1: %2").arg(r.key, r.shown().section(QLatin1Char(','), 0, 0)), list);
        item->setData(Qt::UserRole, r.key);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(on ? Qt::Checked : Qt::Unchecked);
    };
    for (const QString& key : first)
        for (const ConfigRow* r : devices)
            if (r->key == key) add(*r, true);
    for (const ConfigRow* r : devices)
        if (!first.contains(r->key)) add(*r, false);
    auto checked = [list] {
        QStringList out;
        for (int i = 0; i < list->count(); ++i)
            if (list->item(i)->checkState() == Qt::Checked) out << list->item(i)->data(Qt::UserRole).toString();
        return out;
    };
    const QStringList was = checked();

    Window w(this, tr("Edit: %1").arg(title(QStringLiteral("boot"))));
    auto* up = new QPushButton(icons::lucide("arrow-up"), tr("&Up"));
    auto* down = new QPushButton(icons::lucide("arrow-down"), tr("&Down"));
    auto move = [list](int by) {
        const int row = list->currentRow();
        if (row < 0 || row + by < 0 || row + by >= list->count()) return;
        list->insertItem(row + by, list->takeItem(row));
        list->setCurrentRow(row + by);
    };
    connect(up, &QPushButton::clicked, &w, [move] { move(-1); });
    connect(down, &QPushButton::clicked, &w, [move] { move(1); });
    auto* side = new QVBoxLayout;
    side->addWidget(up);
    side->addWidget(down);
    side->addStretch();
    auto* box = new QWidget;
    auto* row = new QHBoxLayout(box);
    row->setContentsMargins(0, 0, 0, 0);
    row->addWidget(list, 1);
    row->addLayout(side);
    w.add(Window::Wide, QString(), new QLabel(tr("It starts from the first checked device that boots; drag to reorder:")));
    w.add(Window::Wide, QString(), box);
    if (!w.run()) return;
    const QStringList now = checked();
    if (now == was) return;
    save({{QStringLiteral("boot"), QStringLiteral("order=") + now.join(QLatin1Char(';'))}});
}

void ProxmoxSettings::editHotplug()
{
    const QString value = valueOf(QStringLiteral("hotplug"));
    const QStringList fallback = {"network", "disk", "usb"};
    const QStringList was = value.isEmpty() || value == QLatin1String("1") ? fallback
                            : value == QLatin1String("0")                ? QStringList()
                                                                          : value.split(QLatin1Char(','), Qt::SkipEmptyParts);
    static const std::pair<const char*, const char*> kinds[] = {{"disk", QT_TR_NOOP("&Disk")}, {"network", QT_TR_NOOP("&Network")},
                                                                {"usb", QT_TR_NOOP("&USB")},   {"memory", QT_TR_NOOP("&Memory")},
                                                                {"cpu", QT_TR_NOOP("&CPU")},   {"cloudinit", QT_TR_NOOP("C&loud-Init")}};
    Window w(this, tr("Edit: %1").arg(title(QStringLiteral("hotplug"))));
    QList<std::pair<QString, QCheckBox*>> boxes;
    int n = 0;
    for (const auto& [kind, text] : kinds) {
        boxes.append({QLatin1String(kind), check(tr(text), was.contains(QLatin1String(kind)))});
        w.add(n++ % 2 ? Window::Right : Window::Left, QString(), boxes.last().second);
    }
    if (!w.run()) return;
    QStringList now = was;
    for (const auto& [kind, box] : boxes) {
        now.removeAll(kind);
        if (box->isChecked()) now << kind;
    }
    auto sorted = [](QStringList l) {
        l.sort();
        return l;
    };
    if (sorted(now) == sorted(was)) return;
    save({{QStringLiteral("hotplug"), sorted(now) == sorted(fallback) ? QString() : now.isEmpty() ? QStringLiteral("0") : now.join(QLatin1Char(','))}});
}

void ProxmoxSettings::editAgent()
{
    Props p = splitProps(valueOf(QStringLiteral("agent")));
    const QString type = prop(p, QStringLiteral("type"));
    Window w(this, tr("Edit: %1").arg(title(QStringLiteral("agent"))));
    auto* on = check(tr("&Use QEMU Guest Agent"), head(p, QStringLiteral("enabled")) == QLatin1String("1"));
    auto* trim = check(tr("Run guest-&trim after a disk move or VM migration"), prop(p, QStringLiteral("fstrim_cloned_disks")) == QLatin1String("1"));
    auto* freeze = check(tr("&Freeze/thaw guest filesystems on backup for consistency"), prop(p, QStringLiteral("freeze-fs")) != QLatin1String("0"));
    auto* bus = choice(items({{"virtio", "VirtIO"}, {"isa", "ISA"}}), type.isEmpty() ? QStringLiteral("virtio") : type);
    w.add(Window::Wide, QString(), on);
    w.add(Window::Wide, QString(), trim);
    w.add(Window::Wide, QString(), freeze);
    w.add(Window::Left, tr("T&ype:"), bus, {}, true);
    auto follow = [on, trim, freeze, bus] {
        for (QWidget* field : std::initializer_list<QWidget*>{trim, freeze, bus}) field->setEnabled(on->isChecked());
    };
    connect(on, &QCheckBox::toggled, &w, follow);
    follow();
    if (!w.run()) return;
    if (changed(on)) setHead(p, QStringLiteral("enabled"), on->isChecked() ? QStringLiteral("1") : QStringLiteral("0"));
    put(p, freeze, QStringLiteral("freeze-fs"), {}, QStringLiteral("0"));
    put(p, trim, QStringLiteral("fstrim_cloned_disks"));
    put(p, bus, QStringLiteral("type"));
    const QString value = joinProps(p);
    save({{QStringLiteral("agent"), value == QLatin1String("0") ? QString() : value}});
}

void ProxmoxSettings::editSpice()
{
    Props p = splitProps(valueOf(QStringLiteral("spice_enhancements")));
    const QString streaming = prop(p, QStringLiteral("videostreaming"));
    Window w(this, tr("Edit: %1").arg(title(QStringLiteral("spice_enhancements"))));
    auto* folders = check(tr("&Folder Sharing"), prop(p, QStringLiteral("foldersharing")) == QLatin1String("1"));
    auto* video = choice(items({{"off", QT_TR_NOOP("off")}, {"all", QT_TR_NOOP("all")}, {"filter", QT_TR_NOOP("filter")}}),
                         streaming.isEmpty() ? QStringLiteral("off") : streaming);
    w.add(Window::Left, QString(), folders);
    w.add(Window::Left, tr("&Video Streaming:"), video, tr("Sends a region that changes fast as a video"));
    if (!w.run()) return;
    put(p, folders, QStringLiteral("foldersharing"));
    put(p, video, QStringLiteral("videostreaming"));
    save({{QStringLiteral("spice_enhancements"), joinProps(p)}});
}

void ProxmoxSettings::editFeatures()
{
    Props p = splitProps(valueOf(QStringLiteral("features")));
    Window w(this, tr("Edit: %1").arg(title(QStringLiteral("features"))));
    static const std::pair<const char*, const char*> kinds[] = {{"nesting", QT_TR_NOOP("&Nesting")}, {"keyctl", QT_TR_NOOP("&keyctl")},
                                                                {"fuse", QT_TR_NOOP("&FUSE")},       {"mknod", QT_TR_NOOP("&Create Device Nodes")},
                                                                {"force_rw_sys", QT_TR_NOOP("&Writable /sys")}};
    static const char* const tips[] = {QT_TR_NOOP("Containers or Docker inside"), QT_TR_NOOP("For Docker in an unprivileged one"), "", "", ""};
    QList<std::pair<QString, QCheckBox*>> boxes;
    int n = 0;
    for (const auto& [kind, text] : kinds) {
        boxes.append({QLatin1String(kind), check(tr(text), prop(p, QLatin1String(kind)) == QLatin1String("1"))});
        w.add(n % 2 ? Window::Right : Window::Left, QString(), boxes.last().second, *tips[n] ? tr(tips[n]) : QString());
        ++n;
    }
    auto* mount = line(prop(p, QStringLiteral("mount")), tr("none"));
    w.add(Window::Wide, tr("&Mount:"), mount, tr("File systems it may mount, as nfs;cifs"));
    if (!w.run()) return;
    for (const auto& [kind, box] : boxes) put(p, box, kind);
    put(p, mount, QStringLiteral("mount"));
    save({{QStringLiteral("features"), joinProps(p)}});
}

void ProxmoxSettings::editSmbios()
{
    Props p = splitProps(valueOf(QStringLiteral("smbios1")));
    const bool encoded = prop(p, QStringLiteral("base64")) == QLatin1String("1");
    static const std::pair<const char*, const char*> fields[] = {{"manufacturer", QT_TR_NOOP("&Manufacturer:")}, {"product", QT_TR_NOOP("&Product:")},
                                                                 {"version", QT_TR_NOOP("&Version:")},           {"serial", QT_TR_NOOP("&Serial:")},
                                                                 {"sku", QT_TR_NOOP("S&KU:")},                   {"family", QT_TR_NOOP("&Family:")}};
    Window w(this, tr("Edit: %1").arg(title(QStringLiteral("smbios1"))));
    auto* uuid = line(prop(p, QStringLiteral("uuid")));
    w.add(Window::Wide, tr("&UUID:"), uuid);
    QList<std::pair<QString, QLineEdit*>> boxes;
    for (const auto& [name, label] : fields) {
        const QString v = prop(p, QLatin1String(name));
        boxes.append({QLatin1String(name), line(encoded ? QString::fromUtf8(QByteArray::fromBase64(v.toLatin1())) : v)});
        w.add(Window::Wide, tr(label), boxes.last().second);
    }
    if (!w.run()) return;
    const bool texts = std::any_of(boxes.begin(), boxes.end(), [](const auto& b) { return changed(b.second); });
    if (!texts && !changed(uuid)) return;
    put(p, uuid, QStringLiteral("uuid"));
    if (texts) { // all of them in base64, as the web UI does: anything may be in them
        bool any = false;
        for (const auto& [name, box] : boxes) {
            const QString v = box->text().trimmed();
            any |= !v.isEmpty();
            setProp(p, name, QString::fromLatin1(v.toUtf8().toBase64()));
        }
        setProp(p, QStringLiteral("base64"), any ? QStringLiteral("1") : QString());
    }
    save({{QStringLiteral("smbios1"), joinProps(p)}});
}

void ProxmoxSettings::editDns()
{
    const QString wasDomain = valueOf(QStringLiteral("searchdomain")), wasServers = valueOf(QStringLiteral("nameserver"));
    Window w(this, tr("Edit: DNS"));
    auto* domain = line(wasDomain, tr("use host settings"));
    auto* servers = line(wasServers, tr("use host settings"));
    w.add(Window::Wide, tr("DNS &domain:"), domain);
    w.add(Window::Wide, tr("DNS &servers:"), servers, tr("Separated by spaces"));
    if (w.run()) save({{QStringLiteral("searchdomain"), keep(domain, wasDomain)}, {QStringLiteral("nameserver"), keep(servers, wasServers)}});
}

void ProxmoxSettings::editSshKeys()
{
    const QString was = QUrl::fromPercentEncoding(valueOf(QStringLiteral("sshkeys")).toUtf8()); // stored percent-encoded
    Window w(this, tr("Edit: %1").arg(title(QStringLiteral("sshkeys"))));
    auto* keys = new QPlainTextEdit(was);
    keys->setProperty("was", was);
    keys->setPlaceholderText(tr("One key per line, as ssh-ed25519 AAAA… user@host"));
    keys->setMinimumHeight(160);
    w.add(Window::Wide, QString(), keys);
    if (!w.run()) return;
    const QString now = keys->toPlainText().trimmed();
    if (now == was.trimmed()) return;
    save({{QStringLiteral("sshkeys"), QString::fromLatin1(QUrl::toPercentEncoding(now))}});
}

void ProxmoxSettings::editPassword()
{
    Window w(this, tr("Edit: Password"));
    auto* password = line({}, valueOf(QStringLiteral("cipassword")).isEmpty() ? tr("none") : tr("unchanged"));
    password->setEchoMode(QLineEdit::Password);
    auto* none = check(tr("&No password"), false);
    w.add(Window::Left, tr("&Password:"), password);
    w.add(Window::Left, QString(), none);
    connect(none, &QCheckBox::toggled, password, &QWidget::setDisabled);
    if (!w.run()) return;
    if (none->isChecked()) return save({{QStringLiteral("cipassword"), QString()}});
    if (!password->text().isEmpty()) save({{QStringLiteral("cipassword"), password->text()}});
}

void ProxmoxSettings::editBool(const QString& key)
{
    const QString was = valueOf(key);
    Window w(this, tr("Edit: %1").arg(title(key)));
    auto* box = check(title(key), was.isEmpty() ? yesByDefault.contains(key) : was == QLatin1String("1"));
    w.add(Window::Left, QString(), box);
    if (w.run()) save({{key, keep(box, was, QStringLiteral("1"), QStringLiteral("0"))}});
}

void ProxmoxSettings::editNumber(const QString& key, int min, int max, int fallback)
{
    const QString was = valueOf(key);
    Window w(this, tr("Edit: %1").arg(title(key)));
    auto* box = number(min, max, was.isEmpty() ? fallback : was.toInt());
    w.add(Window::Left, tr("%1:").arg(title(key)), box);
    if (w.run()) save({{key, keep(box, was)}});
}

void ProxmoxSettings::editChoice(const QString& key)
{
    const QString was = valueOf(key);
    const Items list = choices(key);
    Window w(this, tr("Edit: %1").arg(title(key)));
    auto* box = choice(list, was);
    w.add(Window::Left, tr("%1:").arg(title(key)), box);
    if (key == QLatin1String("bios") && !container_)
        w.add(Window::Wide, QString(), new QLabel(tr("OVMF needs an EFI disk, from Add in Hardware.")));
    if (w.run()) save({{key, keep(box, was)}});
}

QList<std::pair<QString, QString>> ProxmoxSettings::choices(const QString& key) const
{
    if (key == QLatin1String("vmstatestorage")) {
        Items list = items({{"", QT_TR_NOOP("Automatic")}});
        for (const proxmox::Storage& s : storages_) list.append({s.name, s.name});
        return list;
    }
    return choicesOf(key, container_);
}

void ProxmoxSettings::editText(const QString& key)
{
    const QString was = valueOf(key);
    Window w(this, tr("Edit: %1").arg(title(key)));
    if (key == QLatin1String("description")) {
        auto* text = new QPlainTextEdit(was);
        text->setProperty("was", was);
        text->setMinimumHeight(200);
        w.add(Window::Wide, QString(), text);
        if (w.run() && text->toPlainText().trimmed() != was.trimmed()) save({{key, text->toPlainText().trimmed()}});
        return;
    }
    static const QStringList plain = {"name", "hostname", "tags", "ciuser", "startdate"};
    auto* text = line(was, plain.contains(key) ? QString() : tr("default"));
    text->setMinimumWidth(420);
    w.add(Window::Wide, tr("%1:").arg(title(key)), text, plain.contains(key) ? QString() : tr("As in its configuration file; empty for the default"));
    if (w.run()) save({{key, keep(text, was)}});
}

void ProxmoxSettings::resizeDisk()
{
    const Item* i = itemOf(page());
    if (!i) return;
    Window w(this, tr("Resize Disk"));
    w.add(Window::Left, tr("Disk:"), new QLabel(i->id));
    auto* by = number(1, 65536, 1);
    w.add(Window::Left, tr("Size &increment (GiB):"), by, tr("It can only grow; the partitions in it stay as they are"));
    if (!w.run()) return;
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("disk"), i->id);
    q.addQueryItem(QStringLiteral("size"), QStringLiteral("+%1G").arg(by->value()));
    call("PUT", QStringLiteral("resize"), q, true);
}

void ProxmoxSettings::moveDisk()
{
    const Item* i = itemOf(page());
    if (!i) return;
    if (storages_.empty()) return warn(tr("No storage of %1 takes disk images that this login may use.").arg(QString::fromStdString(guest_.node)));
    const QString key = i->id;
    Window w(this, container_ ? tr("Move Volume") : tr("Move Disk"));
    w.add(Window::Left, tr("Disk:"), new QLabel(key));
    auto* storage = storageGrid(storages_, {});
    auto* drop = check(tr("&Delete source"), false);
    w.add(Window::Left, tr("&Target storage:"), storage);
    w.add(Window::Right, QString(), drop, tr("Without it the old one stays, as an unused disk"));
    if (!w.run()) return;
    QUrlQuery q;
    q.addQueryItem(container_ ? QStringLiteral("volume") : QStringLiteral("disk"), key);
    q.addQueryItem(QStringLiteral("storage"), picked(storage));
    if (drop->isChecked()) q.addQueryItem(QStringLiteral("delete"), QStringLiteral("1"));
    call("POST", container_ ? QStringLiteral("move_volume") : QStringLiteral("move_disk"), q, true);
}

void ProxmoxSettings::reassignDisk()
{
    const Item* i = itemOf(page());
    if (!i || !client_) return;
    const QString key = i->id, node = QString::fromStdString(guest_.node);
    std::vector<proxmox::GridRow> guests;
    for (const proxmox::Guest& g : client_->resources().guests)
        if (g.node == guest_.node && g.type == guest_.type && g.vmid != guest_.vmid && !g.isTemplate)
            guests.push_back({QString::number(g.vmid), {QString::number(g.vmid), QString::fromStdString(g.name)}});
    if (guests.empty()) return warn(container_ ? tr("There is no other container on %1 to give it to.").arg(node) : tr("There is no other VM on %1 to give it to.").arg(node));
    Window w(this, tr("Reassign Owner"));
    w.add(Window::Left, container_ ? tr("Volume:") : tr("Disk:"), new QLabel(key));
    QComboBox* target = grid({tr("ID"), tr("Name")}, guests, guests.front().value);
    w.add(Window::Left, tr("&Target guest:"), target);
    // an unused disk stays unused, a container's volume becomes a mount point; a VM's disk gets a bus and number on the target
    const QString fixed = key.startsWith(QLatin1String("unused")) ? QStringLiteral("unused") : container_ ? QStringLiteral("mp") : QString();
    auto* bus = new QComboBox;
    for (const QString& b : driveBuses) bus->addItem(b == QLatin1String("virtio") ? QStringLiteral("VirtIO Block") : b.toUpper(), b);
    bus->setCurrentIndex(std::max(0, bus->findData(busOf(key))));
    auto* number = new QSpinBox;
    auto* slot = new QWidget;
    auto* row = new QHBoxLayout(slot);
    row->setContentsMargins(0, 0, 0, 0);
    row->addWidget(bus, 1);
    row->addWidget(number);
    bus->setVisible(fixed.isEmpty());
    w.add(Window::Left, fixed == QLatin1String("unused") ? tr("Target unused disk:") : container_ ? tr("Target mount point:") : tr("Target &Bus/Device:"), slot,
          tr("The first free one on the target, once its configuration is read"));
    auto rows = std::make_shared<std::vector<proxmox::ConfigRow>>();
    auto suggest = [rows, fixed, bus = QPointer<QComboBox>(bus), number = QPointer<QSpinBox>(number)] {
        if (!bus || !number) return;
        const QString prefix = fixed.isEmpty() ? bus->currentData().toString() : fixed;
        const int count = fixed.isEmpty() ? busSlots(prefix) : 256;
        number->setRange(0, count - 1);
        const QString free = proxmox::freeKey(*rows, prefix, count);
        number->setPrefix(fixed.isEmpty() ? QString() : prefix);
        number->setValue(free.isEmpty() ? 0 : free.mid(prefix.size()).toInt());
    };
    auto read = [this, rows, suggest, target = QPointer<QComboBox>(target)] {
        if (!target || !client_) return;
        rows->clear();
        suggest();
        proxmox::Guest other = guest_;
        other.vmid = picked(target).toInt();
        client_->call("GET", ProxmoxClient::guestPath(other, QStringLiteral("pending")), {}, [rows, suggest](const QByteArray& body) {
            *rows = proxmox::configRows(body, nullptr);
            suggest();
        }, [](const QString&) {});
    };
    connect(bus, &QComboBox::currentIndexChanged, number, suggest);
    connect(target, &QComboBox::currentIndexChanged, number, read);
    read();
    if (!w.run()) return;
    const QString prefix = fixed.isEmpty() ? bus->currentData().toString() : fixed;
    QUrlQuery q;
    q.addQueryItem(container_ ? QStringLiteral("volume") : QStringLiteral("disk"), key);
    q.addQueryItem(QStringLiteral("target-vmid"), picked(target));
    q.addQueryItem(container_ ? QStringLiteral("target-volume") : QStringLiteral("target-disk"), prefix + QString::number(number->value()));
    call("POST", container_ ? QStringLiteral("move_volume") : QStringLiteral("move_disk"), q, true);
}

void ProxmoxSettings::regenerate() { call("PUT", QStringLiteral("cloudinit"), {}, false, false); }

void ProxmoxSettings::remove()
{
    const Item* i = itemOf(page());
    if (!i) return;
    const QString& key = i->id;
    const ConfigRow* r = rowOf(key);
    if (!r) return;
    const bool unused = key.startsWith(QLatin1String("unused"));
    const bool disk = proxmox::isDisk(*r) || key == QLatin1String("efidisk0") || key == QLatin1String("tpmstate0");
    const QString text = unused ? tr("Delete %1? Its data is deleted from the storage; this can't be undone.").arg(r->value)
                         : disk ? tr("Detach %1? Its data stays, as an unused disk.").arg(title(key))
                                : tr("Remove %1?").arg(title(key));
    if (!prompts::confirm(this, windowTitle(), text, unused ? tr("&Delete") : disk ? tr("&Detach") : tr("&Remove"), QStyle::SP_MessageBoxWarning)) return;
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("delete"), key);
    change(q);
}

void ProxmoxSettings::revert()
{
    const Item* i = itemOf(page());
    if (!i) return;
    QStringList keys;
    for (const QString& key : i->keys)
        if (const ConfigRow* r = rowOf(key); r && (r->hasPending || r->deleting)) keys << key;
    if (keys.isEmpty()) return;
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("revert"), keys.join(QLatin1Char(',')));
    change(q);
}

const ConfigRow* ProxmoxSettings::rowOf(const QString& key) const
{
    const auto r = std::find_if(all_.begin(), all_.end(), [&](const ConfigRow& r) { return r.key == key; });
    return r == all_.end() ? nullptr : &*r;
}

QString ProxmoxSettings::valueOf(const QString& key) const
{
    const ConfigRow* r = rowOf(key);
    return !r || r->deleting ? QString() : r->shown();
}

void ProxmoxSettings::save(const QList<std::pair<QString, QString>>& keys)
{
    QUrlQuery q;
    QStringList gone;
    for (const auto& [key, value] : keys) {
        if (value == valueOf(key)) continue;
        if (value.isEmpty()) gone << key;
        else q.addQueryItem(key, QString(value).replace(QLatin1Char('%'), QLatin1String("%25"))); // taken as it is, not as an escape
    }
    if (!gone.isEmpty()) q.addQueryItem(QStringLiteral("delete"), gone.join(QLatin1Char(',')));
    if (!q.isEmpty()) change(q);
}

proxmox::Node ProxmoxSettings::host() const
{
    if (client_)
        for (const proxmox::Node& n : client_->resources().nodes)
            if (n.name == guest_.node) return n;
    return {};
}

void ProxmoxSettings::change(QUrlQuery form) { call(container_ ? "PUT" : "POST", QStringLiteral("config"), std::move(form), !container_); }

void ProxmoxSettings::call(const QByteArray& method, const QString& rest, QUrlQuery form, bool task, bool guarded)
{
    if (!client_) return;
    if (guarded && !digest_.isEmpty()) form.addQueryItem(QStringLiteral("digest"), digest_);
    busy(tr("Saving…"));
    const QPointer<ProxmoxSettings> self = this;
    auto failed = [self](const QString& error) {
        if (!self) return;
        QMessageBox::warning(self, self->windowTitle(), error);
        self->load();
    };
    client_->call(method, ProxmoxClient::guestPath(guest_, rest), proxmox::formBody(form), [self, failed, task](const QByteArray& body) {
        if (!self || !self->client_) return;
        self->client_->refresh();
        if (!task) return self->load();
        self->client_->waitTask(self->guest_.node, body, [self, failed](const QString& error) {
            if (!error.isEmpty()) return failed(error);
            if (self) self->load();
        });
    }, failed);
}

void ProxmoxSettings::busy(const QString& text)
{
    working_ = true;
    note_->setText(text);
    note_->show();
    updateButtons();
}

void ProxmoxSettings::warn(const QString& text) { QMessageBox::warning(this, windowTitle(), text); }

QString ProxmoxSettings::title(const QString& key) const
{
    static const QHash<QString, const char*> fixed = {
        {"memory", QT_TR_NOOP("Memory")}, {"processors", QT_TR_NOOP("Processors")}, {"cores", QT_TR_NOOP("Cores")}, {"swap", QT_TR_NOOP("Swap")},
        {"bios", QT_TR_NOOP("BIOS")}, {"vga", QT_TR_NOOP("Display")}, {"machine", QT_TR_NOOP("Machine")}, {"scsihw", QT_TR_NOOP("SCSI Controller")},
        {"efidisk0", QT_TR_NOOP("EFI Disk")}, {"tpmstate0", QT_TR_NOOP("TPM State")}, {"audio0", QT_TR_NOOP("Audio Device")},
        {"rng0", QT_TR_NOOP("VirtIO RNG")}, {"rootfs", QT_TR_NOOP("Root Disk")}, {"name", QT_TR_NOOP("Name")}, {"hostname", QT_TR_NOOP("Hostname")},
        {"onboot", QT_TR_NOOP("Start at boot")}, {"startup", QT_TR_NOOP("Start/Shutdown order")}, {"ostype", QT_TR_NOOP("OS Type")},
        {"boot", QT_TR_NOOP("Boot Order")}, {"tablet", QT_TR_NOOP("Use tablet for pointer")}, {"hotplug", QT_TR_NOOP("Hotplug")},
        {"acpi", QT_TR_NOOP("ACPI support")}, {"kvm", QT_TR_NOOP("KVM hardware virtualization")}, {"freeze", QT_TR_NOOP("Freeze CPU at startup")},
        {"localtime", QT_TR_NOOP("Use local time for RTC")}, {"startdate", QT_TR_NOOP("RTC start date")},
        {"smbios1", QT_TR_NOOP("SMBIOS settings (type1)")}, {"agent", QT_TR_NOOP("QEMU Guest Agent")}, {"protection", QT_TR_NOOP("Protection")},
        {"spice_enhancements", QT_TR_NOOP("Spice Enhancements")}, {"vmstatestorage", QT_TR_NOOP("VM State storage")},
        {"description", QT_TR_NOOP("Notes")}, {"arch", QT_TR_NOOP("Architecture")}, {"console", QT_TR_NOOP("/dev/console")},
        {"tty", QT_TR_NOOP("TTY count")}, {"cmode", QT_TR_NOOP("Console mode")}, {"unprivileged", QT_TR_NOOP("Unprivileged container")},
        {"features", QT_TR_NOOP("Features")}, {"vmgenid", QT_TR_NOOP("VM Generation ID")}, {"tags", QT_TR_NOOP("Tags")},
        {"ciuser", QT_TR_NOOP("User")}, {"cipassword", QT_TR_NOOP("Password")}, {"searchdomain", QT_TR_NOOP("DNS domain")},
        {"nameserver", QT_TR_NOOP("DNS servers")}, {"sshkeys", QT_TR_NOOP("SSH public key")}, {"ciupgrade", QT_TR_NOOP("Upgrade packages")},
        {"citype", QT_TR_NOOP("Type")}, {"cicustom", QT_TR_NOOP("Custom files")}, {"args", QT_TR_NOOP("Extra arguments")},
        {"hookscript", QT_TR_NOOP("Hook script")}};
    static const QHash<QString, const char*> numbered = {
        {"net", QT_TR_NOOP("Network Device (%1)")}, {"usb", QT_TR_NOOP("USB Device (%1)")}, {"hostpci", QT_TR_NOOP("PCI Device (%1)")},
        {"serial", QT_TR_NOOP("Serial Port (%1)")}, {"parallel", QT_TR_NOOP("Parallel Port (%1)")}, {"virtiofs", QT_TR_NOOP("Virtiofs (%1)")},
        {"numa", QT_TR_NOOP("NUMA node (%1)")}, {"mp", QT_TR_NOOP("Mount Point (%1)")}, {"dev", QT_TR_NOOP("Device Passthrough (%1)")}};
    if (const char* t = fixed.value(key)) return tr(t);
    const QString prefix = busOf(key);
    if (prefix == QLatin1String("unused")) return tr("Unused Disk %1").arg(key.mid(6));
    if (prefix == QLatin1String("ipconfig")) return tr("IP Config (net%1)").arg(key.mid(8));
    if (driveBuses.contains(prefix)) {
        const ConfigRow* r = rowOf(key);
        const QString v = r ? (r->deleting ? r->value : r->shown()) : QString();
        return (isCloudInit(v) ? tr("CloudInit Drive (%1)") : v.contains(QLatin1String("media=cdrom")) ? tr("CD/DVD Drive (%1)") : tr("Hard Disk (%1)")).arg(key);
    }
    if (const char* t = numbered.value(prefix)) return tr(t).arg(key);
    return key;
}

QString ProxmoxSettings::shown(const Item& i) const
{
    const QString& key = i.id;
    auto bracket = [this](QString text, const QStringList& keys) { // the others set, as the web UI shows them
        for (const QString& k : keys)
            if (const QString v = valueOf(k); !v.isEmpty()) text += QStringLiteral(" [%1=%2]").arg(k, v);
        return text;
    };
    if (key == QLatin1String("memory")) {
        const QString current = head(splitProps(valueOf(key)), QStringLiteral("current"));
        const long long memory = current.isEmpty() ? 512 : current.toLongLong();
        if (container_) return mib(memory);
        const QString balloon = valueOf(QStringLiteral("balloon"));
        QString text = balloon == QLatin1String("0") ? mib(memory) + QStringLiteral(" [balloon=0]")
                       : !balloon.isEmpty() && balloon.toLongLong() != memory ? mib(balloon.toLongLong()) + QLatin1Char('/') + mib(memory)
                                                                               : mib(memory);
        return bracket(text, {QStringLiteral("shares")});
    }
    if (key == QLatin1String("swap")) return mib(valueOf(key).isEmpty() ? 512 : valueOf(key).toLongLong());
    if (key == QLatin1String("cores") && container_) {
        const QString cores = valueOf(key);
        return bracket(cores.isEmpty() ? tr("unlimited") : cores, {QStringLiteral("cpulimit"), QStringLiteral("cpuunits")});
    }
    if (key == QLatin1String("processors")) {
        const int sockets = std::max(1, valueOf(QStringLiteral("sockets")).toInt()), cores = std::max(1, valueOf(QStringLiteral("cores")).toInt());
        QString text = tr("%1 (%2 sockets, %3 cores)").arg(sockets * cores).arg(sockets).arg(cores);
        if (const QString type = head(splitProps(valueOf(QStringLiteral("cpu"))), QStringLiteral("cputype")); !type.isEmpty()) text += QStringLiteral(" [%1]").arg(type);
        return bracket(text, {QStringLiteral("numa"), QStringLiteral("vcpus"), QStringLiteral("cpulimit"), QStringLiteral("cpuunits"), QStringLiteral("affinity")});
    }
    const ConfigRow* r = rowOf(key);
    if (!r) {
        static const QHash<QString, const char*> unset = {
            {"vga", QT_TR_NOOP("Default")}, {"machine", QT_TR_NOOP("Default (i440fx)")}, {"localtime", QT_TR_NOOP("Default (Enabled for Windows)")},
            {"searchdomain", QT_TR_NOOP("use host settings")}, {"nameserver", QT_TR_NOOP("use host settings")}, {"cipassword", QT_TR_NOOP("none")},
            {"sshkeys", QT_TR_NOOP("none")}, {"startup", QT_TR_NOOP("order=any")}, {"boot", QT_TR_NOOP("Default")}, {"description", ""},
            {"ostype", QT_TR_NOOP("Other")}, {"vmstatestorage", QT_TR_NOOP("Automatic")}, {"hotplug", QT_TR_NOOP("Disk, Network, USB")},
            {"startdate", QT_TR_NOOP("now")}, {"agent", QT_TR_NOOP("Default (Disabled)")}, {"spice_enhancements", QT_TR_NOOP("none")},
            {"arch", "amd64"}, {"tty", "2"}, {"cmode", "tty"}, {"features", QT_TR_NOOP("none")}};
        if (const auto t = unset.constFind(key); t != unset.constEnd()) return **t ? tr(*t) : QString();
        if (booleans.contains(key)) return yesByDefault.contains(key) ? tr("Yes") : tr("No");
        if (const Items list = choices(key); !list.isEmpty() && list.first().first.isEmpty()) return list.first().second;
        return busOf(key) == QLatin1String("ipconfig") ? QString() : tr("Default");
    }
    const QString v = r->deleting ? r->value : r->shown();
    if (booleans.contains(key)) return v == QLatin1String("1") ? tr("Yes") : tr("No");
    if (key == QLatin1String("vga")) {
        Props p = splitProps(v);
        const QString type = head(p, QStringLiteral("type"));
        setHead(p, QStringLiteral("type"), {});
        const QString rest = joinProps(p);
        return textOf(displayTypes(), type) + (rest.isEmpty() ? QString() : QStringLiteral(" [%1]").arg(rest));
    }
    if (key == QLatin1String("cipassword")) return QStringLiteral("**********");
    if (key == QLatin1String("boot")) {
        const Props p = splitProps(v);
        if (const QString order = prop(p, QStringLiteral("order")); !order.isEmpty()) return order.split(QLatin1Char(';')).join(QStringLiteral(", "));
        static const QHash<QChar, const char*> letters = {{'a', QT_TR_NOOP("Floppy")}, {'c', QT_TR_NOOP("Disk")}, {'d', QT_TR_NOOP("CD-ROM")}, {'n', QT_TR_NOOP("Network")}};
        QStringList out;
        for (const QChar c : head(p, QStringLiteral("legacy")))
            if (const char* t = letters.value(c)) out << tr(t);
        return out.isEmpty() ? v : out.join(QStringLiteral(", "));
    }
    if (key == QLatin1String("smbios1") && v.contains(QLatin1String("base64=1"))) {
        Props p = splitProps(v);
        setProp(p, QStringLiteral("base64"), {});
        for (auto& [name, value] : p)
            if (name != QLatin1String("uuid")) value = QString::fromUtf8(QByteArray::fromBase64(value.toLatin1()));
        return joinProps(p);
    }
    if (key == QLatin1String("sshkeys")) {
        const QStringList keys = QUrl::fromPercentEncoding(v.toUtf8()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        return keys.size() == 1 ? keys.first() : tr("%n keys", nullptr, int(keys.size()));
    }
    if (key == QLatin1String("hotplug") && (v == QLatin1String("0") || v == QLatin1String("1"))) return v == QLatin1String("0") ? tr("Disabled") : tr("Disk, Network, USB");
    if (const Items list = choices(key); !list.isEmpty()) return textOf(list, v);
    if (key == QLatin1String("description")) return v.contains(QLatin1Char('\n')) ? v.section(QLatin1Char('\n'), 0, 0) + QStringLiteral("…") : v;
    return v;
}
