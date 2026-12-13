#include "app/ProxmoxConfigDialog.h"
#include "app/Look.h"
#include "app/Prompts.h"
#include "app/ProxmoxClient.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QSpinBox>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>

using proxmox::ConfigRow;
using proxmox::Props;

namespace {
const QStringList booleans = {"onboot", "tablet", "acpi", "kvm", "freeze", "localtime", "protection", "console", "numa", "unprivileged"};
const QStringList yesByDefault = {"tablet", "acpi", "kvm", "console"};
const QStringList fixedKeys = {"memory", "sockets", "cores", "cpu", "bios", "vga", "machine", "scsihw", "swap", "rootfs"}; // edited, not removed
const QStringList memoryKeys = {"memory", "balloon", "shares", "swap"};
const QStringList cpuKeys = {"sockets", "cores", "cpu", "vcpus", "cpulimit", "cpuunits", "numa", "affinity"};
int busSlots(const QString& bus) { return bus == QLatin1String("ide") ? 4 : bus == QLatin1String("sata") ? 6 : bus == QLatin1String("virtio") ? 16 : 31; }
QString busOf(const QString& key) { return key.left(key.indexOf(QRegularExpression(QStringLiteral("\\d")))); }

using Items = QList<std::pair<QString, QString>>; // what is saved, what it shows
Items items(std::initializer_list<std::pair<const char*, const char*>> list)
{
    Items out;
    for (const auto& [value, text] : list) out.append({QString::fromLatin1(value), QCoreApplication::translate("ProxmoxConfigDialog", text)});
    return out;
}

// The fields remember what they showed first, so that a form saves only what was changed.
QComboBox* choice(const Items& list, const QString& current, bool editable = false) // editable: typed text is taken as it is
{
    auto* box = new QComboBox;
    box->setEditable(editable);
    box->setInsertPolicy(QComboBox::NoInsert);
    for (const auto& [value, text] : list) box->addItem(text, value);
    if (box->findData(current) < 0 && !(editable && current.isEmpty())) box->addItem(current.isEmpty() ? QCoreApplication::translate("ProxmoxConfigDialog", "Default") : current, current);
    box->setCurrentIndex(box->findData(current));
    box->setProperty("was", current);
    return box;
}
QString picked(const QComboBox* box)
{
    const int i = box->currentIndex();
    if (box->isEditable() && (i < 0 || box->currentText() != box->itemText(i))) return box->currentText().trimmed();
    return box->currentData().toString();
}
QSpinBox* number(int min, int max, int value, const QString& suffix = {}, const QString& special = {}) // special: the minimum's, the default
{
    auto* box = new QSpinBox;
    box->setRange(min, std::max(max, value));
    box->setValue(value);
    box->setSuffix(suffix);
    box->setSpecialValueText(special);
    box->setProperty("was", value);
    return box;
}
QCheckBox* check(const QString& text, bool on)
{
    auto* box = new QCheckBox(text);
    box->setChecked(on);
    box->setProperty("was", on);
    return box;
}

// a whole key: as it was, unless changed
QString keep(const QComboBox* box, const QString& was) { return picked(box) == box->property("was").toString() ? was : picked(box); }
QString keep(const QSpinBox* box, const QString& was)
{
    if (box->value() == box->property("was").toInt()) return was;
    return !box->specialValueText().isEmpty() && box->value() == box->minimum() ? QString() : QString::number(box->value());
}
QString keep(const QCheckBox* box, const QString& was) { return box->isChecked() == box->property("was").toBool() ? was : box->isChecked() ? QStringLiteral("1") : QString(); }

// "host" in "host,flags=…" as in "cputype=host,flags=…"
QString head(const Props& p, const QString& name)
{
    const QString named = proxmox::prop(p, name);
    return !named.isEmpty() || p.isEmpty() || !p.first().first.isEmpty() ? named : p.first().second;
}
void setHead(Props& p, const QString& name, const QString& value)
{
    auto i = std::find_if(p.begin(), p.end(), [&](const auto& item) { return item.first == name; });
    if (i == p.end() && !p.isEmpty() && p.first().first.isEmpty()) i = p.begin();
    if (i == p.end()) {
        if (!value.isEmpty()) p.prepend({QString(), value});
    } else if (value.isEmpty()) {
        p.erase(i);
    } else {
        i->second = value;
    }
}

ConfigRow named(const QString& key)
{
    ConfigRow r;
    r.key = key;
    return r;
}

QString volume(const Props& p, const QString& name)
{
    const QString size = proxmox::prop(p, QStringLiteral("size"));
    return size.isEmpty() ? head(p, name) : head(p, name) + QStringLiteral(", ") + size;
}

// one property of a property string, if changed
void put(Props& p, const QComboBox* box, const QString& name)
{
    if (picked(box) != box->property("was").toString()) proxmox::setProp(p, name, picked(box));
}
void put(Props& p, const QCheckBox* box, const QString& name, const QString& on = QStringLiteral("1"), const QString& off = {})
{
    if (box->isChecked() != box->property("was").toBool()) proxmox::setProp(p, name, box->isChecked() ? on : off);
}
void put(Props& p, const QSpinBox* box, const QString& name, int fallback) // Proxmox's default is left out
{
    if (box->value() != box->property("was").toInt()) proxmox::setProp(p, name, box->value() == fallback ? QString() : QString::number(box->value()));
}
void putHead(Props& p, const QComboBox* box, const QString& name)
{
    if (picked(box) != box->property("was").toString()) setHead(p, name, picked(box));
}

struct Form {
    QDialog dialog;
    QFormLayout* rows = new QFormLayout;
    Form(QWidget* parent, const QString& title) : dialog(parent)
    {
        dialog.setWindowTitle(title);
        (new QVBoxLayout(&dialog))->addLayout(rows);
    }
    void hide(QWidget* field) // not shown, still the dialog's
    {
        field->setParent(&dialog);
        field->hide();
    }
    bool run()
    {
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        dialog.layout()->addWidget(buttons);
        return dialog.exec() == QDialog::Accepted;
    }
};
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
        if (!container_) {
            menu->addSeparator();
            QAction* efi = menu->addAction(tr("&EFI Disk…"), this, [this] { addStateDisk(false); });
            QAction* tpm = menu->addAction(tr("&TPM State…"), this, [this] { addStateDisk(true); });
            menu->addAction(tr("&USB Device…"), this, [this] { editUsb(nullptr); });
            menu->addAction(tr("&PCI Device…"), this, [this] { editPci(nullptr); });
            menu->addAction(tr("&Serial Port…"), this, [this] { editSerial(nullptr); });
            QAction* audio = menu->addAction(tr("&Audio Device…"), this, &ProxmoxConfigDialog::editAudio);
            QAction* rng = menu->addAction(tr("&VirtIO RNG…"), this, &ProxmoxConfigDialog::editRng);
            connect(menu, &QMenu::aboutToShow, this, [this, efi, tpm, audio, rng] { // one of each
                efi->setEnabled(valueOf(QStringLiteral("efidisk0")).isEmpty());
                tpm->setEnabled(valueOf(QStringLiteral("tpmstate0")).isEmpty());
                audio->setEnabled(valueOf(QStringLiteral("audio0")).isEmpty());
                rng->setEnabled(valueOf(QStringLiteral("rng0")).isEmpty());
            });
        }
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
    if (!listsLoaded_) { // what the forms offer; a login without the right to see them gets none
        listsLoaded_ = true;
        const QString node = QStringLiteral("/nodes/") + QString::fromStdString(guest_.node);
        const QPointer<ProxmoxClient> client = client_;
        std::function<void(const QString&, std::function<void(ProxmoxConfigDialog&, const QByteArray&)>)> get =
            [client, self, node](const QString& path, std::function<void(ProxmoxConfigDialog&, const QByteArray&)> got) {
                if (client) client->call("GET", node + path, {}, [self, got](const QByteArray& body) {
                    if (self) got(*self, body);
                }, [](const QString&) {});
            };
        if (!options_ || !container_)
            get(QStringLiteral("/storage?content=%1&enabled=1").arg(container_ ? "rootdir" : "images"),
                [](ProxmoxConfigDialog& d, const QByteArray& body) { d.storages_ = proxmox::parseStorages(body); });
        if (!options_)
            get(QStringLiteral("/network?type=any_bridge"), [](ProxmoxConfigDialog& d, const QByteArray& body) { d.bridges_ = proxmox::bridgeNames(body); });
        if (!options_ && !container_) {
            get(QStringLiteral("/storage?content=iso&enabled=1"), [get](ProxmoxConfigDialog&, const QByteArray& body) {
                for (const QString& storage : proxmox::storageNames(body))
                    get(QStringLiteral("/storage/%1/content?content=iso").arg(storage), [](ProxmoxConfigDialog& d, const QByteArray& body) {
                        d.isos_ << proxmox::volumeIds(body);
                        d.isos_.sort();
                    });
            });
            get(QStringLiteral("/hardware/usb"), [](ProxmoxConfigDialog& d, const QByteArray& body) { d.usb_ = proxmox::usbDevices(body); });
            get(QStringLiteral("/hardware/pci"), [](ProxmoxConfigDialog& d, const QByteArray& body) { d.pci_ = proxmox::pciDevices(body); });
        }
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
    const QString& key = r->key;
    const QString prefix = busOf(key);
    if (prefix == QLatin1String("net")) return editNet(r);
    if (prefix == QLatin1String("unused")) return attach(*r);
    if (memoryKeys.contains(key)) return editMemory();
    if (cpuKeys.contains(key)) return editProcessors();
    if (key == QLatin1String("rootfs") || prefix == QLatin1String("mp")) return editMount(*r);
    if (QStringList{"ide", "sata", "scsi", "virtio"}.contains(prefix)) return proxmox::isDisk(*r) ? editDisk(*r) : editCd(*r);
    if (prefix == QLatin1String("usb")) return editUsb(r);
    if (prefix == QLatin1String("hostpci")) return editPci(r);
    if (prefix == QLatin1String("serial")) return editSerial(r);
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
    if (key == QLatin1String("tty")) return editNumber(*r, 0, 6, 2);
    if (const Items list = choices(key); !list.isEmpty()) return editChoice(*r, list);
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
        const bool plain = QStringList{"name", "hostname", "tags"}.contains(r.key);
        d.setLabelText(plain ? tr("%1:").arg(title(r)) : tr("%1:\nAs in its configuration file; empty for the default.").arg(title(r)));
        d.setTextValue(r.shown());
        d.resize(std::max(d.sizeHint().width(), 600), d.sizeHint().height());
        if (d.exec() != QDialog::Accepted) return;
        value = d.textValue().trimmed();
    }
    save({{r.key, value}});
}

void ProxmoxConfigDialog::editNet(const ConfigRow* row)
{
    const QString key = row ? row->key : proxmox::freeKey(all_, QStringLiteral("net"), 32);
    if (key.isEmpty()) return warn(tr("It has all the network devices it can have."));
    Props props = proxmox::splitProps(row ? row->shown() : QString());
    Form f(this, tr("Network Device (%1)").arg(key));

    QComboBox* model = nullptr;
    auto* name = new QLineEdit;
    QString mac = props.isEmpty() ? QString() : proxmox::prop(props, QStringLiteral("hwaddr"));
    if (!container_) { // the first item: "virtio=BC:24:…", or "virtio" for a new address
        QString id = QStringLiteral("virtio");
        if (!props.isEmpty()) {
            const auto [n, v] = props.takeFirst();
            id = n.isEmpty() ? v : n;
            mac = n.isEmpty() ? QString() : v;
        }
        model = choice(items({{"virtio", QT_TR_NOOP("VirtIO (paravirtualized)")}, {"e1000", "Intel E1000"}, {"e1000e", "Intel E1000E"},
                              {"rtl8139", "Realtek RTL8139"}, {"vmxnet3", "VMware vmxnet3"}}),
                       id);
        f.rows->addRow(tr("&Model:"), model);
        f.hide(name);
    } else {
        const QString n = proxmox::prop(props, QStringLiteral("name"));
        name->setText(n.isEmpty() ? QStringLiteral("eth") + key.mid(3) : n);
        f.rows->addRow(tr("&Name:"), name);
    }
    auto* bridge = new QComboBox;
    bridge->setEditable(true);
    bridge->addItems(bridges_);
    const QString was = proxmox::prop(props, QStringLiteral("bridge"));
    bridge->setCurrentText(!was.isEmpty() ? was : bridges_.isEmpty() ? QStringLiteral("vmbr0") : bridges_.first());
    f.rows->addRow(tr("&Bridge:"), bridge);
    auto* vlan = number(0, 4094, proxmox::prop(props, QStringLiteral("tag")).toInt(), {}, tr("None"));
    f.rows->addRow(tr("&VLAN tag:"), vlan);
    auto* ip = new QLineEdit(proxmox::prop(props, QStringLiteral("ip")));
    auto* gateway = new QLineEdit(proxmox::prop(props, QStringLiteral("gw")));
    auto* ip6 = new QLineEdit(proxmox::prop(props, QStringLiteral("ip6")));
    if (container_) {
        look::hintedRow(f.rows, tr("&IPv4:"), ip, tr("dhcp, or an address with its prefix length, as 192.168.1.20/24; empty for none"));
        f.rows->addRow(tr("&Gateway:"), gateway);
        look::hintedRow(f.rows, tr("IPv&6:"), ip6, tr("dhcp, auto, or an address with its prefix length; empty for none"));
    } else {
        for (QWidget* w : {ip, gateway, ip6}) f.hide(w);
    }
    auto* address = new QLineEdit(mac);
    look::hintedRow(f.rows, tr("M&AC address:"), address, tr("Empty: a new one"));
    auto* firewall = check(tr("&Firewall"), proxmox::prop(props, QStringLiteral("firewall")) == QLatin1String("1"));
    auto* down = check(tr("&Disconnected"), proxmox::prop(props, QStringLiteral("link_down")) == QLatin1String("1"));
    f.rows->addRow(QString(), firewall);
    f.rows->addRow(QString(), down);
    if (!f.run()) return;

    const QString newMac = address->text().trimmed();
    if (!container_) {
        const QString id = picked(model);
        props.prepend(newMac.isEmpty() ? std::pair{QString(), id} : std::pair{id, newMac});
    } else {
        proxmox::setProp(props, QStringLiteral("name"), name->text().trimmed());
        proxmox::setProp(props, QStringLiteral("hwaddr"), newMac);
        proxmox::setProp(props, QStringLiteral("ip"), ip->text().trimmed());
        proxmox::setProp(props, QStringLiteral("gw"), gateway->text().trimmed());
        proxmox::setProp(props, QStringLiteral("ip6"), ip6->text().trimmed());
    }
    proxmox::setProp(props, QStringLiteral("bridge"), bridge->currentText().trimmed());
    put(props, vlan, QStringLiteral("tag"), 0);
    put(props, firewall, QStringLiteral("firewall"));
    put(props, down, QStringLiteral("link_down"));
    save({{key, proxmox::joinProps(props)}});
}

void ProxmoxConfigDialog::editMemory()
{
    const proxmox::Node node = host();
    const int top = node.maxmem > 0 ? int(node.maxmem >> 20) : 4 << 20;
    const QString wasMemory = valueOf(QStringLiteral("memory"));
    const QString current = head(proxmox::splitProps(wasMemory), QStringLiteral("current"));
    const int memory = current.isEmpty() ? 512 : current.toInt();
    Form f(this, tr("Memory"));
    auto* size = number(16, top, memory, tr(" MiB"));
    size->setSingleStep(256);
    f.rows->addRow(tr("&Memory:"), size);
    if (container_) {
        const QString wasSwap = valueOf(QStringLiteral("swap"));
        auto* swap = number(0, top, wasSwap.isEmpty() ? 512 : wasSwap.toInt(), tr(" MiB"));
        swap->setSingleStep(256);
        f.rows->addRow(tr("&Swap:"), swap);
        if (f.run()) save({{QStringLiteral("memory"), keep(size, wasMemory)}, {QStringLiteral("swap"), keep(swap, wasSwap)}});
        return;
    }
    const QString wasBalloon = valueOf(QStringLiteral("balloon")), wasShares = valueOf(QStringLiteral("shares"));
    auto* balloon = check(tr("&Ballooning device"), wasBalloon != QLatin1String("0"));
    auto* minimum = number(16, top, wasBalloon.toInt() > 0 ? wasBalloon.toInt() : memory, tr(" MiB"));
    minimum->setSingleStep(256);
    auto* shares = number(0, 50000, wasShares.isEmpty() ? 1000 : wasShares.toInt());
    f.rows->addRow(QString(), balloon);
    look::hintedRow(f.rows, tr("M&inimum memory:"), minimum, tr("When the host runs short, the guest gives memory back down to this"));
    look::hintedRow(f.rows, tr("S&hares:"), shares, tr("Its weight against the other guests then; 0: it gives none back"));
    auto enable = [balloon, minimum, shares] {
        minimum->setEnabled(balloon->isChecked());
        shares->setEnabled(balloon->isChecked());
    };
    connect(balloon, &QCheckBox::toggled, &f.dialog, enable);
    enable();
    if (!f.run()) return;
    QString min; // empty: as much as it has
    if (!balloon->isChecked()) min = QStringLiteral("0");
    else if (minimum->value() < size->value()) min = wasBalloon.toInt() == minimum->value() ? wasBalloon : QString::number(minimum->value());
    save({{QStringLiteral("memory"), keep(size, wasMemory)}, {QStringLiteral("balloon"), min},
          {QStringLiteral("shares"), balloon->isChecked() ? keep(shares, wasShares) : wasShares}});
}

void ProxmoxConfigDialog::editProcessors()
{
    const int top = host().maxcpu > 0 ? host().maxcpu : 512;
    const QString wasCores = valueOf(QStringLiteral("cores")), wasLimit = valueOf(QStringLiteral("cpulimit")), wasUnits = valueOf(QStringLiteral("cpuunits"));
    const QString wasSockets = valueOf(QStringLiteral("sockets")), wasVcpus = valueOf(QStringLiteral("vcpus")), wasNuma = valueOf(QStringLiteral("numa"));
    const QString wasAffinity = valueOf(QStringLiteral("affinity"));
    Props cpu = proxmox::splitProps(valueOf(QStringLiteral("cpu")));
    Form f(this, tr("Processors"));
    auto* sockets = number(1, 4, wasSockets.isEmpty() ? 1 : wasSockets.toInt());
    if (!container_) f.rows->addRow(tr("&Sockets:"), sockets);
    else f.hide(sockets);
    auto* cores = container_ ? number(0, top, wasCores.toInt(), {}, tr("All of the host's")) : number(1, top, wasCores.isEmpty() ? 1 : wasCores.toInt());
    f.rows->addRow(tr("&Cores:"), cores);
    auto* type = choice(items({{"", QT_TR_NOOP("Default (kvm64)")}, {"host", QT_TR_NOOP("host: all of the host's features")}, {"x86-64-v2-AES", "x86-64-v2-AES"},
                               {"x86-64-v3", "x86-64-v3"}, {"x86-64-v4", "x86-64-v4"}, {"max", "max"}, {"kvm64", "kvm64"}, {"qemu64", "qemu64"}}),
                        head(cpu, QStringLiteral("cputype")), true);
    auto* vcpus = number(0, 4 * top, wasVcpus.toInt(), {}, tr("All"));
    if (!container_) {
        look::hintedRow(f.rows, tr("&Type:"), type, tr("x86-64-v2-AES runs on most hosts, for moving it between them"));
        look::hintedRow(f.rows, tr("v&CPUs:"), vcpus, tr("How many of them it starts with; more can be added while it runs"));
    } else {
        f.hide(type);
        f.hide(vcpus);
    }
    auto* limit = new QDoubleSpinBox;
    limit->setRange(0, 128);
    limit->setSingleStep(0.5);
    limit->setSpecialValueText(tr("Unlimited"));
    limit->setValue(wasLimit.toDouble());
    look::hintedRow(f.rows, tr("CPU &limit:"), limit, tr("At most this many processors' time"));
    auto* units = number(0, 262144, wasUnits.toInt(), {}, tr("Default"));
    look::hintedRow(f.rows, tr("CPU &units:"), units, tr("Its weight against the other guests"));
    auto* affinity = new QLineEdit(wasAffinity);
    auto* numa = check(tr("&NUMA"), wasNuma == QLatin1String("1"));
    if (!container_) {
        look::hintedRow(f.rows, tr("&Affinity:"), affinity, tr("The host's cores it may run on, as 0-3,8; empty for any"));
        f.rows->addRow(QString(), numa);
    } else {
        f.hide(affinity);
        f.hide(numa);
    }
    if (!f.run()) return;
    const QString cpulimit = limit->value() == wasLimit.toDouble() ? wasLimit : limit->value() > 0 ? QString::number(limit->value()) : QString();
    QList<std::pair<QString, QString>> values = {{QStringLiteral("cores"), keep(cores, wasCores)}, {QStringLiteral("cpulimit"), cpulimit},
                                                 {QStringLiteral("cpuunits"), keep(units, wasUnits)}};
    if (!container_) {
        putHead(cpu, type, QStringLiteral("cputype"));
        values += {{QStringLiteral("sockets"), keep(sockets, wasSockets)}, {QStringLiteral("cpu"), proxmox::joinProps(cpu)},
                   {QStringLiteral("vcpus"), keep(vcpus, wasVcpus)}, {QStringLiteral("numa"), keep(numa, wasNuma)},
                   {QStringLiteral("affinity"), affinity->text().trimmed()}};
    }
    save(values);
}

void ProxmoxConfigDialog::editDisk(const ConfigRow& r)
{
    Props p = proxmox::splitProps(r.shown());
    const QString bus = busOf(r.key);
    const bool fast = bus == QLatin1String("scsi") || bus == QLatin1String("virtio");
    Form f(this, title(r));
    f.rows->addRow(tr("Disk:"), new QLabel(volume(p, QStringLiteral("file"))));
    auto* cache = choice(items({{"", QT_TR_NOOP("Default (no cache)")}, {"directsync", QT_TR_NOOP("Direct sync")}, {"writethrough", QT_TR_NOOP("Write through")},
                                {"writeback", QT_TR_NOOP("Write back")}, {"unsafe", QT_TR_NOOP("Write back (unsafe)")}, {"none", QT_TR_NOOP("No cache")}}),
                         proxmox::prop(p, QStringLiteral("cache")));
    f.rows->addRow(tr("&Cache:"), cache);
    auto* aio = choice(items({{"", QT_TR_NOOP("Default (io_uring)")}, {"io_uring", "io_uring"}, {"native", "native"}, {"threads", "threads"}}),
                       proxmox::prop(p, QStringLiteral("aio")));
    f.rows->addRow(tr("Async &IO:"), aio);
    auto* discard = check(tr("&Discard: the storage frees what the guest deletes"), proxmox::prop(p, QStringLiteral("discard")) == QLatin1String("on"));
    auto* iothread = check(tr("IO &thread"), proxmox::prop(p, QStringLiteral("iothread")) == QLatin1String("1"));
    auto* ssd = check(tr("SSD &emulation"), proxmox::prop(p, QStringLiteral("ssd")) == QLatin1String("1"));
    auto* readOnly = check(tr("Read-&only"), proxmox::prop(p, QStringLiteral("ro")) == QLatin1String("1"));
    auto* backup = check(tr("&Backup"), proxmox::prop(p, QStringLiteral("backup")) != QLatin1String("0"));
    auto* replicate = check(tr("Skip &replication"), proxmox::prop(p, QStringLiteral("replicate")) == QLatin1String("0"));
    f.rows->addRow(QString(), discard);
    for (const auto& [box, shown] : {std::pair{iothread, fast}, {ssd, bus != QLatin1String("virtio")}, {readOnly, fast}}) {
        if (shown) f.rows->addRow(QString(), box);
        else f.hide(box);
    }
    f.rows->addRow(QString(), backup);
    f.rows->addRow(QString(), replicate);
    if (!f.run()) return;
    put(p, cache, QStringLiteral("cache"));
    put(p, aio, QStringLiteral("aio"));
    put(p, discard, QStringLiteral("discard"), QStringLiteral("on"));
    put(p, iothread, QStringLiteral("iothread"));
    put(p, ssd, QStringLiteral("ssd"));
    put(p, readOnly, QStringLiteral("ro"));
    put(p, backup, QStringLiteral("backup"), {}, QStringLiteral("0"));
    put(p, replicate, QStringLiteral("replicate"), QStringLiteral("0"), {});
    save({{r.key, proxmox::joinProps(p)}});
}

void ProxmoxConfigDialog::editCd(const ConfigRow& r)
{
    Props p = proxmox::splitProps(r.shown());
    Items list = items({{"none", QT_TR_NOOP("No disc")}, {"cdrom", QT_TR_NOOP("The host's drive")}});
    for (const QString& iso : isos_) list.append({iso, iso});
    Form f(this, title(r));
    auto* media = choice(list, head(p, QStringLiteral("file")), true);
    media->setMinimumContentsLength(40);
    look::hintedRow(f.rows, tr("&Disc:"), media, tr("An ISO image from the host's storage"));
    if (!f.run()) return;
    const QString now = picked(media);
    if (now.isEmpty() || now == head(p, QStringLiteral("file"))) return;
    setHead(p, QStringLiteral("file"), now);
    proxmox::setProp(p, QStringLiteral("size"), {});
    save({{r.key, proxmox::joinProps(p)}});
}

void ProxmoxConfigDialog::editMount(const ConfigRow& r)
{
    Props p = proxmox::splitProps(r.shown());
    const bool root = r.key == QLatin1String("rootfs");
    Form f(this, title(r));
    f.rows->addRow(tr("Disk:"), new QLabel(volume(p, QStringLiteral("volume"))));
    auto* path = new QLineEdit(proxmox::prop(p, QStringLiteral("mp")));
    if (!root) f.rows->addRow(tr("&Path:"), path);
    else f.hide(path);
    auto* acl = choice(items({{"", QT_TR_NOOP("Default")}, {"1", QT_TR_NOOP("On")}, {"0", QT_TR_NOOP("Off")}}), proxmox::prop(p, QStringLiteral("acl")));
    f.rows->addRow(tr("&ACLs:"), acl);
    auto* backup = check(tr("&Backup"), proxmox::prop(p, QStringLiteral("backup")) == QLatin1String("1"));
    auto* readOnly = check(tr("Read-&only"), proxmox::prop(p, QStringLiteral("ro")) == QLatin1String("1"));
    auto* replicate = check(tr("Skip &replication"), proxmox::prop(p, QStringLiteral("replicate")) == QLatin1String("0"));
    for (QCheckBox* box : {backup, readOnly}) {
        if (!root) f.rows->addRow(QString(), box);
        else f.hide(box);
    }
    f.rows->addRow(QString(), replicate);
    if (!f.run()) return;
    if (!root && !path->text().trimmed().startsWith(QLatin1Char('/'))) return warn(tr("The path must start with /."));
    if (!root) proxmox::setProp(p, QStringLiteral("mp"), path->text().trimmed());
    put(p, acl, QStringLiteral("acl"));
    put(p, backup, QStringLiteral("backup"));
    put(p, readOnly, QStringLiteral("ro"));
    put(p, replicate, QStringLiteral("replicate"), QStringLiteral("0"), {});
    save({{r.key, proxmox::joinProps(p)}});
}

void ProxmoxConfigDialog::editUsb(const ConfigRow* row)
{
    const QString key = row ? row->key : proxmox::freeKey(all_, QStringLiteral("usb"), 15);
    if (key.isEmpty()) return warn(tr("It has all the USB devices it can have."));
    Props p = proxmox::splitProps(row ? row->shown() : QString());
    const QString mapping = proxmox::prop(p, QStringLiteral("mapping"));
    Items list = items({{"spice", QT_TR_NOOP("SPICE: a device of the computer showing its console")}});
    for (const proxmox::HostDevice& d : usb_) list.append({d.id, d.text});
    if (!mapping.isEmpty()) list.append({QStringLiteral("mapping=") + mapping, tr("Mapped device %1").arg(mapping)});
    const QString was = !mapping.isEmpty() ? QStringLiteral("mapping=") + mapping : row ? head(p, QStringLiteral("host")) : QStringLiteral("spice");
    Form f(this, tr("USB Device (%1)").arg(key));
    auto* device = choice(list, was, true);
    look::hintedRow(f.rows, tr("&Device:"), device, tr("One of the host's, or its vendor:product as 046d:c52b, or a host's port as 1-2.3"));
    auto* usb3 = check(tr("USB &3"), proxmox::prop(p, QStringLiteral("usb3")) == QLatin1String("1"));
    f.rows->addRow(QString(), usb3);
    if (!f.run()) return;
    const QString now = picked(device);
    if (now.isEmpty()) return;
    if (now.startsWith(QLatin1String("mapping="))) {
        setHead(p, QStringLiteral("host"), {});
        proxmox::setProp(p, QStringLiteral("mapping"), now.mid(8));
    } else {
        proxmox::setProp(p, QStringLiteral("mapping"), {});
        setHead(p, QStringLiteral("host"), now);
    }
    put(p, usb3, QStringLiteral("usb3"));
    save({{key, proxmox::joinProps(p)}});
}

void ProxmoxConfigDialog::editPci(const ConfigRow* row)
{
    const QString key = row ? row->key : proxmox::freeKey(all_, QStringLiteral("hostpci"), 16);
    if (key.isEmpty()) return warn(tr("It has all the PCI devices it can have."));
    Props p = proxmox::splitProps(row ? row->shown() : QString());
    const QString mapping = proxmox::prop(p, QStringLiteral("mapping")), host = head(p, QStringLiteral("host"));
    const bool all = mapping.isEmpty() && !host.isEmpty() && !host.contains(QLatin1Char('.')) && !host.contains(QLatin1Char(';'));
    Items list;
    for (const proxmox::HostDevice& d : pci_) list.append({d.id, d.text});
    if (!mapping.isEmpty()) list.append({QStringLiteral("mapping=") + mapping, tr("Mapped device %1").arg(mapping)});
    Form f(this, tr("PCI Device (%1)").arg(key));
    const QString was = !mapping.isEmpty() ? QStringLiteral("mapping=") + mapping : all ? host + QStringLiteral(".0") : host;
    auto* device = choice(list, row || list.isEmpty() ? was : list.first().first, true);
    device->setMinimumContentsLength(40);
    look::hintedRow(f.rows, tr("&Device:"), device, tr("One of the host's, as 0000:01:00.0"));
    auto* functions = check(tr("&All functions"), all);
    auto* rombar = check(tr("&ROM-Bar"), proxmox::prop(p, QStringLiteral("rombar")) != QLatin1String("0"));
    auto* gpu = check(tr("Primary &GPU"), proxmox::prop(p, QStringLiteral("x-vga")) == QLatin1String("1"));
    auto* pcie = check(tr("PCI-&Express: needs the q35 machine"), proxmox::prop(p, QStringLiteral("pcie")) == QLatin1String("1"));
    for (QCheckBox* box : {functions, rombar, gpu, pcie}) f.rows->addRow(QString(), box);
    if (!f.run()) return;
    QString now = picked(device);
    if (now.isEmpty()) return;
    if (now.startsWith(QLatin1String("mapping="))) {
        setHead(p, QStringLiteral("host"), {});
        proxmox::setProp(p, QStringLiteral("mapping"), now.mid(8));
    } else {
        if (!now.contains(QLatin1Char(';'))) {
            now.remove(QRegularExpression(QStringLiteral("\\.\\d$")));
            if (!functions->isChecked()) now += QStringLiteral(".0");
        }
        proxmox::setProp(p, QStringLiteral("mapping"), {});
        setHead(p, QStringLiteral("host"), now);
    }
    put(p, rombar, QStringLiteral("rombar"), {}, QStringLiteral("0"));
    put(p, gpu, QStringLiteral("x-vga"));
    put(p, pcie, QStringLiteral("pcie"));
    save({{key, proxmox::joinProps(p)}});
}

void ProxmoxConfigDialog::editSerial(const ConfigRow* row)
{
    const QString key = row ? row->key : proxmox::freeKey(all_, QStringLiteral("serial"), 4);
    if (key.isEmpty()) return warn(tr("It has all the serial ports it can have."));
    Form f(this, tr("Serial Port (%1)").arg(key));
    auto* port = choice(items({{"socket", QT_TR_NOOP("Socket: for a serial console")}, {"/dev/ttyS0", "/dev/ttyS0"}, {"/dev/ttyS1", "/dev/ttyS1"},
                               {"/dev/ttyUSB0", "/dev/ttyUSB0"}}),
                        row ? row->shown() : QStringLiteral("socket"), true);
    look::hintedRow(f.rows, tr("&Port:"), port, tr("A socket, or one of the host's serial devices"));
    if (!f.run()) return;
    const QString now = picked(port);
    if (now != QLatin1String("socket") && !now.startsWith(QLatin1String("/dev/"))) return warn(tr("A host's device starts with /dev/."));
    save({{key, now}});
}

void ProxmoxConfigDialog::editAudio()
{
    Props p = proxmox::splitProps(valueOf(QStringLiteral("audio0")));
    const QString device = proxmox::prop(p, QStringLiteral("device")), driver = proxmox::prop(p, QStringLiteral("driver"));
    Form f(this, tr("Audio Device"));
    auto* model = choice(items({{"ich9-intel-hda", "Intel HD Audio (ICH9)"}, {"intel-hda", "Intel HD Audio"}, {"AC97", "AC97"}}),
                         device.isEmpty() ? QStringLiteral("ich9-intel-hda") : device);
    f.rows->addRow(tr("&Device:"), model);
    auto* backend = choice(items({{"spice", QT_TR_NOOP("SPICE: plays on the computer showing its console")}, {"none", QT_TR_NOOP("None")}}),
                           driver.isEmpty() ? QStringLiteral("spice") : driver);
    f.rows->addRow(tr("D&river:"), backend);
    if (!f.run()) return;
    proxmox::setProp(p, QStringLiteral("device"), picked(model));
    put(p, backend, QStringLiteral("driver"));
    save({{QStringLiteral("audio0"), proxmox::joinProps(p)}});
}

void ProxmoxConfigDialog::editRng()
{
    const QString was = valueOf(QStringLiteral("rng0"));
    Props p = proxmox::splitProps(was);
    const QString bytes = proxmox::prop(p, QStringLiteral("max_bytes")), period = proxmox::prop(p, QStringLiteral("period"));
    Form f(this, tr("VirtIO RNG"));
    auto* source = choice(items({{"/dev/urandom", "/dev/urandom"}, {"/dev/random", "/dev/random"}, {"/dev/hwrng", QT_TR_NOOP("/dev/hwrng: the host's hardware")}}),
                          was.isEmpty() ? QStringLiteral("/dev/urandom") : head(p, QStringLiteral("source")));
    f.rows->addRow(tr("&Source:"), source);
    auto* limit = number(0, 1 << 30, bytes.isEmpty() ? 1024 : bytes.toInt(), tr(" bytes"), tr("No limit"));
    f.rows->addRow(tr("&Limit:"), limit);
    auto* every = number(1, 3600000, period.isEmpty() ? 1000 : period.toInt(), tr(" ms"));
    look::hintedRow(f.rows, tr("&Period:"), every, tr("The limit is for this long"));
    if (!f.run()) return;
    setHead(p, QStringLiteral("source"), picked(source));
    put(p, limit, QStringLiteral("max_bytes"), 1024);
    put(p, every, QStringLiteral("period"), 1000);
    save({{QStringLiteral("rng0"), proxmox::joinProps(p)}});
}

void ProxmoxConfigDialog::editDisplay()
{
    Props p = proxmox::splitProps(valueOf(QStringLiteral("vga")));
    Form f(this, tr("Display"));
    auto* type = choice(items({{"", QT_TR_NOOP("Default")}, {"std", QT_TR_NOOP("Standard VGA")}, {"vmware", QT_TR_NOOP("VMware compatible")},
                               {"qxl", "SPICE"}, {"qxl2", QT_TR_NOOP("SPICE, 2 monitors")}, {"qxl3", QT_TR_NOOP("SPICE, 3 monitors")},
                               {"qxl4", QT_TR_NOOP("SPICE, 4 monitors")}, {"virtio", "VirtIO-GPU"}, {"virtio-gl", "VirGL GPU"}, {"cirrus", "Cirrus Logic"},
                               {"serial0", QT_TR_NOOP("Serial terminal 0")}, {"serial1", QT_TR_NOOP("Serial terminal 1")},
                               {"serial2", QT_TR_NOOP("Serial terminal 2")}, {"serial3", QT_TR_NOOP("Serial terminal 3")}, {"none", QT_TR_NOOP("None")}}),
                        head(p, QStringLiteral("type")));
    f.rows->addRow(tr("&Graphic card:"), type);
    auto* memory = number(0, 512, proxmox::prop(p, QStringLiteral("memory")).toInt(), tr(" MiB"), tr("Default"));
    f.rows->addRow(tr("&Memory:"), memory);
    auto* clipboard = check(tr("&VNC clipboard"), proxmox::prop(p, QStringLiteral("clipboard")) == QLatin1String("vnc"));
    f.rows->addRow(QString(), clipboard);
    if (!f.run()) return;
    putHead(p, type, QStringLiteral("type"));
    put(p, memory, QStringLiteral("memory"), 0);
    put(p, clipboard, QStringLiteral("clipboard"), QStringLiteral("vnc"));
    save({{QStringLiteral("vga"), proxmox::joinProps(p)}});
}

void ProxmoxConfigDialog::editMachine()
{
    Props p = proxmox::splitProps(valueOf(QStringLiteral("machine")));
    Form f(this, tr("Machine"));
    auto* type = choice(items({{"", QT_TR_NOOP("Default (i440fx)")}, {"q35", "q35"}}), head(p, QStringLiteral("type")), true);
    look::hintedRow(f.rows, tr("&Type:"), type, tr("Or a version to keep, as pc-q35-9.2"));
    auto* viommu = choice(items({{"", QT_TR_NOOP("None")}, {"intel", QT_TR_NOOP("Intel (AMD compatible)")}, {"virtio", "VirtIO"}}),
                          proxmox::prop(p, QStringLiteral("viommu")));
    look::hintedRow(f.rows, tr("v&IOMMU:"), viommu, tr("Needs q35"));
    if (!f.run()) return;
    putHead(p, type, QStringLiteral("type"));
    put(p, viommu, QStringLiteral("viommu"));
    save({{QStringLiteral("machine"), proxmox::joinProps(p)}});
}

void ProxmoxConfigDialog::editStartup()
{
    const Props p = proxmox::splitProps(valueOf(QStringLiteral("startup")));
    auto spin = [](const QString& value, const QString& special, const QString& suffix) { return number(-1, 1000000, value.isEmpty() ? -1 : value.toInt(), suffix, special); };
    Form f(this, title(named(QStringLiteral("startup"))));
    auto* order = spin(head(p, QStringLiteral("order")), tr("Any"), {});
    look::hintedRow(f.rows, tr("&Order:"), order, tr("Lower starts first at the host's start, and stops last"));
    auto* up = spin(proxmox::prop(p, QStringLiteral("up")), tr("Default"), tr(" s"));
    look::hintedRow(f.rows, tr("Startup &delay:"), up, tr("How long to wait after its start before starting the next one"));
    auto* down = spin(proxmox::prop(p, QStringLiteral("down")), tr("Default"), tr(" s"));
    look::hintedRow(f.rows, tr("Shutdown &timeout:"), down, tr("How long to wait for it to shut down"));
    if (!f.run()) return;
    const std::pair<const char*, QSpinBox*> fields[] = {{"order", order}, {"up", up}, {"down", down}};
    if (std::all_of(std::begin(fields), std::end(fields), [](const auto& field) { return field.second->value() == field.second->property("was").toInt(); }))
        return;
    Props now;
    for (const auto& [name, box] : fields)
        if (box->value() >= 0) now.append({QLatin1String(name), QString::number(box->value())});
    save({{QStringLiteral("startup"), proxmox::joinProps(now)}});
}

void ProxmoxConfigDialog::editBoot()
{
    const Props p = proxmox::splitProps(valueOf(QStringLiteral("boot")));
    const QString order = proxmox::prop(p, QStringLiteral("order"));
    static const QRegularExpression bootable(QStringLiteral("^(ide|sata|scsi|virtio|net|hostpci|usb)\\d+$"));
    std::vector<const ConfigRow*> devices;
    for (const ConfigRow& r : all_)
        if (!r.deleting && bootable.match(r.key).hasMatch()) devices.push_back(&r);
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
    auto add = [list, this](const ConfigRow& r, bool on) {
        auto* item = new QListWidgetItem(tr("%1: %2").arg(r.key, r.shown().section(QLatin1Char(','), 0, 0)), list);
        item->setData(Qt::UserRole, r.key);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(on ? Qt::Checked : Qt::Unchecked);
    };
    for (const QString& key : first)
        for (const ConfigRow* r : devices)
            if (r->key == key) add(*r, true);
    for (const ConfigRow* r : devices)
        if (!first.contains(r->key)) add(*r, false);
    QStringList was;
    for (int i = 0; i < list->count(); ++i)
        if (list->item(i)->checkState() == Qt::Checked) was << list->item(i)->data(Qt::UserRole).toString();

    Form f(this, title(named(QStringLiteral("boot"))));
    auto* up = new QPushButton(tr("&Up"));
    auto* down = new QPushButton(tr("&Down"));
    auto move = [list](int by) {
        const int row = list->currentRow();
        if (row < 0 || row + by < 0 || row + by >= list->count()) return;
        list->insertItem(row + by, list->takeItem(row));
        list->setCurrentRow(row + by);
    };
    connect(up, &QPushButton::clicked, &f.dialog, [move] { move(-1); });
    connect(down, &QPushButton::clicked, &f.dialog, [move] { move(1); });
    auto* side = new QVBoxLayout;
    side->addWidget(up);
    side->addWidget(down);
    side->addStretch();
    auto* row = new QHBoxLayout;
    row->addWidget(list, 1);
    row->addLayout(side);
    f.rows->addRow(new QLabel(tr("It starts from the first checked device that boots:")));
    f.rows->addRow(row);
    if (!f.run()) return;
    QStringList now;
    for (int i = 0; i < list->count(); ++i)
        if (list->item(i)->checkState() == Qt::Checked) now << list->item(i)->data(Qt::UserRole).toString();
    if (now == was) return;
    save({{QStringLiteral("boot"), QStringLiteral("order=") + now.join(QLatin1Char(';'))}});
}

void ProxmoxConfigDialog::editHotplug()
{
    const QString value = valueOf(QStringLiteral("hotplug"));
    const QStringList fallback = {"network", "disk", "usb"};
    const QStringList was = value.isEmpty() || value == QLatin1String("1") ? fallback
                            : value == QLatin1String("0")                ? QStringList()
                                                                          : value.split(QLatin1Char(','), Qt::SkipEmptyParts);
    static const std::pair<const char*, const char*> kinds[] = {{"disk", QT_TR_NOOP("&Disk")},       {"network", QT_TR_NOOP("&Network")},
                                                                {"usb", QT_TR_NOOP("&USB")},         {"memory", QT_TR_NOOP("&Memory")},
                                                                {"cpu", QT_TR_NOOP("&CPU")},         {"cloudinit", QT_TR_NOOP("C&loud-init")}};
    Form f(this, title(named(QStringLiteral("hotplug"))));
    f.rows->addRow(new QLabel(tr("What can be added or changed while it runs:")));
    QList<std::pair<QString, QCheckBox*>> boxes;
    for (const auto& [kind, text] : kinds) {
        boxes.append({QLatin1String(kind), check(tr(text), was.contains(QLatin1String(kind)))});
        f.rows->addRow(QString(), boxes.last().second);
    }
    if (!f.run()) return;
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

void ProxmoxConfigDialog::editAgent()
{
    Props p = proxmox::splitProps(valueOf(QStringLiteral("agent")));
    const QString type = proxmox::prop(p, QStringLiteral("type"));
    Form f(this, title(named(QStringLiteral("agent"))));
    auto* on = check(tr("&Use the QEMU guest agent"), head(p, QStringLiteral("enabled")) == QLatin1String("1"));
    auto* freeze = check(tr("&Freeze its file systems for backups"), proxmox::prop(p, QStringLiteral("freeze-fs")) != QLatin1String("0"));
    auto* trim = check(tr("&Trim its disks after they are moved or cloned"), proxmox::prop(p, QStringLiteral("fstrim_cloned_disks")) == QLatin1String("1"));
    auto* bus = choice(items({{"virtio", "VirtIO"}, {"isa", "ISA"}}), type.isEmpty() ? QStringLiteral("virtio") : type);
    f.rows->addRow(QString(), on);
    f.rows->addRow(QString(), freeze);
    f.rows->addRow(QString(), trim);
    f.rows->addRow(tr("T&ype:"), bus);
    if (!f.run()) return;
    if (on->isChecked() != on->property("was").toBool()) setHead(p, QStringLiteral("enabled"), on->isChecked() ? QStringLiteral("1") : QStringLiteral("0"));
    put(p, freeze, QStringLiteral("freeze-fs"), {}, QStringLiteral("0"));
    put(p, trim, QStringLiteral("fstrim_cloned_disks"));
    put(p, bus, QStringLiteral("type"));
    const QString value = proxmox::joinProps(p);
    save({{QStringLiteral("agent"), value == QLatin1String("0") ? QString() : value}});
}

void ProxmoxConfigDialog::editSpice()
{
    Props p = proxmox::splitProps(valueOf(QStringLiteral("spice_enhancements")));
    const QString streaming = proxmox::prop(p, QStringLiteral("videostreaming"));
    Form f(this, title(named(QStringLiteral("spice_enhancements"))));
    auto* folders = check(tr("&Folder sharing"), proxmox::prop(p, QStringLiteral("foldersharing")) == QLatin1String("1"));
    f.rows->addRow(QString(), folders);
    auto* video = choice(items({{"off", QT_TR_NOOP("Off")}, {"all", QT_TR_NOOP("All")}, {"filter", QT_TR_NOOP("Filter")}}),
                         streaming.isEmpty() ? QStringLiteral("off") : streaming);
    look::hintedRow(f.rows, tr("&Video streaming:"), video, tr("Sends a region that changes fast as a video"));
    if (!f.run()) return;
    put(p, folders, QStringLiteral("foldersharing"));
    put(p, video, QStringLiteral("videostreaming"));
    save({{QStringLiteral("spice_enhancements"), proxmox::joinProps(p)}});
}

void ProxmoxConfigDialog::editFeatures()
{
    Props p = proxmox::splitProps(valueOf(QStringLiteral("features")));
    Form f(this, title(named(QStringLiteral("features"))));
    static const std::pair<const char*, const char*> kinds[] = {{"nesting", QT_TR_NOOP("&Nesting: containers or Docker inside")},
                                                                {"keyctl", QT_TR_NOOP("&keyctl: for Docker in an unprivileged one")},
                                                                {"fuse", QT_TR_NOOP("&FUSE")},
                                                                {"mknod", QT_TR_NOOP("&Create device nodes")}};
    QList<std::pair<QString, QCheckBox*>> boxes;
    for (const auto& [kind, text] : kinds) {
        boxes.append({QLatin1String(kind), check(tr(text), proxmox::prop(p, QLatin1String(kind)) == QLatin1String("1"))});
        f.rows->addRow(QString(), boxes.last().second);
    }
    auto* mount = new QLineEdit(proxmox::prop(p, QStringLiteral("mount")));
    look::hintedRow(f.rows, tr("&Mount:"), mount, tr("File systems it may mount, as nfs;cifs"));
    if (!f.run()) return;
    for (const auto& [kind, box] : boxes) put(p, box, kind);
    proxmox::setProp(p, QStringLiteral("mount"), mount->text().trimmed());
    save({{QStringLiteral("features"), proxmox::joinProps(p)}});
}

void ProxmoxConfigDialog::editNumber(const ConfigRow& r, int min, int max, int fallback)
{
    const QString was = valueOf(r.key);
    Form f(this, title(r));
    auto* box = number(min, max, was.isEmpty() ? fallback : was.toInt());
    f.rows->addRow(tr("%1:").arg(title(r)), box);
    if (f.run()) save({{r.key, keep(box, was)}});
}

void ProxmoxConfigDialog::editChoice(const ConfigRow& r, const Items& list)
{
    const QString was = valueOf(r.key);
    Form f(this, title(r));
    auto* box = choice(list, was.isEmpty() ? list.first().first : was);
    f.rows->addRow(tr("%1:").arg(title(r)), box);
    if (f.run()) save({{r.key, keep(box, was)}});
}

Items ProxmoxConfigDialog::choices(const QString& key) const
{
    if (key == QLatin1String("bios")) return items({{"seabios", "SeaBIOS"}, {"ovmf", QT_TR_NOOP("OVMF (UEFI)")}});
    if (key == QLatin1String("scsihw"))
        return items({{"lsi", "LSI 53C895A"}, {"lsi53c810", "LSI 53C810"}, {"virtio-scsi-pci", "VirtIO SCSI"}, {"virtio-scsi-single", "VirtIO SCSI single"},
                      {"megasas", "MegaRAID SAS 8708EM2"}, {"pvscsi", "VMware PVSCSI"}});
    if (key == QLatin1String("ostype") && container_)
        return items({{"debian", "Debian"}, {"ubuntu", "Ubuntu"}, {"devuan", "Devuan"}, {"alpine", "Alpine"}, {"archlinux", "Arch Linux"},
                      {"centos", "CentOS, Rocky, AlmaLinux"}, {"fedora", "Fedora"}, {"opensuse", "openSUSE"}, {"gentoo", "Gentoo"}, {"nixos", "NixOS"},
                      {"unmanaged", QT_TR_NOOP("Unmanaged")}});
    if (key == QLatin1String("ostype"))
        return items({{"other", QT_TR_NOOP("Other")}, {"win11", "Windows 11/2022/2025"}, {"win10", "Windows 10/2016/2019"}, {"win8", "Windows 8/2012/2012r2"},
                      {"win7", "Windows 7"}, {"wvista", "Windows Vista"}, {"w2k8", "Windows 2008"}, {"w2k3", "Windows 2003"}, {"w2k", "Windows 2000"},
                      {"wxp", "Windows XP"}, {"l26", QT_TR_NOOP("Linux 2.6 to 6.x")}, {"l24", QT_TR_NOOP("Linux 2.4")}, {"solaris", "Solaris"}});
    if (key == QLatin1String("arch"))
        return items({{"amd64", "amd64"}, {"i386", "i386"}, {"arm64", "arm64"}, {"armhf", "armhf"}, {"riscv64", "riscv64"}, {"riscv32", "riscv32"}});
    if (key == QLatin1String("cmode"))
        return items({{"tty", QT_TR_NOOP("tty: a login")}, {"console", QT_TR_NOOP("console: /dev/console")}, {"shell", QT_TR_NOOP("shell: no login")}});
    if (key == QLatin1String("vmstatestorage")) {
        Items list = items({{"", QT_TR_NOOP("Automatic")}});
        for (const proxmox::Storage& s : storages_) list.append({s.name, s.name});
        return list;
    }
    return {};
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

QComboBox* ProxmoxConfigDialog::storageBox() const
{
    auto* box = new QComboBox;
    for (const proxmox::Storage& s : storages_) box->addItem(s.avail > 0 ? tr("%1 (%2 GiB free)").arg(s.name).arg(s.avail >> 30) : s.name);
    return box;
}

void ProxmoxConfigDialog::addDisk()
{
    if (storages_.empty())
        return warn(tr("No storage of %1 takes %2 that this login may use.")
                        .arg(QString::fromStdString(guest_.node), container_ ? tr("containers' disks") : tr("disk images")));
    Form f(this, container_ ? tr("Add Mount Point") : tr("Add Hard Disk"));
    QComboBox* bus = nullptr;
    auto* path = new QLineEdit;
    if (container_) {
        look::hintedRow(f.rows, tr("&Path:"), path, tr("Where it shows in the container, as /mnt/data"));
    } else {
        f.hide(path);
        const auto disk = std::find_if(rows_.begin(), rows_.end(), [](const ConfigRow& r) { return proxmox::isDisk(r); });
        bus = choice(items({{"scsi", "SCSI"}, {"virtio", "VirtIO Block"}, {"sata", "SATA"}, {"ide", "IDE"}}),
                     disk != rows_.end() ? busOf(disk->key) : QStringLiteral("scsi"));
        f.rows->addRow(tr("&Bus:"), bus);
    }
    auto* storage = storageBox();
    f.rows->addRow(tr("&Storage:"), storage);
    auto* size = number(1, 65536, container_ ? 8 : 32, tr(" GiB"));
    f.rows->addRow(tr("Si&ze:"), size);
    if (!f.run()) return;

    const QString mount = path->text().trimmed();
    if (container_ && !mount.startsWith(QLatin1Char('/'))) return warn(tr("The path must start with /."));
    const QString prefix = container_ ? QStringLiteral("mp") : picked(bus);
    const QString key = proxmox::freeKey(all_, prefix, container_ ? 256 : busSlots(prefix));
    if (key.isEmpty()) return warn(tr("Its %1 bus has no free place.").arg(prefix.toUpper()));
    QUrlQuery q;
    q.addQueryItem(key, proxmox::newDisk(storages_[size_t(storage->currentIndex())], size->value(), mount));
    change(q);
}

void ProxmoxConfigDialog::addStateDisk(bool tpm)
{
    if (storages_.empty()) return warn(tr("No storage of %1 takes disk images that this login may use.").arg(QString::fromStdString(guest_.node)));
    Form f(this, tpm ? tr("Add TPM State") : tr("Add EFI Disk"));
    auto* storage = storageBox();
    f.rows->addRow(tr("&Storage:"), storage);
    auto* version = choice(items({{"v2.0", "2.0"}, {"v1.2", "1.2"}}), QStringLiteral("v2.0"));
    auto* keys = check(tr("&Pre-enroll keys: Secure Boot with Microsoft's and the distributions' keys"), true);
    if (tpm) {
        f.rows->addRow(tr("&Version:"), version);
        f.hide(keys);
    } else {
        f.hide(version);
        f.rows->addRow(QString(), keys);
        if (valueOf(QStringLiteral("bios")) != QLatin1String("ovmf")) f.rows->addRow(new QLabel(tr("It's used only with the OVMF (UEFI) BIOS.")));
    }
    if (!f.run()) return;
    const QString name = storages_[size_t(storage->currentIndex())].name;
    const QString value = tpm ? QStringLiteral("%1:1,version=%2").arg(name, picked(version))
                              : QStringLiteral("%1:1,efitype=4m,pre-enrolled-keys=%2").arg(name, keys->isChecked() ? QStringLiteral("1") : QStringLiteral("0"));
    save({{tpm ? QStringLiteral("tpmstate0") : QStringLiteral("efidisk0"), value}});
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

QString ProxmoxConfigDialog::valueOf(const QString& key) const
{
    const auto r = std::find_if(all_.begin(), all_.end(), [&](const ConfigRow& r) { return r.key == key; });
    return r == all_.end() || r->deleting ? QString() : r->shown();
}

void ProxmoxConfigDialog::save(const QList<std::pair<QString, QString>>& keys)
{
    QUrlQuery q;
    QStringList gone;
    for (const auto& [key, value] : keys) {
        if (value == valueOf(key)) continue;
        if (value.isEmpty()) gone << key;
        else q.addQueryItem(key, value);
    }
    if (!gone.isEmpty()) q.addQueryItem(QStringLiteral("delete"), gone.join(QLatin1Char(',')));
    if (!q.isEmpty()) change(q);
}

proxmox::Node ProxmoxConfigDialog::host() const
{
    if (client_)
        for (const proxmox::Node& n : client_->resources().nodes)
            if (n.name == guest_.node) return n;
    return {};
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
    for (const auto& [value, text] : choices(r.key))
        if (value == v) return text;
    bool number = false;
    v.toLongLong(&number);
    if (number && (r.key == QLatin1String("memory") || r.key == QLatin1String("balloon") || r.key == QLatin1String("swap"))) return tr("%1 MiB").arg(v);
    if (r.key == QLatin1String("description")) return v.contains(QLatin1Char('\n')) ? v.section(QLatin1Char('\n'), 0, 0) + QStringLiteral("…") : v;
    return v;
}
