#include "app/ProxmoxConfigDialog.h"
#include "app/Look.h"
#include "app/Prompts.h"
#include "app/ProxmoxClient.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QSpinBox>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>

using proxmox::ConfigRow;

namespace {
const QStringList booleans = {"onboot", "tablet", "acpi", "kvm", "freeze", "localtime", "protection", "console", "numa", "unprivileged"};
const QStringList yesByDefault = {"tablet", "acpi", "kvm", "console"};
const QStringList fixedKeys = {"memory", "sockets", "cores", "cpu", "bios", "vga", "machine", "scsihw", "swap", "rootfs"}; // edited, not removed
int busSlots(const QString& bus) { return bus == QLatin1String("ide") ? 4 : bus == QLatin1String("sata") ? 6 : bus == QLatin1String("virtio") ? 16 : 31; }
QString busOf(const QString& key) { return key.left(key.indexOf(QRegularExpression(QStringLiteral("\\d")))); }
} // namespace

ProxmoxConfigDialog::ProxmoxConfigDialog(ProxmoxClient* client, proxmox::Guest guest, bool options, QWidget* parent)
    : QDialog(parent), client_(client), guest_(std::move(guest)), options_(options), container_(guest_.type == "lxc")
{
    const QString name = QString::fromStdString(guest_.name);
    setWindowTitle(options ? tr("%1 – Options").arg(name) : tr("%1 – Hardware").arg(name));
    table_ = new QTreeWidget;
    table_->setHeaderLabels({options ? tr("Option") : tr("Device"), tr("Setting")});
    table_->setRootIsDecorated(false);
    table_->setUniformRowHeights(true);
    table_->setAllColumnsShowFocus(true);
    table_->setMinimumSize(700, 460);
    connect(table_, &QTreeWidget::itemSelectionChanged, this, &ProxmoxConfigDialog::updateButtons);
    connect(table_, &QTreeWidget::itemActivated, this, [this] {
        if (edit_->isEnabled()) edit();
    });
    note_ = new QLabel;
    note_->setWordWrap(true);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    auto button = [buttons](const QString& text, auto run) {
        QPushButton* b = buttons->addButton(text, QDialogButtonBox::ActionRole);
        connect(b, &QPushButton::clicked, b, run);
        return b;
    };
    if (!options) {
        add_ = buttons->addButton(tr("&Add"), QDialogButtonBox::ActionRole);
        auto* menu = new QMenu(add_);
        menu->addAction(container_ ? tr("&Mount Point…") : tr("&Hard Disk…"), this, &ProxmoxConfigDialog::addDisk);
        if (!container_) menu->addAction(tr("&CD/DVD Drive"), this, &ProxmoxConfigDialog::addCd);
        menu->addAction(tr("&Network Device…"), this, [this] { editNet(nullptr); });
        add_->setMenu(menu);
    }
    edit_ = button(tr("&Edit…"), [this] { edit(); });
    if (!options) {
        resize_ = button(tr("Re&size…"), [this] { resizeDisk(); });
        remove_ = button(tr("&Remove"), [this] { remove(); });
    }
    revert_ = button(tr("Re&vert"), [this] { revert(); });
    revert_->setToolTip(tr("Drops the change that waits for its next start"));

    auto* layout = new QVBoxLayout(this);
    layout->addWidget(table_, 1);
    layout->addWidget(note_);
    layout->addWidget(buttons);
    load();
}

void ProxmoxConfigDialog::load()
{
    if (!client_) return;
    busy(tr("Loading…"));
    const QPointer<ProxmoxConfigDialog> self = this;
    const QString node = QStringLiteral("/nodes/") + QString::fromStdString(guest_.node);
    if (!options_ && !listsLoaded_) { // what Add offers; a login without the right to see them gets none
        listsLoaded_ = true;
        client_->call("GET", node + QStringLiteral("/network?type=any_bridge"), {}, [self](const QByteArray& body) {
            if (self) self->bridges_ = proxmox::bridgeNames(body);
        }, [](const QString&) {});
        client_->call("GET", node + QStringLiteral("/storage?content=%1&enabled=1").arg(container_ ? "rootdir" : "images"), {}, [self](const QByteArray& body) {
            if (self) self->storages_ = proxmox::parseStorages(body);
        }, [](const QString&) {});
    }
    client_->call("GET", ProxmoxClient::guestPath(guest_, QStringLiteral("pending")), {}, [self](const QByteArray& body) {
        if (!self) return;
        self->all_ = proxmox::configRows(body, &self->digest_);
        self->fill();
    }, [self](const QString& error) {
        if (!self) return;
        self->working_ = false;
        self->note_->setText(error);
        self->note_->show();
        self->updateButtons();
    });
}

void ProxmoxConfigDialog::fill()
{
    const ConfigRow* was = selected();
    const QString key = was ? was->key : QString();
    rows_ = proxmox::pageRows(all_, container_, options_);
    table_->clear();
    bool waits = false;
    for (const ConfigRow& r : rows_) {
        auto* item = new QTreeWidgetItem(table_, {title(r), shown(r)});
        if (r.hasPending || r.deleting) {
            waits = true;
            item->setForeground(1, QColor(0xE6, 0x8A, 0x00));
            QFont font = item->font(1);
            font.setStrikeOut(r.deleting);
            item->setFont(1, font);
            item->setToolTip(1, r.deleting ? tr("Removed at its next start") : r.hasValue ? tr("Now: %1").arg(r.value) : tr("Added at its next start"));
        } else if (!r.hasValue) {
            item->setForeground(1, table_->palette().color(QPalette::PlaceholderText));
        }
        if (r.key == key) table_->setCurrentItem(item);
    }
    table_->resizeColumnToContents(0);
    note_->setText(waits ? tr("Orange: waits for its next start.") : QString());
    note_->setVisible(waits);
    working_ = false;
    updateButtons();
}

const ConfigRow* ProxmoxConfigDialog::selected() const
{
    const int i = table_->indexOfTopLevelItem(table_->currentItem());
    return i >= 0 && i < int(rows_.size()) ? &rows_[size_t(i)] : nullptr;
}

void ProxmoxConfigDialog::updateButtons()
{
    const ConfigRow* r = working_ ? nullptr : selected();
    const bool set = r && (r->hasValue || r->hasPending);
    if (add_) add_->setEnabled(!working_);
    edit_->setEnabled(r && !r->deleting && !(container_ && r->key.startsWith(QLatin1String("unused"))));
    if (resize_) resize_->setEnabled(r && proxmox::isDisk(*r) && r->hasValue && !r->hasPending && !r->deleting);
    if (remove_) remove_->setEnabled(set && !r->deleting && !fixedKeys.contains(r->key));
    revert_->setEnabled(r && (r->hasPending || r->deleting));
}

void ProxmoxConfigDialog::edit()
{
    const ConfigRow* r = selected();
    if (!r) return;
    if (r->key.startsWith(QLatin1String("net"))) return editNet(r);
    if (r->key.startsWith(QLatin1String("unused"))) return attach(*r);
    editText(*r);
}

void ProxmoxConfigDialog::editText(const ConfigRow& r)
{
    const bool set = r.hasValue || r.hasPending;
    QString value;
    bool ok = false;
    if (booleans.contains(r.key)) {
        const bool on = set ? r.shown() == QLatin1String("1") : yesByDefault.contains(r.key);
        const QString yes = tr("Yes"), no = tr("No");
        const bool picked = QInputDialog::getItem(this, windowTitle(), tr("%1:").arg(title(r)), {yes, no}, on ? 0 : 1, false, &ok) == yes;
        if (!ok || picked == on) return;
        value = picked ? QStringLiteral("1") : QStringLiteral("0");
    } else if (r.key == QLatin1String("description")) {
        value = QInputDialog::getMultiLineText(this, windowTitle(), tr("%1:").arg(title(r)), r.shown(), &ok).trimmed();
        if (!ok) return;
    } else {
        QInputDialog d(this);
        d.setWindowTitle(windowTitle());
        d.setLabelText(tr("%1:\nAs in its configuration file; empty for the default.").arg(title(r)));
        d.setTextValue(r.shown());
        d.resize(std::max(d.sizeHint().width(), 600), d.sizeHint().height());
        if (d.exec() != QDialog::Accepted) return;
        value = d.textValue().trimmed();
    }
    if (set && value == r.shown()) return;
    QUrlQuery q;
    if (!value.isEmpty()) {
        q.addQueryItem(r.key, value);
    } else if (set) {
        q.addQueryItem(QStringLiteral("delete"), r.key);
    } else {
        return;
    }
    change(q);
}

void ProxmoxConfigDialog::editNet(const ConfigRow* row)
{
    const QString key = row ? row->key : proxmox::freeKey(all_, QStringLiteral("net"), 32);
    if (key.isEmpty()) return warn(tr("It has all the network devices it can have."));
    proxmox::Props props = proxmox::splitProps(row ? row->shown() : QString());
    QDialog d(this);
    d.setWindowTitle(tr("Network Device (%1)").arg(key));
    auto* form = new QFormLayout;

    auto* model = new QComboBox;
    auto* name = new QLineEdit;
    QString mac = props.isEmpty() ? QString() : proxmox::prop(props, QStringLiteral("hwaddr"));
    if (!container_) { // the first item: "virtio=BC:24:…", or "virtio" for a new address
        QString id = QStringLiteral("virtio");
        if (!props.isEmpty()) {
            const auto [n, v] = props.takeFirst();
            id = n.isEmpty() ? v : n;
            mac = n.isEmpty() ? QString() : v;
        }
        static const std::pair<const char*, const char*> models[] = {{"virtio", QT_TR_NOOP("VirtIO (paravirtualized)")}, {"e1000", "Intel E1000"},
                                                                     {"e1000e", "Intel E1000E"}, {"rtl8139", "Realtek RTL8139"}, {"vmxnet3", "VMware vmxnet3"}};
        for (const auto& [m, text] : models) model->addItem(tr(text), QString::fromLatin1(m));
        if (model->findData(id) < 0) model->addItem(id, id);
        model->setCurrentIndex(model->findData(id));
        form->addRow(tr("&Model:"), model);
    } else {
        const QString n = proxmox::prop(props, QStringLiteral("name"));
        name->setText(n.isEmpty() ? QStringLiteral("eth") + key.mid(3) : n);
        form->addRow(tr("&Name:"), name);
    }
    auto* bridge = new QComboBox;
    bridge->setEditable(true);
    bridge->addItems(bridges_);
    const QString was = proxmox::prop(props, QStringLiteral("bridge"));
    bridge->setCurrentText(!was.isEmpty() ? was : bridges_.isEmpty() ? QStringLiteral("vmbr0") : bridges_.first());
    form->addRow(tr("&Bridge:"), bridge);
    auto* vlan = new QSpinBox;
    vlan->setRange(0, 4094);
    vlan->setSpecialValueText(tr("None"));
    vlan->setValue(proxmox::prop(props, QStringLiteral("tag")).toInt());
    form->addRow(tr("&VLAN tag:"), vlan);
    auto* ip = new QLineEdit(proxmox::prop(props, QStringLiteral("ip")));
    auto* gateway = new QLineEdit(proxmox::prop(props, QStringLiteral("gw")));
    auto* ip6 = new QLineEdit(proxmox::prop(props, QStringLiteral("ip6")));
    if (container_) {
        look::hintedRow(form, tr("&IPv4:"), ip, tr("dhcp, or an address with its prefix length, as 192.168.1.20/24; empty for none"));
        form->addRow(tr("&Gateway:"), gateway);
        look::hintedRow(form, tr("IPv&6:"), ip6, tr("dhcp, auto, or an address with its prefix length; empty for none"));
    }
    auto* address = new QLineEdit(mac);
    look::hintedRow(form, tr("M&AC address:"), address, tr("Empty: a new one"));
    auto* firewall = new QCheckBox(tr("&Firewall"));
    firewall->setChecked(proxmox::prop(props, QStringLiteral("firewall")) == QLatin1String("1"));
    auto* down = new QCheckBox(tr("&Disconnected"));
    down->setChecked(proxmox::prop(props, QStringLiteral("link_down")) == QLatin1String("1"));
    form->addRow(QString(), firewall);
    form->addRow(QString(), down);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, &d, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &d, &QDialog::reject);
    auto* layout = new QVBoxLayout(&d);
    layout->addLayout(form);
    layout->addWidget(buttons);
    if (d.exec() != QDialog::Accepted) return;

    const QString newMac = address->text().trimmed();
    if (!container_) {
        const QString id = model->currentData().toString();
        props.prepend(newMac.isEmpty() ? std::pair{QString(), id} : std::pair{id, newMac});
    } else {
        proxmox::setProp(props, QStringLiteral("name"), name->text().trimmed());
        proxmox::setProp(props, QStringLiteral("hwaddr"), newMac);
        proxmox::setProp(props, QStringLiteral("ip"), ip->text().trimmed());
        proxmox::setProp(props, QStringLiteral("gw"), gateway->text().trimmed());
        proxmox::setProp(props, QStringLiteral("ip6"), ip6->text().trimmed());
    }
    proxmox::setProp(props, QStringLiteral("bridge"), bridge->currentText().trimmed());
    proxmox::setProp(props, QStringLiteral("tag"), vlan->value() ? QString::number(vlan->value()) : QString());
    proxmox::setProp(props, QStringLiteral("firewall"), firewall->isChecked() ? QStringLiteral("1") : QString());
    proxmox::setProp(props, QStringLiteral("link_down"), down->isChecked() ? QStringLiteral("1") : QString());
    const QString value = proxmox::joinProps(props);
    if (row && value == row->shown()) return;
    QUrlQuery q;
    q.addQueryItem(key, value);
    change(q);
}

void ProxmoxConfigDialog::attach(const ConfigRow& row)
{
    const auto disk = std::find_if(rows_.begin(), rows_.end(), [](const ConfigRow& r) { return proxmox::isDisk(r); });
    const QString bus = disk != rows_.end() ? busOf(disk->key) : QStringLiteral("scsi");
    const QString key = proxmox::freeKey(all_, bus, busSlots(bus));
    if (key.isEmpty()) return warn(tr("Its %1 bus has no free place.").arg(bus.toUpper()));
    if (!prompts::confirm(this, windowTitle(), tr("Attach %1 as %2?").arg(row.value, key), tr("&Attach"))) return;
    QUrlQuery q;
    q.addQueryItem(key, row.value);
    change(q);
}

void ProxmoxConfigDialog::addDisk()
{
    if (storages_.empty())
        return warn(tr("No storage of %1 takes %2 that this login may use.")
                        .arg(QString::fromStdString(guest_.node), container_ ? tr("containers' disks") : tr("disk images")));
    QDialog d(this);
    d.setWindowTitle(container_ ? tr("Add Mount Point") : tr("Add Hard Disk"));
    auto* form = new QFormLayout;
    auto* bus = new QComboBox;
    auto* path = new QLineEdit;
    if (container_) {
        look::hintedRow(form, tr("&Path:"), path, tr("Where it shows in the container, as /mnt/data"));
    } else {
        static const std::pair<const char*, const char*> buses[] = {{"scsi", "SCSI"}, {"virtio", "VirtIO Block"}, {"sata", "SATA"}, {"ide", "IDE"}};
        for (const auto& [id, text] : buses) bus->addItem(QString::fromLatin1(text), QString::fromLatin1(id));
        const auto disk = std::find_if(rows_.begin(), rows_.end(), [](const ConfigRow& r) { return proxmox::isDisk(r); });
        if (disk != rows_.end()) bus->setCurrentIndex(std::max(0, bus->findData(busOf(disk->key))));
        form->addRow(tr("&Bus:"), bus);
    }
    auto* storage = new QComboBox;
    for (const proxmox::Storage& s : storages_)
        storage->addItem(s.avail > 0 ? tr("%1 (%2 GiB free)").arg(s.name).arg(s.avail >> 30) : s.name);
    form->addRow(tr("&Storage:"), storage);
    auto* size = new QSpinBox;
    size->setRange(1, 65536);
    size->setValue(container_ ? 8 : 32);
    size->setSuffix(tr(" GiB"));
    form->addRow(tr("Si&ze:"), size);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, &d, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &d, &QDialog::reject);
    auto* layout = new QVBoxLayout(&d);
    layout->addLayout(form);
    layout->addWidget(buttons);
    if (d.exec() != QDialog::Accepted) return;

    const QString mount = path->text().trimmed();
    if (container_ && !mount.startsWith(QLatin1Char('/'))) return warn(tr("The path must start with /."));
    const QString prefix = container_ ? QStringLiteral("mp") : bus->currentData().toString();
    const QString key = proxmox::freeKey(all_, prefix, container_ ? 256 : busSlots(prefix));
    if (key.isEmpty()) return warn(tr("Its %1 bus has no free place.").arg(prefix.toUpper()));
    QUrlQuery q;
    q.addQueryItem(key, proxmox::newDisk(storages_[size_t(storage->currentIndex())], size->value(), mount));
    change(q);
}

void ProxmoxConfigDialog::addCd()
{
    QString key = proxmox::freeKey(all_, QStringLiteral("ide"), 4);
    if (key.isEmpty()) key = proxmox::freeKey(all_, QStringLiteral("sata"), 6);
    if (key.isEmpty()) return warn(tr("Its IDE and SATA buses have no free place."));
    QUrlQuery q;
    q.addQueryItem(key, QStringLiteral("none,media=cdrom"));
    change(q);
}

void ProxmoxConfigDialog::resizeDisk()
{
    const ConfigRow* r = selected();
    if (!r) return;
    bool ok = false;
    const int gib = QInputDialog::getInt(this, windowTitle(), tr("Grow %1 by (GiB):\nIt can only grow; the partitions in it stay as they are.").arg(title(*r)),
                                         8, 1, 65536, 1, &ok);
    if (!ok) return;
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("disk"), r->key);
    q.addQueryItem(QStringLiteral("size"), QStringLiteral("+%1G").arg(gib));
    call("PUT", QStringLiteral("resize"), q, true);
}

void ProxmoxConfigDialog::remove()
{
    const ConfigRow* r = selected();
    if (!r) return;
    const bool unused = r->key.startsWith(QLatin1String("unused"));
    const bool disk = proxmox::isDisk(*r) || r->key == QLatin1String("efidisk0") || r->key == QLatin1String("tpmstate0");
    const QString text = unused ? tr("Delete %1? Its data is deleted from the storage; this can't be undone.").arg(r->value)
                         : disk ? tr("Detach %1? Its data stays, as an unused disk.").arg(title(*r))
                                : tr("Remove %1?").arg(title(*r));
    if (!prompts::confirm(this, windowTitle(), text, unused ? tr("&Delete") : disk ? tr("&Detach") : tr("&Remove"), QStyle::SP_MessageBoxWarning)) return;
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("delete"), r->key);
    change(q);
}

void ProxmoxConfigDialog::revert()
{
    if (const ConfigRow* r = selected()) {
        QUrlQuery q;
        q.addQueryItem(QStringLiteral("revert"), r->key);
        change(q);
    }
}

void ProxmoxConfigDialog::change(QUrlQuery form) { call(container_ ? "PUT" : "POST", QStringLiteral("config"), std::move(form), !container_); }

void ProxmoxConfigDialog::call(const QByteArray& method, const QString& rest, QUrlQuery form, bool task)
{
    if (!client_) return;
    if (!digest_.isEmpty()) form.addQueryItem(QStringLiteral("digest"), digest_); // refused if it changed meanwhile
    busy(tr("Saving…"));
    const QPointer<ProxmoxConfigDialog> self = this;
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

void ProxmoxConfigDialog::busy(const QString& text)
{
    working_ = true;
    note_->setText(text);
    note_->show();
    updateButtons();
}

void ProxmoxConfigDialog::warn(const QString& text) { QMessageBox::warning(this, windowTitle(), text); }

QString ProxmoxConfigDialog::title(const ConfigRow& r) const
{
    static const QHash<QString, const char*> fixed = {
        {"memory", QT_TR_NOOP("Memory")}, {"balloon", QT_TR_NOOP("Minimum memory")}, {"shares", QT_TR_NOOP("Memory shares")},
        {"sockets", QT_TR_NOOP("Sockets")}, {"cores", QT_TR_NOOP("Cores")}, {"cpu", QT_TR_NOOP("Processor type")}, {"vcpus", QT_TR_NOOP("vCPUs")},
        {"cpulimit", QT_TR_NOOP("CPU limit")}, {"cpuunits", QT_TR_NOOP("CPU units")}, {"numa", QT_TR_NOOP("NUMA")},
        {"affinity", QT_TR_NOOP("CPU affinity")}, {"bios", QT_TR_NOOP("BIOS")}, {"vga", QT_TR_NOOP("Display")}, {"machine", QT_TR_NOOP("Machine")},
        {"scsihw", QT_TR_NOOP("SCSI controller")}, {"efidisk0", QT_TR_NOOP("EFI disk")}, {"tpmstate0", QT_TR_NOOP("TPM state")},
        {"audio0", QT_TR_NOOP("Audio device")}, {"rng0", QT_TR_NOOP("VirtIO RNG")}, {"swap", QT_TR_NOOP("Swap")}, {"rootfs", QT_TR_NOOP("Root disk")},
        {"name", QT_TR_NOOP("Name")}, {"hostname", QT_TR_NOOP("Name")}, {"onboot", QT_TR_NOOP("Start at boot")},
        {"startup", QT_TR_NOOP("Start/shutdown order")}, {"ostype", QT_TR_NOOP("OS type")}, {"boot", QT_TR_NOOP("Boot order")},
        {"tablet", QT_TR_NOOP("Use tablet for pointer")}, {"hotplug", QT_TR_NOOP("Hotplug")}, {"acpi", QT_TR_NOOP("ACPI support")},
        {"kvm", QT_TR_NOOP("KVM hardware virtualization")}, {"freeze", QT_TR_NOOP("Freeze CPU at startup")},
        {"localtime", QT_TR_NOOP("Use local time for RTC")}, {"startdate", QT_TR_NOOP("RTC start date")}, {"smbios1", QT_TR_NOOP("SMBIOS settings")},
        {"agent", QT_TR_NOOP("QEMU guest agent")}, {"protection", QT_TR_NOOP("Protection")}, {"spice_enhancements", QT_TR_NOOP("SPICE enhancements")},
        {"vmstatestorage", QT_TR_NOOP("VM state storage")}, {"description", QT_TR_NOOP("Notes")}, {"arch", QT_TR_NOOP("Architecture")},
        {"console", QT_TR_NOOP("/dev/console")}, {"tty", QT_TR_NOOP("TTY count")}, {"cmode", QT_TR_NOOP("Console mode")},
        {"unprivileged", QT_TR_NOOP("Unprivileged container")}, {"features", QT_TR_NOOP("Features")}, {"vmgenid", QT_TR_NOOP("VM generation ID")},
        {"tags", QT_TR_NOOP("Tags")}};
    static const QHash<QString, const char*> numbered = {
        {"net", QT_TR_NOOP("Network device (%1)")}, {"usb", QT_TR_NOOP("USB device (%1)")}, {"hostpci", QT_TR_NOOP("PCI device (%1)")},
        {"serial", QT_TR_NOOP("Serial port (%1)")}, {"parallel", QT_TR_NOOP("Parallel port (%1)")}, {"unused", QT_TR_NOOP("Unused disk (%1)")},
        {"virtiofs", QT_TR_NOOP("Virtiofs (%1)")}, {"numa", QT_TR_NOOP("NUMA node (%1)")}, {"mp", QT_TR_NOOP("Mount point (%1)")},
        {"dev", QT_TR_NOOP("Device passthrough (%1)")}, {"ipconfig", QT_TR_NOOP("IP config (%1)")}};
    if (const char* t = fixed.value(r.key)) return tr(t);
    const QString prefix = busOf(r.key);
    if (QStringList{"ide", "sata", "scsi", "virtio"}.contains(prefix))
        return (proxmox::isDisk(r) ? tr("Hard disk (%1)") : tr("CD/DVD drive (%1)")).arg(r.key);
    if (const char* t = numbered.value(prefix)) return tr(t).arg(r.key);
    return r.key;
}

QString ProxmoxConfigDialog::shown(const ConfigRow& r) const
{
    if (!r.hasValue && !r.hasPending && r.key == QLatin1String("description")) return {};
    if (!r.hasValue && !r.hasPending)
        return booleans.contains(r.key) && r.key != QLatin1String("localtime") ? (yesByDefault.contains(r.key) ? tr("Yes") : tr("No")) : tr("Default");
    QString v = r.deleting ? r.value : r.shown();
    if (r.key == QLatin1String("memory") && v.startsWith(QLatin1String("current="))) v = proxmox::prop(proxmox::splitProps(v), QStringLiteral("current"));
    if (booleans.contains(r.key)) return v == QLatin1String("1") ? tr("Yes") : tr("No");
    bool number = false;
    v.toLongLong(&number);
    if (number && (r.key == QLatin1String("memory") || r.key == QLatin1String("balloon") || r.key == QLatin1String("swap"))) return tr("%1 MiB").arg(v);
    if (r.key == QLatin1String("description")) return v.contains(QLatin1Char('\n')) ? v.section(QLatin1Char('\n'), 0, 0) + QStringLiteral("…") : v;
    return v;
}
