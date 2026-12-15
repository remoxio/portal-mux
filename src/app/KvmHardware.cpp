// A libvirt VM's Hardware page: virt-manager's device editors as Proxmox-like edit windows
#include "app/KvmGuest.h"
#include "app/ProxmoxForm.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QLabel>
#include <QLineEdit>
#include <QSpinBox>

using namespace proxmox::form;
using domxml::Row;
using Qt::StringLiterals::operator""_s;

namespace {

QDomElement fresh(const QString& tag)
{
    static QDomDocument scratch; // keeps new elements' document alive
    return scratch.createElement(tag);
}

// the element to edit: a copy of the one there, or a new one
QDomElement copyOf(const QDomElement& was, const QString& tag)
{
    return was.isNull() ? fresh(tag) : was.cloneNode(true).toElement();
}

QDomElement replaced(QDomElement parent, const QString& name) // empty, in place of what was there
{
    QDomElement old = parent.firstChildElement(name);
    QDomElement e = parent.ownerDocument().createElement(name);
    if (old.isNull()) parent.appendChild(e);
    else parent.replaceChild(e, old);
    return e;
}

void setAttr(QDomElement e, const QString& name, const QString& value)
{
    if (value.isEmpty()) e.removeAttribute(name);
    else e.setAttribute(name, value);
}

QString attrOf(const QDomElement& e, const QString& child, const QString& name) { return e.firstChildElement(child).attribute(name); }

QString tr(const char* text) { return QCoreApplication::translate("KvmGuest", text); }

Items defaulted(Items list) // "": libvirt's default first
{
    list.prepend({QString(), tr("Hypervisor default")});
    return list;
}

} // namespace

std::vector<proxmox::GridRow> KvmGuest::volumes(bool isos) const
{
    std::vector<proxmox::GridRow> rows;
    if (!host_) return rows;
    for (const LibvirtVms::Pool& p : host_->pools())
        for (const LibvirtVms::Volume& v : p.volumes) {
            const bool iso = v.path.endsWith(u".iso"_s, Qt::CaseInsensitive);
            if (iso == isos && !v.path.isEmpty()) rows.push_back({v.path, {v.name, p.name, proxmox::humanSize(v.capacity), v.format}});
        }
    return rows;
}

void KvmGuest::editProcessors()
{
    const QDomElement vcpu = root().firstChildElement(u"vcpu"_s), cpu = root().firstChildElement(u"cpu"_s);
    const QDomElement topology = cpu.firstChildElement(u"topology"_s);
    const int max = vcpu.text().toInt(), current = vcpu.attribute(u"current"_s, vcpu.text()).toInt();
    const int hostCpus = std::max(1, host_->host().cpus);
    const QDomElement type = root().firstChildElement(u"os"_s).firstChildElement(u"type"_s);
    QDomDocument caps;
    caps.setContent(host_->domainCapabilities(root().firstChildElement(u"devices"_s).firstChildElement(u"emulator"_s).text(), type.attribute(u"arch"_s),
                                              type.attribute(u"machine"_s), root().attribute(u"type"_s)));
    std::vector<proxmox::GridRow> models = {{u"host-passthrough"_s, {u"host-passthrough"_s, tr("This host's CPU, all of it: fastest, not migratable")}},
                                            {u"host-model"_s, {u"host-model"_s, tr("The named model nearest this host's CPU")}},
                                            {QString(), {tr("Hypervisor default"), tr("A plain CPU every host has")}}};
    for (QDomElement mode = caps.documentElement().firstChildElement(u"cpu"_s).firstChildElement(u"mode"_s); !mode.isNull(); mode = mode.nextSiblingElement(u"mode"_s))
        if (mode.attribute(u"name"_s) == u"custom")
            for (QDomElement m = mode.firstChildElement(u"model"_s); !m.isNull(); m = m.nextSiblingElement(u"model"_s))
                if (m.attribute(u"usable"_s) != u"no") models.push_back({m.text(), {m.text(), m.attribute(u"vendor"_s)}});
    const QString mode = cpu.attribute(u"mode"_s);
    const QString model = mode == u"host-passthrough" || mode == u"host-model" ? mode : cpu.firstChildElement(u"model"_s).text();

    Window w(this, tr("Edit: Processors"));
    QSpinBox* now = number(1, 4096, current);
    QSpinBox* most = number(1, 4096, max);
    QComboBox* models_ = grid({tr("Model"), tr("Vendor")}, models, model);
    QCheckBox* manual = check(tr("Manually set the CPU topology"), !topology.isNull());
    QSpinBox* sockets = number(1, 256, topology.attribute(u"sockets"_s, u"1"_s).toInt());
    QSpinBox* cores = number(1, 1024, topology.attribute(u"cores"_s, QString::number(max)).toInt());
    QSpinBox* threads = number(1, 16, topology.attribute(u"threads"_s, u"1"_s).toInt());
    w.add(Window::Left, tr("vCPU allocation:"), now, tr("The host has %1").arg(hostCpus));
    w.add(Window::Left, tr("Maximum allocation:"), most, tr("Up to this many can be added while it runs"));
    w.add(Window::Right, tr("CPU model:"), models_);
    w.add(Window::Wide, QString(), manual, {}, true);
    w.add(Window::Left, tr("Sockets:"), sockets, {}, true);
    w.add(Window::Left, tr("Cores:"), cores, {}, true);
    w.add(Window::Right, tr("Threads:"), threads, {}, true);
    auto follow = [=] {
        for (QSpinBox* s : {sockets, cores, threads}) s->setEnabled(manual->isChecked());
        if (manual->isChecked()) most->setValue(sockets->value() * cores->value() * threads->value());
        most->setEnabled(!manual->isChecked());
        now->setMaximum(most->value());
    };
    for (QSpinBox* s : {sockets, cores, threads, most}) connect(s, &QSpinBox::valueChanged, &w, follow);
    connect(manual, &QCheckBox::toggled, &w, follow);
    follow();
    if (!w.run()) return;
    const QList<QWidget*> fields = {now, most, models_, manual, sockets, cores, threads};
    if (std::none_of(fields.begin(), fields.end(), [](QWidget* f) { return changed(f); })) return;
    const int alloc = std::min(now->value(), most->value());
    save(
        [=](QDomElement domain) {
            QDomElement v = domxml::child(domain, u"vcpu"_s);
            domxml::setText(v, QString::number(most->value()));
            setAttr(v, u"current"_s, alloc < most->value() ? QString::number(alloc) : QString());
            QDomElement c = domxml::child(domain, u"cpu"_s);
            if (changed(models_)) {
                const QString to = picked(models_);
                for (const QString& name : {u"model"_s, u"vendor"_s, u"feature"_s}) domxml::removeAll(c, name);
                c.removeAttribute(u"match"_s);
                c.removeAttribute(u"migratable"_s);
                if (to == u"host-passthrough" || to == u"host-model") {
                    c.setAttribute(u"mode"_s, to);
                } else if (to.isEmpty()) {
                    c.removeAttribute(u"mode"_s);
                } else {
                    c.setAttribute(u"mode"_s, u"custom"_s);
                    c.setAttribute(u"match"_s, u"exact"_s);
                    QDomElement m = c.insertBefore(domain.ownerDocument().createElement(u"model"_s), c.firstChild()).toElement();
                    m.setAttribute(u"fallback"_s, u"allow"_s);
                    domxml::setText(m, to);
                }
            }
            domxml::removeAll(c, u"topology"_s);
            if (manual->isChecked()) {
                QDomElement t = c.appendChild(domain.ownerDocument().createElement(u"topology"_s)).toElement();
                t.setAttribute(u"sockets"_s, sockets->value());
                t.setAttribute(u"dies"_s, 1);
                t.setAttribute(u"cores"_s, cores->value());
                t.setAttribute(u"threads"_s, threads->value());
            }
            if (!c.hasAttributes() && !c.hasChildNodes()) domain.removeChild(c);
        },
        changed(now) ? std::function<QString()>([this, alloc] { return host_->setLiveCpus(uuid_, alloc); }) : std::function<QString()>());
}

void KvmGuest::editMemory()
{
    auto mib = [this](const char* name) {
        const QDomElement e = root().firstChildElement(QLatin1String(name));
        const QString unit = e.attribute(u"unit"_s, u"KiB"_s).toLower();
        const double v = e.text().toDouble();
        return int(unit == u"gib" || unit == u"g" ? v * 1024 : unit == u"mib" || unit == u"m" ? v : unit == u"b" || unit == u"bytes" ? v / 1048576 : v / 1024);
    };
    const int max = mib("memory"), current = root().firstChildElement(u"currentMemory"_s).isNull() ? max : mib("currentMemory");
    const QDomElement backing = root().firstChildElement(u"memoryBacking"_s);
    const long long hostMiB = host_->host().memoryKiB / 1024;
    Window w(this, tr("Edit: Memory"));
    QSpinBox* now = number(16, 16 << 20, current);
    QSpinBox* most = number(16, 16 << 20, max);
    for (QSpinBox* s : {now, most}) {
        s->setSuffix(u" MiB"_s);
        s->setSingleStep(256);
    }
    QCheckBox* shared = check(tr("Enable shared memory"), !backing.firstChildElement(u"source"_s).isNull() && backing.firstChildElement(u"access"_s).attribute(u"mode"_s) == u"shared");
    w.add(Window::Left, tr("Current allocation:"), now, tr("The host has %1 MiB").arg(hostMiB));
    w.add(Window::Left, tr("Maximum allocation:"), most, tr("A guest with the balloon driver can be given up to this much while it runs"));
    w.add(Window::Right, QString(), shared, tr("Needed by virtiofs filesystems"));
    connect(most, &QSpinBox::valueChanged, &w, [now](int v) { now->setMaximum(v); });
    now->setMaximum(most->value());
    if (!w.run() || (!changed(now) && !changed(most) && !changed(shared))) return;
    const long long currentKiB = (long long)std::min(now->value(), most->value()) * 1024;
    save(
        [=, maxKiB = (long long)most->value() * 1024](QDomElement domain) {
            for (const auto& [name, kib] : {std::pair{u"memory"_s, maxKiB}, {u"currentMemory"_s, currentKiB}}) {
                QDomElement m = domxml::child(domain, name);
                m.setAttribute(u"unit"_s, u"KiB"_s);
                domxml::setText(m, QString::number(kib));
            }
            if (changed(shared)) {
                QDomElement b = domxml::child(domain, u"memoryBacking"_s);
                domxml::removeAll(b, u"source"_s);
                domxml::removeAll(b, u"access"_s);
                if (shared->isChecked()) {
                    b.appendChild(domain.ownerDocument().createElement(u"source"_s)).toElement().setAttribute(u"type"_s, u"memfd"_s);
                    b.appendChild(domain.ownerDocument().createElement(u"access"_s)).toElement().setAttribute(u"mode"_s, u"shared"_s);
                }
                if (!b.hasChildNodes()) domain.removeChild(b);
            }
        },
        changed(now) ? std::function<QString()>([this, currentKiB] { return host_->setLiveMemory(uuid_, currentKiB); }) : std::function<QString()>());
}

void KvmGuest::editDisk(const QString& id)
{
    const QDomElement was = element(id);
    QDomElement d = copyOf(was, u"disk"_s);
    const bool adding = id.isEmpty();
    const QDomElement driver = d.firstChildElement(u"driver"_s), source = d.firstChildElement(u"source"_s);
    const QString path = source.attribute(u"file"_s, source.attribute(u"dev"_s));
    const QString kind = d.attribute(u"device"_s, u"disk"_s);
    const Items buses = {{u"virtio"_s, u"VirtIO"_s}, {u"sata"_s, u"SATA"_s}, {u"scsi"_s, u"SCSI"_s}, {u"usb"_s, u"USB"_s}, {u"ide"_s, u"IDE"_s}};

    Window w(this, adding ? tr("Add: Storage") : tr("Edit: %1").arg(selected(page()) ? selected(page())->title : id));
    QComboBox* device = choice({{u"disk"_s, tr("Disk device")}, {u"cdrom"_s, tr("CDROM device")}, {u"floppy"_s, tr("Floppy device")}}, kind);
    device->setEnabled(adding);
    QComboBox* bus = choice(buses, attrOf(d, u"target"_s, u"bus"_s).isEmpty() ? u"virtio"_s : attrOf(d, u"target"_s, u"bus"_s));
    QCheckBox* create = check(tr("Create a disk image"), adding);
    QComboBox* pool = nullptr;
    QSpinBox* size = number(1, 1 << 20, 20);
    size->setSuffix(u" GiB"_s);
    QComboBox* format = choice({{u"qcow2"_s, u"qcow2"_s}, {u"raw"_s, u"raw"_s}}, u"qcow2"_s);
    Items pools;
    for (const LibvirtVms::Pool& p : host_->pools())
        if (p.active && !p.path.isEmpty()) pools.append({p.name, u"%1 (%2 free)"_s.arg(p.name, proxmox::humanSize(p.available))});
    pool = choice(pools, pools.isEmpty() ? QString() : pools.front().first);
    const std::vector<proxmox::GridRow> isos = volumes(true), disks = volumes(false);
    QComboBox* file = grid({tr("Volume"), tr("Pool"), tr("Size"), tr("Format")}, kind == u"cdrom" ? isos : disks, path, true);
    file->setMinimumWidth(320);
    file->lineEdit()->setPlaceholderText(kind == u"cdrom" ? tr("Empty: no disc") : u"/var/lib/libvirt/images/disk.qcow2"_s);
    w.add(Window::Left, tr("Device type:"), device);
    w.add(Window::Left, tr("Bus type:"), bus, tr("VirtIO is fastest; Windows needs its drivers. SATA and IDE disks can't be added while it runs."));
    if (adding) {
        w.add(Window::Right, QString(), create);
        w.add(Window::Right, tr("Pool:"), pool);
        w.add(Window::Right, tr("Size:"), size);
        w.add(Window::Right, tr("Format:"), format);
    }
    w.add(Window::Wide, kind == u"cdrom" ? tr("Disc:") : tr("Source path:"), file, tr("A volume of the host's pools, or a path on the host"));
    QComboBox* cache = choice(defaulted({{u"none"_s, u"none"_s}, {u"writethrough"_s, u"writethrough"_s}, {u"writeback"_s, u"writeback"_s},
                                         {u"directsync"_s, u"directsync"_s}, {u"unsafe"_s, u"unsafe"_s}}), driver.attribute(u"cache"_s));
    QComboBox* discard = choice(defaulted({{u"ignore"_s, u"ignore"_s}, {u"unmap"_s, u"unmap"_s}}), driver.attribute(u"discard"_s));
    QComboBox* zeroes = choice(defaulted({{u"off"_s, u"off"_s}, {u"on"_s, u"on"_s}, {u"unmap"_s, u"unmap"_s}}), driver.attribute(u"detect_zeroes"_s));
    QComboBox* io = choice(defaulted({{u"native"_s, u"native"_s}, {u"threads"_s, u"threads"_s}, {u"io_uring"_s, u"io_uring"_s}}), driver.attribute(u"io"_s));
    QCheckBox* readonly = check(tr("Readonly"), !d.firstChildElement(u"readonly"_s).isNull() || (adding && kind == u"cdrom"));
    QCheckBox* shareable = check(tr("Shareable"), !d.firstChildElement(u"shareable"_s).isNull());
    QLineEdit* serial = line(d.firstChildElement(u"serial"_s).text());
    w.add(Window::Left, tr("Cache mode:"), cache, {}, true);
    w.add(Window::Left, tr("Discard mode:"), discard, tr("unmap: the guest's trim frees space in the image"), true);
    w.add(Window::Left, tr("Detect zeroes:"), zeroes, {}, true);
    w.add(Window::Right, tr("IO mode:"), io, {}, true);
    w.add(Window::Right, tr("Serial:"), serial, {}, true);
    w.add(Window::Right, QString(), readonly, {}, true);
    w.add(Window::Right, QString(), shareable, {}, true);
    auto follow = [=, &isos, &disks] {
        const bool disk = picked(device) == u"disk";
        create->setEnabled(disk);
        if (!disk) create->setChecked(false);
        for (QWidget* f : {static_cast<QWidget*>(pool), static_cast<QWidget*>(size), static_cast<QWidget*>(format)}) f->setEnabled(create->isChecked());
        file->setEnabled(!create->isChecked());
        if (adding) {
            setRows(file, picked(device) == u"cdrom" ? isos : disks, QString());
            file->setEditText(QString());
            readonly->setChecked(picked(device) == u"cdrom");
        }
    };
    if (adding) {
        connect(device, &QComboBox::currentIndexChanged, &w, follow);
        connect(create, &QCheckBox::toggled, &w, follow);
        follow();
    }
    if (!w.run()) return;
    const QList<QWidget*> fields = {device, bus, file, cache, discard, zeroes, io, readonly, shareable, serial};
    if (!adding && std::none_of(fields.begin(), fields.end(), [](QWidget* f) { return changed(f); })) return;

    QString chosen = picked(file);
    QString volumeFormat;
    for (const auto& r : isos.size() && picked(device) == u"cdrom" ? isos : disks)
        if (r.value == chosen) volumeFormat = r.columns.value(3);
    if (create->isChecked()) {
        if (pools.isEmpty()) return warn(tr("The host has no active storage pool with a directory for the image."));
        const QString name = u"%1-%2.%3"_s.arg(this->name(), domxml::nextTarget(root(), picked(bus)), picked(format));
        if (const QString error = host_->createVolume(picked(pool), name, (long long)size->value() << 30, picked(format), chosen); !error.isEmpty())
            return warn(error);
        volumeFormat = picked(format);
    }
    if (adding && picked(device) == u"disk" && chosen.isEmpty()) return warn(tr("Pick a volume or a path, or create a disk image."));
    d.setAttribute(u"device"_s, picked(device));
    const bool block = chosen.startsWith(u"/dev/"_s);
    if (volumeFormat.isEmpty() && chosen.endsWith(u".qcow2"_s)) volumeFormat = u"qcow2"_s; // not in a pool: as New VM, by its name
    QDomElement drv = domxml::child(d, u"driver"_s);
    drv.setAttribute(u"name"_s, u"qemu"_s);
    if (!volumeFormat.isEmpty() || adding) setAttr(drv, u"type"_s, volumeFormat == u"iso" || volumeFormat.isEmpty() ? u"raw"_s : volumeFormat);
    for (const auto& [box, name] : {std::pair{cache, u"cache"_s}, {discard, u"discard"_s}, {zeroes, u"detect_zeroes"_s}, {io, u"io"_s}})
        if (changed(box)) setAttr(drv, name, picked(box));
    if (changed(file) || create->isChecked() || adding) { // else an RBD, NBD or pool volume keeps its type
        d.setAttribute(u"type"_s, block ? u"block"_s : u"file"_s);
        domxml::removeAll(d, u"source"_s);
        if (!chosen.isEmpty()) {
            QDomElement s = d.ownerDocument().createElement(u"source"_s);
            s.setAttribute(block ? u"dev"_s : u"file"_s, chosen);
            d.insertAfter(s, drv);
        }
    }
    QDomElement target = domxml::child(d, u"target"_s);
    if (adding || changed(bus)) {
        target.setAttribute(u"bus"_s, picked(bus));
        target.setAttribute(u"dev"_s, domxml::nextTarget(root(), picked(bus)));
        domxml::removeAll(d, u"address"_s);
    }
    for (const auto& [box, name] : {std::pair{readonly, u"readonly"_s}, {shareable, u"shareable"_s}})
        if (changed(box) || adding) {
            domxml::removeAll(d, name);
            if (box->isChecked()) d.insertAfter(d.ownerDocument().createElement(name), target);
        }
    if (changed(serial)) {
        domxml::removeAll(d, u"serial"_s);
        if (!serial->text().trimmed().isEmpty()) domxml::setText(d.appendChild(d.ownerDocument().createElement(u"serial"_s)).toElement(), serial->text().trimmed());
    }
    saveDevice(id, d);
}

void KvmGuest::editNet(const QString& id)
{
    QDomElement n = copyOf(element(id), u"interface"_s);
    const QString type = n.attribute(u"type"_s, u"network"_s);
    const QDomElement src = n.firstChildElement(u"source"_s);
    Items sources;
    const QStringList nets = host_->networks(), bridges = host_->bridges();
    for (const QString& net : nets) sources.append({u"network:"_s + net, tr("Virtual network '%1'").arg(net)});
    for (const QString& b : bridges) sources.append({u"bridge:"_s + b, tr("Bridge device %1").arg(b)});
    sources.append({u"bridge:"_s, tr("Bridge device…")});
    sources.append({u"direct:"_s, tr("Macvtap device…")});
    sources.append({u"user:"_s, tr("Usermode networking")});
    QString current = type == u"network" ? u"network:"_s + src.attribute(u"network"_s)
                      : type == u"bridge" ? u"bridge:"_s + (bridges.contains(src.attribute(u"bridge"_s)) ? src.attribute(u"bridge"_s) : QString())
                      : type + u':';
    if (id.isEmpty()) current = nets.contains(u"default"_s) ? u"network:default"_s : sources.front().first;
    Window w(this, id.isEmpty() ? tr("Add: Network") : tr("Edit: %1").arg(selected(page()) ? selected(page())->title : id));
    QComboBox* source = choice(sources, current);
    QLineEdit* dev = line(type == u"direct" ? src.attribute(u"dev"_s) : type == u"bridge" ? src.attribute(u"bridge"_s) : QString(), u"br0"_s);
    QComboBox* mode = choice({{u"bridge"_s, u"bridge"_s}, {u"vepa"_s, u"vepa"_s}, {u"private"_s, u"private"_s}, {u"passthrough"_s, u"passthrough"_s}},
                             src.attribute(u"mode"_s, u"bridge"_s));
    QComboBox* model = choice({{u"virtio"_s, u"virtio"_s}, {u"e1000e"_s, u"e1000e"_s}, {u"e1000"_s, u"e1000"_s}, {u"rtl8139"_s, u"rtl8139"_s}},
                              attrOf(n, u"model"_s, u"type"_s).isEmpty() && id.isEmpty() ? u"virtio"_s : attrOf(n, u"model"_s, u"type"_s));
    QLineEdit* mac = line(attrOf(n, u"mac"_s, u"address"_s), tr("Made up by libvirt"));
    QCheckBox* link = check(tr("Connected"), attrOf(n, u"link"_s, u"state"_s) != u"down");
    w.add(Window::Left, tr("Network source:"), source);
    w.add(Window::Left, tr("Device name:"), dev, tr("The host's bridge, or for macvtap its network interface"));
    w.add(Window::Left, tr("Source mode:"), mode);
    w.add(Window::Right, tr("Device model:"), model, tr("virtio is fastest; Windows needs its drivers"));
    w.add(Window::Right, tr("MAC address:"), mac);
    w.add(Window::Right, QString(), link, tr("Its cable: unplugged, the guest sees no link"));
    auto follow = [=] {
        const QString s = picked(source);
        dev->setEnabled(s == u"bridge:" || s == u"direct:");
        mode->setEnabled(s == u"direct:");
    };
    connect(source, &QComboBox::currentIndexChanged, &w, follow);
    follow();
    if (!w.run()) return;
    const QList<QWidget*> fields = {source, dev, mode, model, mac, link};
    if (!id.isEmpty() && std::none_of(fields.begin(), fields.end(), [](QWidget* f) { return changed(f); })) return;
    const QString s = picked(source), kind = s.section(u':', 0, 0), name = s.section(u':', 1);
    if ((s == u"bridge:" || s == u"direct:") && dev->text().trimmed().isEmpty()) return warn(tr("Name the host's device."));
    n.setAttribute(u"type"_s, kind);
    if (changed(source) || changed(dev) || changed(mode) || id.isEmpty()) {
        QDomElement e = replaced(n, u"source"_s);
        if (kind == u"network") e.setAttribute(u"network"_s, name);
        else if (kind == u"bridge") e.setAttribute(u"bridge"_s, name.isEmpty() ? dev->text().trimmed() : name);
        else if (kind == u"direct") {
            e.setAttribute(u"dev"_s, dev->text().trimmed());
            e.setAttribute(u"mode"_s, picked(mode));
        } else n.removeChild(e);
    }
    if (changed(mac) || id.isEmpty()) {
        QString address = mac->text().trimmed();
        if (address.isEmpty()) address = domxml::randomMac(); // one for both definitions
        domxml::removeAll(n, u"mac"_s);
        n.insertBefore(n.ownerDocument().createElement(u"mac"_s), n.firstChild()).toElement().setAttribute(u"address"_s, address);
    }
    if (changed(model) || id.isEmpty()) replaced(n, u"model"_s).setAttribute(u"type"_s, picked(model));
    if (changed(link)) {
        domxml::removeAll(n, u"link"_s);
        if (!link->isChecked()) n.appendChild(n.ownerDocument().createElement(u"link"_s)).toElement().setAttribute(u"state"_s, u"down"_s);
    }
    saveDevice(id, n);
}

void KvmGuest::editInput(const QString& id)
{
    QDomElement e = copyOf(element(id), u"input"_s);
    const QString was = id.isEmpty() ? u"tablet:usb"_s : e.attribute(u"type"_s) + u':' + e.attribute(u"bus"_s);
    Window w(this, id.isEmpty() ? tr("Add: Input") : tr("Edit: Input"));
    QComboBox* kind = choice({{u"tablet:usb"_s, tr("EvTouch USB Graphics Tablet")}, {u"mouse:usb"_s, tr("Generic USB Mouse")},
                              {u"keyboard:usb"_s, tr("Generic USB Keyboard")}, {u"tablet:virtio"_s, tr("VirtIO Tablet")},
                              {u"mouse:virtio"_s, tr("VirtIO Mouse")}, {u"keyboard:virtio"_s, tr("VirtIO Keyboard")},
                              {u"mouse:ps2"_s, tr("PS/2 Mouse")}, {u"keyboard:ps2"_s, tr("PS/2 Keyboard")}}, was);
    w.add(Window::Left, tr("Type:"), kind, tr("A tablet follows the mouse exactly in the console"));
    if (!w.run() || (!id.isEmpty() && !changed(kind))) return;
    e.setAttribute(u"type"_s, picked(kind).section(u':', 0, 0));
    e.setAttribute(u"bus"_s, picked(kind).section(u':', 1));
    domxml::removeAll(e, u"address"_s);
    saveDevice(id, e);
}

void KvmGuest::editGraphics(const QString& id)
{
    QDomElement g = copyOf(element(id), u"graphics"_s);
    const QDomElement listen = g.firstChildElement(u"listen"_s);
    const bool none = listen.attribute(u"type"_s) == u"none";
    const bool autoport = id.isEmpty() || g.attribute(u"autoport"_s) == u"yes" || g.attribute(u"port"_s, u"-1"_s) == u"-1";
    Window w(this, id.isEmpty() ? tr("Add: Graphics") : tr("Edit: Display"));
    QComboBox* type = choice({{u"spice"_s, tr("Spice server")}, {u"vnc"_s, tr("VNC server")}}, g.attribute(u"type"_s, u"spice"_s));
    QComboBox* where = choice({{u"address"_s, tr("Address")}, {u"none"_s, tr("None: a local console only")}}, none ? u"none"_s : u"address"_s);
    QComboBox* address = choice({{u"127.0.0.1"_s, tr("Localhost only")}, {u"0.0.0.0"_s, tr("All interfaces")}},
                                listen.attribute(u"address"_s, g.attribute(u"listen"_s, u"127.0.0.1"_s)), true);
    QCheckBox* automatic = check(tr("Automatic port"), autoport);
    QSpinBox* port = number(5900, 65535, autoport ? 5900 : g.attribute(u"port"_s).toInt());
    QCheckBox* usePassword = check(tr("Password"), g.hasAttribute(u"passwd"_s));
    QLineEdit* password = line(g.attribute(u"passwd"_s));
    password->setEchoMode(QLineEdit::Password);
    QLineEdit* keymap = line(g.attribute(u"keymap"_s), tr("Automatic"));
    QCheckBox* gl = check(tr("OpenGL"), attrOf(g, u"gl"_s, u"enable"_s) == u"yes");
    w.add(Window::Left, tr("Type:"), type);
    w.add(Window::Left, tr("Listen type:"), where, tr("The console here connects over the network; None only for virt-manager on the host"));
    w.add(Window::Left, tr("Address:"), address);
    w.add(Window::Right, QString(), automatic);
    w.add(Window::Right, tr("Port:"), port);
    w.add(Window::Right, QString(), usePassword);
    w.add(Window::Right, tr("Password:"), password, tr("The console asks for it; a running VM takes a new one at once"));
    w.add(Window::Left, tr("Keymap:"), keymap, {}, true);
    w.add(Window::Right, QString(), gl, tr("Spice with listen type None: 3D for a local console"), true);
    auto follow = [=] {
        const bool network = picked(where) == u"address";
        address->setEnabled(network);
        automatic->setEnabled(network);
        port->setEnabled(network && !automatic->isChecked());
        password->setEnabled(usePassword->isChecked());
        gl->setEnabled(picked(type) == u"spice");
    };
    for (QComboBox* c : {type, where}) connect(c, &QComboBox::currentIndexChanged, &w, follow);
    for (QCheckBox* c : {automatic, usePassword}) connect(c, &QCheckBox::toggled, &w, follow);
    follow();
    if (!w.run()) return;
    const QList<QWidget*> fields = {type, where, address, automatic, port, usePassword, password, keymap, gl};
    if (!id.isEmpty() && std::none_of(fields.begin(), fields.end(), [](QWidget* f) { return changed(f); })) return;
    g.setAttribute(u"type"_s, picked(type));
    for (const QString& a : {u"port"_s, u"autoport"_s, u"listen"_s, u"tlsPort"_s}) g.removeAttribute(a);
    QDomElement l = replaced(g, u"listen"_s);
    if (picked(where) == u"none") {
        l.setAttribute(u"type"_s, u"none"_s);
    } else {
        l.setAttribute(u"type"_s, u"address"_s);
        l.setAttribute(u"address"_s, picked(address));
        g.setAttribute(u"listen"_s, picked(address));
        if (automatic->isChecked()) g.setAttribute(u"autoport"_s, u"yes"_s);
        else g.setAttribute(u"port"_s, port->value());
    }
    setAttr(g, u"passwd"_s, usePassword->isChecked() ? password->text() : QString());
    setAttr(g, u"keymap"_s, keymap->text().trimmed());
    domxml::removeAll(g, u"gl"_s);
    if (gl->isChecked() && picked(type) == u"spice") g.appendChild(g.ownerDocument().createElement(u"gl"_s)).toElement().setAttribute(u"enable"_s, u"yes"_s);
    saveDevice(id, g);
}

void KvmGuest::editSound(const QString& id)
{
    QDomElement s = copyOf(element(id), u"sound"_s);
    Window w(this, id.isEmpty() ? tr("Add: Sound") : tr("Edit: Sound"));
    QComboBox* model = choice({{u"ich9"_s, u"HDA (ICH9)"_s}, {u"ich6"_s, u"HDA (ICH6)"_s}, {u"ac97"_s, u"AC97"_s}, {u"es1370"_s, u"ES1370"_s},
                               {u"sb16"_s, u"Sound Blaster 16"_s}, {u"usb"_s, u"USB Audio"_s}, {u"virtio"_s, u"VirtIO"_s}},
                              s.attribute(u"model"_s, u"ich9"_s));
    w.add(Window::Left, tr("Model:"), model);
    if (!w.run() || (!id.isEmpty() && !changed(model))) return;
    s.setAttribute(u"model"_s, picked(model));
    domxml::removeAll(s, u"address"_s);
    saveDevice(id, s);
}

void KvmGuest::editChar(const QString& id, const QString& tag)
{
    QDomElement c = copyOf(element(id), tag);
    const QDomElement src = c.firstChildElement(u"source"_s), target = c.firstChildElement(u"target"_s);
    const bool channel = tag == u"channel";
    Items types = {{u"pty"_s, tr("Pseudo TTY (pty)")}, {u"dev"_s, tr("Physical host device (dev)")}, {u"file"_s, tr("Output to a file (file)")},
                   {u"pipe"_s, tr("Named pipe (pipe)")}, {u"unix"_s, tr("UNIX socket (unix)")}, {u"tcp"_s, tr("TCP net console (tcp)")},
                   {u"udp"_s, tr("UDP net console (udp)")}, {u"spicevmc"_s, tr("Spice agent (spicevmc)")}, {u"spiceport"_s, tr("Spice port (spiceport)")}};
    if (channel) types.append({u"qemu-vdagent"_s, tr("QEMU vdagent (qemu-vdagent)")});
    const QString defaultType = !channel ? u"pty"_s : u"unix"_s;
    Window w(this, id.isEmpty() ? tr("Add: %1").arg(tag == u"serial" ? tr("Serial") : tag == u"parallel" ? tr("Parallel") : tag == u"console" ? tr("Console") : tr("Channel"))
                                : tr("Edit: %1").arg(selected(page()) ? selected(page())->title : id));
    QComboBox* type = choice(types, c.attribute(u"type"_s, defaultType));
    QLineEdit* path = line(src.attribute(u"path"_s), u"/var/log/guest.log"_s);
    QLineEdit* host = line(src.attribute(u"host"_s, u"127.0.0.1"_s));
    QSpinBox* port = number(1, 65535, src.attribute(u"service"_s, u"4555"_s).toInt());
    QComboBox* mode = choice({{u"bind"_s, tr("Server mode (bind)")}, {u"connect"_s, tr("Client mode (connect)")}}, src.attribute(u"mode"_s, u"bind"_s));
    QCheckBox* telnet = check(tr("Use Telnet"), attrOf(c, u"protocol"_s, u"type"_s) == u"telnet");
    Items targets = tag == u"serial" ? Items{{u"isa-serial"_s, u"ISA"_s}, {u"usb-serial"_s, u"USB"_s}, {u"pci-serial"_s, u"PCI"_s}}
                    : tag == u"console" ? Items{{u"serial"_s, tr("Serial")}, {u"virtio"_s, u"VirtIO"_s}}
                    : tag == u"channel" ? Items{{u"virtio"_s, u"VirtIO"_s}}
                                        : Items{};
    QComboBox* targetType = choice(targets, target.attribute(u"type"_s, targets.isEmpty() ? QString() : targets.front().first));
    QComboBox* name = choice({{u"org.qemu.guest_agent.0"_s, tr("org.qemu.guest_agent.0 (QEMU guest agent)")},
                              {u"com.redhat.spice.0"_s, tr("com.redhat.spice.0 (Spice agent)")},
                              {u"org.spice-space.webdav.0"_s, tr("org.spice-space.webdav.0 (Spice folder sharing)")},
                              {u"org.libguestfs.channel.0"_s, u"org.libguestfs.channel.0"_s}},
                             target.attribute(u"name"_s, u"org.qemu.guest_agent.0"_s), true);
    w.add(Window::Left, tr("Device type:"), type);
    w.add(Window::Left, tr("Path:"), path);
    w.add(Window::Left, tr("Mode:"), mode);
    w.add(Window::Right, tr("Host:"), host);
    w.add(Window::Right, tr("Port:"), port);
    w.add(Window::Right, QString(), telnet);
    if (!targets.isEmpty()) w.add(Window::Left, tr("Target type:"), targetType);
    if (channel) w.add(Window::Wide, tr("Name:"), name);
    auto follow = [=] {
        const QString t = picked(type);
        path->setEnabled(t == u"dev" || t == u"file" || t == u"pipe" || t == u"unix");
        mode->setEnabled(t == u"unix" || t == u"tcp");
        host->setEnabled(t == u"tcp" || t == u"udp");
        port->setEnabled(host->isEnabled());
        telnet->setEnabled(t == u"tcp");
    };
    connect(type, &QComboBox::currentIndexChanged, &w, follow);
    follow();
    if (!w.run()) return;
    const QList<QWidget*> fields = {type, path, host, port, mode, telnet, targetType, name};
    if (!id.isEmpty() && std::none_of(fields.begin(), fields.end(), [](QWidget* f) { return changed(f); })) return;
    const QString t = picked(type);
    c.setAttribute(u"type"_s, t);
    domxml::removeAll(c, u"source"_s);
    domxml::removeAll(c, u"protocol"_s);
    QDomElement s = c.ownerDocument().createElement(u"source"_s);
    if (path->isEnabled() && !path->text().trimmed().isEmpty()) s.setAttribute(u"path"_s, path->text().trimmed());
    if (mode->isEnabled() && (t != u"unix" || !path->text().trimmed().isEmpty() || picked(mode) != u"bind")) s.setAttribute(u"mode"_s, picked(mode));
    if (host->isEnabled()) {
        s.setAttribute(u"host"_s, host->text().trimmed());
        s.setAttribute(u"service"_s, port->value());
    }
    if (s.hasAttributes()) c.insertBefore(s, c.firstChild());
    if (telnet->isEnabled() && telnet->isChecked()) c.insertAfter(c.ownerDocument().createElement(u"protocol"_s), s).toElement().setAttribute(u"type"_s, u"telnet"_s);
    QDomElement tg = domxml::child(c, u"target"_s);
    if (!targets.isEmpty()) tg.setAttribute(u"type"_s, picked(targetType));
    if (channel) setAttr(tg, u"name"_s, t == u"spicevmc" && !changed(name) && id.isEmpty() ? u"com.redhat.spice.0"_s : picked(name));
    if (tag == u"serial" && picked(targetType) != target.attribute(u"type"_s)) domxml::removeAll(c, u"address"_s);
    saveDevice(id, c);
}

void KvmGuest::addHostDevice(const QString& type)
{
    std::vector<proxmox::GridRow> rows;
    const std::vector<LibvirtVms::HostDevice> devices = host_->hostDevices();
    for (const LibvirtVms::HostDevice& d : devices)
        if (d.type == type) rows.push_back({d.xml, {d.title, d.key}});
    if (rows.empty()) return warn(tr("libvirt lists no such devices on the host."));
    Window w(this, type == u"pci" ? tr("Add: PCI Host Device") : tr("Add: USB Host Device"));
    QComboBox* device = grid({tr("Device"), tr("ID")}, rows, rows.front().value);
    w.add(Window::Wide, tr("Host device:"), device,
          type == u"usb" ? tr("It leaves the host while the VM runs") : tr("Its driver on the host is unbound while the VM runs; the IOMMU must be on"));
    if (!w.run()) return;
    QDomDocument doc;
    doc.setContent(picked(device));
    saveDevice({}, doc.documentElement());
}

void KvmGuest::editHostDevice(const QString& id)
{
    QDomElement h = copyOf(element(id), u"hostdev"_s);
    const bool pci = h.attribute(u"type"_s) == u"pci";
    QString title = id.section(u':', 1);
    for (const LibvirtVms::HostDevice& d : host_->hostDevices())
        if (u"hostdev:"_s + d.key == id) title = d.title;
    Window w(this, tr("Edit: %1").arg(selected(page()) ? selected(page())->title : id));
    w.add(Window::Wide, tr("Host device:"), new QLabel(title));
    QComboBox* policy = choice(defaulted({{u"mandatory"_s, tr("Mandatory: it doesn't start without it")},
                                          {u"requisite"_s, tr("Requisite: needed at its first start only")},
                                          {u"optional"_s, tr("Optional: starts without it")}}),
                               attrOf(h, u"source"_s, u"startupPolicy"_s));
    QCheckBox* rom = check(tr("ROM BAR"), attrOf(h, u"rom"_s, u"bar"_s) != u"off");
    if (pci) w.add(Window::Left, QString(), rom, tr("Expose the device's option ROM to the guest"));
    else w.add(Window::Left, tr("Startup policy:"), policy);
    if (!w.run() || (!changed(policy) && !changed(rom))) return;
    if (pci) {
        domxml::removeAll(h, u"rom"_s);
        if (!rom->isChecked()) h.appendChild(h.ownerDocument().createElement(u"rom"_s)).toElement().setAttribute(u"bar"_s, u"off"_s);
    } else {
        setAttr(domxml::child(h, u"source"_s), u"startupPolicy"_s, picked(policy));
    }
    saveDevice(id, h);
}

void KvmGuest::addRedirect()
{
    QDomElement r = fresh(u"redirdev"_s);
    r.setAttribute(u"bus"_s, u"usb"_s);
    r.setAttribute(u"type"_s, u"spicevmc"_s);
    saveDevice({}, r);
}

void KvmGuest::editVideo(const QString& id)
{
    QDomElement v = copyOf(element(id), u"video"_s);
    QDomElement m = v.firstChildElement(u"model"_s);
    Window w(this, id.isEmpty() ? tr("Add: Video") : tr("Edit: Video"));
    QComboBox* model = choice({{u"virtio"_s, u"Virtio"_s}, {u"qxl"_s, u"QXL"_s}, {u"vga"_s, u"VGA"_s}, {u"bochs"_s, u"Bochs"_s}, {u"ramfb"_s, u"Ramfb"_s},
                               {u"cirrus"_s, u"Cirrus"_s}, {u"none"_s, tr("None")}},
                              m.attribute(u"type"_s, u"virtio"_s));
    QCheckBox* accel = check(tr("3D acceleration"), attrOf(m, u"acceleration"_s, u"accel3d"_s) == u"yes");
    w.add(Window::Left, tr("Model:"), model, tr("Virtio for Linux guests, QXL for Windows with Spice"));
    w.add(Window::Left, QString(), accel, tr("Virtio with Spice OpenGL"));
    if (!w.run() || (!id.isEmpty() && !changed(model) && !changed(accel))) return;
    QDomElement mm = domxml::child(v, u"model"_s);
    if (changed(model) || id.isEmpty()) { // another model's sizes don't fit
        for (const QString& a : {u"ram"_s, u"vram"_s, u"vram64"_s, u"vgamem"_s}) mm.removeAttribute(a);
        mm.setAttribute(u"type"_s, picked(model));
        if (!mm.hasAttribute(u"heads"_s) && picked(model) != u"none") mm.setAttribute(u"heads"_s, 1);
    }
    domxml::removeAll(mm, u"acceleration"_s);
    if (accel->isChecked() && picked(model) == u"virtio") mm.appendChild(mm.ownerDocument().createElement(u"acceleration"_s)).toElement().setAttribute(u"accel3d"_s, u"yes"_s);
    saveDevice(id, v);
}

void KvmGuest::editWatchdog(const QString& id)
{
    QDomElement d = copyOf(element(id), u"watchdog"_s);
    Window w(this, id.isEmpty() ? tr("Add: Watchdog") : tr("Edit: Watchdog"));
    QComboBox* model = choice({{u"itco"_s, u"iTCO (Q35)"_s}, {u"i6300esb"_s, u"i6300esb"_s}, {u"ib700"_s, u"ib700"_s}, {u"diag288"_s, u"diag288"_s}},
                              d.attribute(u"model"_s, u"itco"_s));
    QComboBox* action = choice({{u"reset"_s, tr("Forcefully reset the guest")}, {u"shutdown"_s, tr("Gracefully shut down the guest")},
                                {u"poweroff"_s, tr("Forcefully power off the guest")}, {u"pause"_s, tr("Pause the guest")}, {u"none"_s, tr("Do nothing")},
                                {u"dump"_s, tr("Dump guest memory core")}, {u"inject-nmi"_s, tr("Inject an NMI")}},
                               d.attribute(u"action"_s, u"reset"_s));
    w.add(Window::Left, tr("Model:"), model);
    w.add(Window::Left, tr("Action:"), action, tr("When the guest stops resetting it"));
    if (!w.run() || (!id.isEmpty() && !changed(model) && !changed(action))) return;
    d.setAttribute(u"model"_s, picked(model));
    d.setAttribute(u"action"_s, picked(action));
    if (changed(model)) domxml::removeAll(d, u"address"_s);
    saveDevice(id, d);
}

void KvmGuest::editController(const QString& id)
{
    QDomElement c = copyOf(element(id), u"controller"_s);
    const QString was = c.attribute(u"type"_s, u"usb"_s);
    static const QHash<QString, Items> models = {
        {u"usb"_s, {{u"qemu-xhci"_s, u"USB 3 (qemu-xhci)"_s}, {u"nec-xhci"_s, u"USB 3 (nec-xhci)"_s}, {u"ich9-ehci1"_s, u"USB 2 (ich9-ehci1)"_s},
                    {u"piix3-uhci"_s, u"USB 1 (piix3-uhci)"_s}, {u"none"_s, u"None"_s}}},
        {u"scsi"_s, {{u"virtio-scsi"_s, u"VirtIO SCSI"_s}, {u"lsilogic"_s, u"LSI Logic"_s}, {u"lsisas1068"_s, u"LSI SAS 1068"_s}}},
        {u"virtio-serial"_s, {}}, {u"sata"_s, {}}, {u"ide"_s, {}}, {u"ccid"_s, {}}};
    Window w(this, id.isEmpty() ? tr("Add: Controller") : tr("Edit: %1").arg(selected(page()) ? selected(page())->title : id));
    QComboBox* type = choice({{u"usb"_s, u"USB"_s}, {u"scsi"_s, u"SCSI"_s}, {u"virtio-serial"_s, u"VirtIO Serial"_s}, {u"sata"_s, u"SATA"_s},
                              {u"ide"_s, u"IDE"_s}, {u"ccid"_s, u"CCID"_s}},
                             was);
    type->setEnabled(id.isEmpty());
    QComboBox* model = choice(defaulted(models.value(was)), c.attribute(u"model"_s));
    w.add(Window::Left, tr("Type:"), type);
    w.add(Window::Left, tr("Model:"), model);
    connect(type, &QComboBox::currentIndexChanged, &w, [=] {
        model->clear();
        for (const auto& [v, text] : defaulted(models.value(picked(type)))) model->addItem(text, v);
    });
    if (!w.run() || (!id.isEmpty() && !changed(model))) return;
    if (id.isEmpty()) {
        int index = 0;
        for (QDomElement e = root().firstChildElement(u"devices"_s).firstChildElement(u"controller"_s); !e.isNull(); e = e.nextSiblingElement(u"controller"_s))
            if (e.attribute(u"type"_s) == picked(type)) index = std::max(index, e.attribute(u"index"_s).toInt() + 1);
        c.setAttribute(u"type"_s, picked(type));
        c.setAttribute(u"index"_s, index);
    }
    setAttr(c, u"model"_s, picked(model));
    domxml::removeAll(c, u"address"_s);
    saveDevice(id, c);
}

void KvmGuest::editFilesystem(const QString& id)
{
    QDomElement f = copyOf(element(id), u"filesystem"_s);
    Window w(this, id.isEmpty() ? tr("Add: Filesystem") : tr("Edit: Filesystem"));
    QComboBox* driver = choice({{u"virtiofs"_s, u"virtiofs"_s}, {u"path"_s, tr("9p (path)")}}, attrOf(f, u"driver"_s, u"type"_s).isEmpty() ? u"virtiofs"_s : attrOf(f, u"driver"_s, u"type"_s));
    QLineEdit* source = line(attrOf(f, u"source"_s, u"dir"_s), u"/srv/share"_s);
    QLineEdit* target = line(attrOf(f, u"target"_s, u"dir"_s), u"share"_s);
    QCheckBox* readonly = check(tr("Export filesystem as readonly mount"), !f.firstChildElement(u"readonly"_s).isNull());
    w.add(Window::Left, tr("Driver:"), driver, tr("virtiofs: fast, needs shared memory (turned on with it)"));
    w.add(Window::Left, tr("Source path:"), source, tr("A directory on the host"));
    w.add(Window::Left, tr("Target path:"), target, tr("The mount tag: mount -t virtiofs share /mnt in the guest"));
    w.add(Window::Left, QString(), readonly);
    if (!w.run() || (!id.isEmpty() && !changed(driver) && !changed(source) && !changed(target) && !changed(readonly))) return;
    if (source->text().trimmed().isEmpty() || target->text().trimmed().isEmpty()) return warn(tr("Both paths are needed."));
    f.setAttribute(u"type"_s, u"mount"_s);
    f.setAttribute(u"accessmode"_s, u"passthrough"_s);
    replaced(f, u"driver"_s).setAttribute(u"type"_s, picked(driver));
    replaced(f, u"source"_s).setAttribute(u"dir"_s, source->text().trimmed());
    replaced(f, u"target"_s).setAttribute(u"dir"_s, target->text().trimmed());
    domxml::removeAll(f, u"readonly"_s);
    if (readonly->isChecked()) f.appendChild(f.ownerDocument().createElement(u"readonly"_s));
    if (picked(driver) == u"virtiofs" && root().firstChildElement(u"memoryBacking"_s).firstChildElement(u"source"_s).isNull()) {
        const QString text = domxml::elementXml(f);
        save([&](QDomElement domain) { // virtiofs needs shared memory
            QDomElement b = domxml::child(domain, u"memoryBacking"_s);
            b.appendChild(domain.ownerDocument().createElement(u"source"_s)).toElement().setAttribute(u"type"_s, u"memfd"_s);
            b.appendChild(domain.ownerDocument().createElement(u"access"_s)).toElement().setAttribute(u"mode"_s, u"shared"_s);
            QDomDocument copy;
            copy.setContent(text);
            QDomElement devices = domxml::child(domain, u"devices"_s);
            const QDomNode node = domain.ownerDocument().importNode(copy.documentElement(), true);
            if (const QDomElement old = element(id); !id.isEmpty() && !old.isNull()) {
                for (const Row& r : domxml::hardware(domain, false))
                    if (r.id == id && r.index >= 0) devices.replaceChild(node, domxml::device(domain, r.index));
            } else {
                devices.appendChild(node);
            }
        });
        return;
    }
    saveDevice(id, f);
}

void KvmGuest::editSmartcard(const QString& id)
{
    QDomElement s = copyOf(element(id), u"smartcard"_s);
    Window w(this, id.isEmpty() ? tr("Add: Smartcard") : tr("Edit: Smartcard"));
    QComboBox* mode = choice({{u"passthrough"_s, tr("Passthrough: the card at the Spice console")}, {u"host"_s, tr("Host: the host's card reader")}},
                             s.attribute(u"mode"_s, u"passthrough"_s));
    w.add(Window::Left, tr("Mode:"), mode);
    if (!w.run() || (!id.isEmpty() && !changed(mode))) return;
    s.setAttribute(u"mode"_s, picked(mode));
    setAttr(s, u"type"_s, picked(mode) == u"passthrough" ? u"spicevmc"_s : QString());
    saveDevice(id, s);
}

void KvmGuest::editTpm(const QString& id)
{
    QDomElement t = copyOf(element(id), u"tpm"_s);
    const QDomElement backend = t.firstChildElement(u"backend"_s);
    Window w(this, id.isEmpty() ? tr("Add: TPM") : tr("Edit: TPM"));
    QComboBox* type = choice({{u"emulator"_s, tr("Emulated (swtpm)")}, {u"passthrough"_s, tr("Passthrough of the host's")}}, backend.attribute(u"type"_s, u"emulator"_s));
    QComboBox* model = choice({{u"tpm-crb"_s, u"CRB"_s}, {u"tpm-tis"_s, u"TIS"_s}}, t.attribute(u"model"_s, u"tpm-crb"_s));
    QComboBox* version = choice({{u"2.0"_s, u"2.0"_s}, {u"1.2"_s, u"1.2"_s}}, backend.attribute(u"version"_s, u"2.0"_s));
    QLineEdit* path = line(attrOf(backend, u"device"_s, u"path"_s).isEmpty() ? u"/dev/tpm0"_s : attrOf(backend, u"device"_s, u"path"_s));
    w.add(Window::Left, tr("Type:"), type, tr("Windows 11 needs an emulated TPM 2.0"));
    w.add(Window::Left, tr("Model:"), model);
    w.add(Window::Right, tr("Version:"), version);
    w.add(Window::Right, tr("Device path:"), path);
    auto follow = [=] {
        version->setEnabled(picked(type) == u"emulator");
        path->setEnabled(!version->isEnabled());
    };
    connect(type, &QComboBox::currentIndexChanged, &w, follow);
    follow();
    if (!w.run() || (!id.isEmpty() && !changed(type) && !changed(model) && !changed(version) && !changed(path))) return;
    t.setAttribute(u"model"_s, picked(model));
    QDomElement b = replaced(t, u"backend"_s);
    b.setAttribute(u"type"_s, picked(type));
    if (picked(type) == u"emulator") b.setAttribute(u"version"_s, picked(version));
    else b.appendChild(b.ownerDocument().createElement(u"device"_s)).toElement().setAttribute(u"path"_s, path->text().trimmed());
    saveDevice(id, t);
}

void KvmGuest::editRng(const QString& id)
{
    QDomElement r = copyOf(element(id), u"rng"_s);
    Window w(this, id.isEmpty() ? tr("Add: Random Number Generator") : tr("Edit: RNG"));
    QComboBox* path = choice({{u"/dev/urandom"_s, u"/dev/urandom"_s}, {u"/dev/random"_s, u"/dev/random"_s}, {u"/dev/hwrng"_s, u"/dev/hwrng"_s}},
                             r.firstChildElement(u"backend"_s).text().isEmpty() ? u"/dev/urandom"_s : r.firstChildElement(u"backend"_s).text(), true);
    w.add(Window::Left, tr("Host device:"), path, tr("A virtio-rng device fed from it"));
    if (!w.run() || (!id.isEmpty() && !changed(path))) return;
    r.setAttribute(u"model"_s, u"virtio"_s);
    QDomElement b = replaced(r, u"backend"_s);
    b.setAttribute(u"model"_s, u"random"_s);
    domxml::setText(b, picked(path));
    saveDevice(id, r);
}

void KvmGuest::editPanic(const QString& id)
{
    QDomElement p = copyOf(element(id), u"panic"_s);
    Window w(this, id.isEmpty() ? tr("Add: Panic Notifier") : tr("Edit: Panic Notifier"));
    QComboBox* model = choice(defaulted({{u"isa"_s, u"ISA"_s}, {u"pvpanic"_s, u"pvpanic (PCI)"_s}, {u"hyperv"_s, u"Hyper-V"_s}}), p.attribute(u"model"_s));
    w.add(Window::Left, tr("Model:"), model, tr("The guest reports its kernel panics: On crash then decides"));
    if (!w.run() || (!id.isEmpty() && !changed(model))) return;
    setAttr(p, u"model"_s, picked(model));
    domxml::removeAll(p, u"address"_s);
    saveDevice(id, p);
}

void KvmGuest::editVsock(const QString& id)
{
    QDomElement v = copyOf(element(id), u"vsock"_s);
    const QDomElement cid = v.firstChildElement(u"cid"_s);
    Window w(this, id.isEmpty() ? tr("Add: VirtIO VSOCK") : tr("Edit: VirtIO VSOCK"));
    QCheckBox* automatic = check(tr("Automatic CID"), cid.isNull() || cid.attribute(u"auto"_s) == u"yes");
    QSpinBox* address = number(3, 0x7fffffff, std::max(3, cid.attribute(u"address"_s).toInt()));
    w.add(Window::Left, QString(), automatic);
    w.add(Window::Left, tr("Guest CID:"), address, tr("Its address for host-guest sockets"));
    connect(automatic, &QCheckBox::toggled, address, &QWidget::setDisabled);
    address->setDisabled(automatic->isChecked());
    if (!w.run() || (!id.isEmpty() && !changed(automatic) && !changed(address))) return;
    v.setAttribute(u"model"_s, u"virtio"_s);
    QDomElement c = replaced(v, u"cid"_s);
    if (automatic->isChecked()) c.setAttribute(u"auto"_s, u"yes"_s);
    else c.setAttribute(u"address"_s, address->value());
    saveDevice(id, v);
}
