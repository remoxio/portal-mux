#include "app/KvmActions.h"
#include "app/DomainXml.h"
#include "app/FormWizard.h"
#include "app/LibvirtVms.h"
#include "app/ProxmoxForm.h"

#include <QComboBox>
#include <QDomDocument>
#include <QFileInfo>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPointer>
#include <QProcess>
#include <QProgressDialog>
#include <QSpinBox>
#include <QUuid>

#include <set>

using namespace proxmox::form;
using Qt::StringLiterals::operator""_s;

namespace kvm {

namespace {

QString tr(const char* text) { return QCoreApplication::translate("KvmActions", text); }

std::set<QString> poolVolumes(LibvirtVms* host)
{
    std::set<QString> paths;
    for (const LibvirtVms::Pool& p : host->pools())
        for (const LibvirtVms::Volume& v : p.volumes) paths.insert(v.path);
    return paths;
}

bool taken(LibvirtVms* host, const QString& name)
{
    return std::any_of(host->vms().begin(), host->vms().end(), [&](const LibvirtVms::Vm& vm) { return QString::fromStdString(vm.name) == name; });
}

struct Disk {
    QDomElement element;
    QString path, target, device;
    bool writable;
};

std::vector<Disk> disksOf(const QDomElement& domain)
{
    std::vector<Disk> out;
    for (QDomElement d = domain.firstChildElement(u"devices"_s).firstChildElement(u"disk"_s); !d.isNull(); d = d.nextSiblingElement(u"disk"_s)) {
        const QDomElement source = d.firstChildElement(u"source"_s);
        const QString path = source.attribute(u"file"_s, source.attribute(u"dev"_s));
        if (path.isEmpty()) continue;
        const QString device = d.attribute(u"device"_s, u"disk"_s);
        out.push_back({d, path, d.firstChildElement(u"target"_s).attribute(u"dev"_s), device,
                       device == u"disk" && d.firstChildElement(u"readonly"_s).isNull() && d.firstChildElement(u"shareable"_s).isNull()});
    }
    return out;
}

void warn(QWidget* parent, const QString& title, const QString& text) { QMessageBox::warning(parent, title, text); }

} // namespace

std::map<QString, QStringList> diskUsers(LibvirtVms* host)
{
    std::map<QString, QStringList> users;
    for (const LibvirtVms::Vm& vm : host->vms()) {
        QString error;
        QDomDocument doc;
        if (!doc.setContent(host->domainXml(vm.uuid, false, error))) continue;
        for (const Disk& d : disksOf(doc.documentElement()))
            if (!users[d.path].contains(QString::fromStdString(vm.name))) users[d.path] << QString::fromStdString(vm.name);
    }
    return users;
}

std::vector<proxmox::GridRow> osRows()
{
    std::vector<proxmox::GridRow> rows;
    QProcess query;
    query.start(u"osinfo-query"_s, {u"os"_s, u"--fields=short-id,name,id"_s});
    if (query.waitForFinished(5000))
        for (const QString& line : QString::fromUtf8(query.readAllStandardOutput()).split(u'\n').mid(2)) {
            const QStringList c = line.split(u'|');
            if (c.size() == 3) rows.push_back({c[2].trimmed(), {c[1].trimmed(), c[0].trimmed()}});
        }
    if (rows.empty()) // without libosinfo's tools: the usual ones
        for (const auto& [id, name, shortId] : {std::tuple{"http://libosinfo.org/linux/2024", "Generic Linux 2024", "linux2024"},
                                                {"http://microsoft.com/win/11", "Microsoft Windows 11", "win11"},
                                                {"http://microsoft.com/win/10", "Microsoft Windows 10", "win10"},
                                                {"http://microsoft.com/win/2k22", "Microsoft Windows Server 2022", "win2k22"},
                                                {"http://ubuntu.com/ubuntu/24.04", "Ubuntu 24.04 LTS", "ubuntu24.04"},
                                                {"http://debian.org/debian/13", "Debian 13", "debian13"},
                                                {"http://fedoraproject.org/fedora/43", "Fedora Linux 43", "fedora43"}})
            rows.push_back({QLatin1String(id), {QLatin1String(name), QLatin1String(shortId)}});
    return rows;
}

void newVm(LibvirtVms* host, QWidget* parent, Opened opened)
{
    int n = 1;
    while (taken(host, u"vm%1"_s.arg(n))) ++n;
    const int hostCpus = std::max(1, host->host().cpus);
    const int hostMiB = std::max(256, int(host->host().memoryKiB / 1024));
    std::vector<proxmox::GridRow> isos, disks;
    Items pools;
    for (const LibvirtVms::Pool& p : host->pools()) {
        if (p.active && !p.path.isEmpty()) pools.append({p.name, u"%1 (%2 free)"_s.arg(p.name, proxmox::humanSize(p.available))});
        for (const LibvirtVms::Volume& v : p.volumes)
            (v.path.endsWith(u".iso"_s, Qt::CaseInsensitive) ? isos : disks).push_back({v.path, {v.name, p.name, proxmox::humanSize(v.capacity)}});
    }
    Items sources;
    for (const QString& net : host->networks()) sources.append({u"network:"_s + net, tr("Virtual network '%1'").arg(net)});
    for (const QString& b : host->bridges()) sources.append({u"bridge:"_s + b, tr("Bridge device %1").arg(b)});
    sources.append({u"user:"_s, tr("Usermode networking")});
    sources.append({u"none:"_s, tr("None")});

    Wizard wz(parent, tr("New Virtual Machine on %1").arg(host->name()));
    Wizard::Tab general = wz.add(tr("General"));
    QLineEdit* name = line(u"vm%1"_s.arg(n));
    QComboBox* install = choice({{u"iso"_s, tr("Local install media (ISO image)")}, {u"import"_s, tr("Import an existing disk image")},
                                 {u"manual"_s, tr("Manual install: no media")}},
                                u"iso"_s);
    QComboBox* iso = grid({tr("Volume"), tr("Pool"), tr("Size")}, isos, isos.empty() ? QString() : isos.front().value, true);
    iso->lineEdit()->setPlaceholderText(tr("A path on the host"));
    QComboBox* os = grid({tr("Operating system"), tr("Short ID")}, osRows(), u"http://libosinfo.org/linux/2024"_s, true);
    general.left->addRow(tr("Name:"), name);
    general.left->addRow(tr("Install from:"), install);
    general.left->addRow(tr("ISO image:"), iso);
    general.right->addRow(tr("Operating system:"), os);
    general.below->addWidget(new QLabel(tr("The operating system picks the defaults below, as virt-manager's.")));
    general.below->addStretch();

    Wizard::Tab system = wz.add(tr("System"));
    QComboBox* firmware = choice({{u"bios"_s, u"BIOS"_s}, {u"efi"_s, u"UEFI"_s}, {u"secure"_s, tr("UEFI with Secure Boot")}}, u"efi"_s);
    QComboBox* chipset = choice({{u"q35"_s, u"Q35"_s}, {u"pc"_s, u"i440FX"_s}}, u"q35"_s);
    QCheckBox* tpm = check(tr("Add an emulated TPM 2.0"), false);
    system.left->addRow(tr("Firmware:"), firmware);
    system.left->addRow(tr("Chipset:"), chipset);
    system.right->addRow(QString(), tpm);
    system.below->addStretch();

    Wizard::Tab cpuTab = wz.add(tr("CPU"));
    QSpinBox* cpus = number(1, hostCpus, std::min(2, hostCpus));
    cpuTab.left->addRow(tr("vCPUs:"), cpus);
    cpuTab.right->addRow(new QLabel(tr("The host has %1").arg(hostCpus)));
    cpuTab.below->addStretch();

    Wizard::Tab memoryTab = wz.add(tr("Memory"));
    QSpinBox* memory = number(64, hostMiB, std::min(4096, hostMiB / 2));
    memory->setSuffix(u" MiB"_s);
    memory->setSingleStep(256);
    memoryTab.left->addRow(tr("Memory:"), memory);
    memoryTab.right->addRow(new QLabel(tr("The host has %1 MiB").arg(hostMiB)));
    memoryTab.below->addStretch();

    Wizard::Tab diskTab = wz.add(tr("Disks"));
    QCheckBox* create = check(tr("Create a disk image"), true);
    QComboBox* pool = choice(pools, pools.isEmpty() ? QString() : pools.front().first);
    QSpinBox* size = number(1, 65536, 20);
    size->setSuffix(u" GiB"_s);
    QComboBox* format = choice({{u"qcow2"_s, u"qcow2"_s}, {u"raw"_s, u"raw"_s}}, u"qcow2"_s);
    QComboBox* existing = grid({tr("Volume"), tr("Pool"), tr("Size")}, disks, disks.empty() ? QString() : disks.front().value, true);
    existing->lineEdit()->setPlaceholderText(tr("A path on the host"));
    QComboBox* bus = choice({{u"virtio"_s, u"VirtIO"_s}, {u"sata"_s, u"SATA"_s}, {u"scsi"_s, u"SCSI"_s}}, u"virtio"_s);
    diskTab.left->addRow(QString(), create);
    diskTab.left->addRow(tr("Pool:"), pool);
    diskTab.left->addRow(tr("Size:"), size);
    diskTab.left->addRow(tr("Format:"), format);
    diskTab.right->addRow(tr("Existing image:"), existing);
    diskTab.right->addRow(tr("Bus:"), bus);
    diskTab.below->addStretch();

    Wizard::Tab netTab = wz.add(tr("Network"));
    const QStringList nets = host->networks();
    QComboBox* source = choice(sources, nets.contains(u"default"_s) ? u"network:default"_s : nets.isEmpty() ? u"user:"_s : u"network:"_s + nets.front());
    QComboBox* model = choice({{u"virtio"_s, u"virtio"_s}, {u"e1000e"_s, u"e1000e"_s}, {u"rtl8139"_s, u"rtl8139"_s}}, u"virtio"_s);
    netTab.left->addRow(tr("Network source:"), source);
    netTab.right->addRow(tr("Device model:"), model);
    netTab.below->addStretch();

    auto windows = [os] { return picked(os).contains(u"microsoft.com/win"_s); };
    auto followOs = [=] { // virt-manager's choices for it
        const bool w = windows();
        bus->setCurrentIndex(bus->findData(w ? u"sata"_s : u"virtio"_s));
        model->setCurrentIndex(model->findData(w ? u"e1000e"_s : u"virtio"_s));
        tpm->setChecked(picked(os).contains(u"/win/11"_s) || picked(os).contains(u"/win/2k25"_s));
        if (tpm->isChecked()) firmware->setCurrentIndex(firmware->findData(u"secure"_s));
    };
    auto followInstall = [=] {
        const QString how = picked(install);
        iso->setEnabled(how == u"iso");
        if (how == u"import") create->setChecked(false);
        create->setEnabled(how != u"import");
    };
    auto followCreate = [=] {
        for (QWidget* w : {static_cast<QWidget*>(pool), static_cast<QWidget*>(size), static_cast<QWidget*>(format)}) w->setEnabled(create->isChecked());
        existing->setEnabled(!create->isChecked());
    };
    QObject::connect(os, &QComboBox::currentIndexChanged, &wz, followOs);
    QObject::connect(install, &QComboBox::currentIndexChanged, &wz, followInstall);
    QObject::connect(create, &QCheckBox::toggled, &wz, followCreate);
    followInstall();
    followCreate();

    auto params = [=] {
        QUrlQuery q;
        q.addQueryItem(tr("Name"), name->text().trimmed());
        q.addQueryItem(tr("Operating system"), os->currentText());
        q.addQueryItem(tr("Install from"), install->currentText());
        if (picked(install) == u"iso") q.addQueryItem(tr("ISO image"), picked(iso));
        q.addQueryItem(tr("Firmware"), firmware->currentText());
        q.addQueryItem(tr("Chipset"), chipset->currentText());
        if (tpm->isChecked()) q.addQueryItem(u"TPM"_s, u"2.0"_s);
        q.addQueryItem(tr("vCPUs"), QString::number(cpus->value()));
        q.addQueryItem(tr("Memory"), memory->text());
        q.addQueryItem(tr("Disk"), create->isChecked() ? tr("New %1 GiB %2 in %3, %4").arg(size->value()).arg(picked(format), picked(pool), bus->currentText())
                                                         : picked(existing).isEmpty() ? tr("None") : u"%1, %2"_s.arg(picked(existing), bus->currentText()));
        q.addQueryItem(tr("Network"), u"%1, %2"_s.arg(source->currentText(), picked(model)));
        return q;
    };
    auto check = [=]() -> std::pair<int, QString> {
        const QString n = name->text().trimmed();
        if (n.isEmpty() || n.contains(u'/')) return {0, tr("A name is needed, without /.")};
        if (taken(host, n)) return {0, tr("%1 has a virtual machine named %2 already.").arg(host->name(), n)};
        if (picked(install) == u"iso" && picked(iso).isEmpty()) return {0, tr("Pick an ISO image, or a path to one on the host.")};
        if (create->isChecked() && pools.isEmpty()) return {4, tr("The host has no active storage pool with a directory for the disk image.")};
        if (picked(install) == u"import" && picked(existing).isEmpty()) return {4, tr("Pick the disk image to import.")};
        return {-1, {}};
    };
    if (!wz.run(params, check)) return;

    const QString vmName = name->text().trimmed();
    QString diskPath = create->isChecked() ? QString() : picked(existing);
    if (create->isChecked()) {
        const QString file = u"%1.%2"_s.arg(vmName, picked(format));
        if (const QString error = host->createVolume(picked(pool), file, (long long)size->value() << 30, picked(format), diskPath); !error.isEmpty())
            return warn(parent, wz.windowTitle(), error);
    }
    QDomDocument caps;
    caps.setContent(host->capabilities());
    const QString arch = host->hostArch();
    bool kvm = false;
    for (QDomElement g = caps.documentElement().firstChildElement(u"guest"_s); !g.isNull(); g = g.nextSiblingElement(u"guest"_s))
        if (g.firstChildElement(u"arch"_s).attribute(u"name"_s) == arch)
            for (QDomElement d = g.firstChildElement(u"arch"_s).firstChildElement(u"domain"_s); !d.isNull(); d = d.nextSiblingElement(u"domain"_s))
                kvm = kvm || d.attribute(u"type"_s) == u"kvm";
    const bool w = windows(), secure = picked(firmware) == u"secure", efi = picked(firmware) != u"bios";
    const QString diskBus = picked(bus);
    const QString diskDev = diskBus == u"virtio" ? u"vda"_s : u"sda"_s;
    const QString cdDev = diskBus == u"virtio" || diskPath.isEmpty() ? u"sda"_s : u"sdb"_s;
    const bool fromIso = picked(install) == u"iso";
    QString devices;
    if (!diskPath.isEmpty()) {
        const QString type = create->isChecked() ? picked(format) : QFileInfo(diskPath).suffix() == u"qcow2" ? u"qcow2"_s : u"raw"_s;
        devices += u"<disk type='%1' device='disk'><driver name='qemu' type='%2' discard='unmap'/><source %3='%4'/><target dev='%5' bus='%6'/><boot order='%7'/></disk>"_s
                       .arg(diskPath.startsWith(u"/dev/"_s) ? u"block"_s : u"file"_s, type, diskPath.startsWith(u"/dev/"_s) ? u"dev"_s : u"file"_s,
                            domxml::escaped(diskPath), diskDev, diskBus)
                       .arg(fromIso ? 2 : 1);
    }
    if (fromIso)
        devices += u"<disk type='file' device='cdrom'><driver name='qemu' type='raw'/><source file='%1'/><target dev='%2' bus='sata'/><readonly/><boot order='1'/></disk>"_s
                       .arg(domxml::escaped(picked(iso)), cdDev);
    const QString net = picked(source), kind = net.section(u':', 0, 0), what = net.section(u':', 1);
    if (kind == u"network" || kind == u"bridge")
        devices += u"<interface type='%1'><source %1='%2'/><mac address='%3'/><model type='%4'/></interface>"_s.arg(kind, domxml::escaped(what), domxml::randomMac(), picked(model));
    else if (kind == u"user")
        devices += u"<interface type='user'><mac address='%1'/><model type='%2'/></interface>"_s.arg(domxml::randomMac(), picked(model));
    devices += u"<controller type='usb' model='qemu-xhci' ports='15'/>"
               "<serial type='pty'><target port='0'/></serial><console type='pty'><target type='serial' port='0'/></console>"
               "<channel type='unix'><target type='virtio' name='org.qemu.guest_agent.0'/></channel>"
               "<channel type='spicevmc'><target type='virtio' name='com.redhat.spice.0'/></channel>"
               "<input type='tablet' bus='usb'/>"
               "<graphics type='spice' autoport='yes'><listen type='address'/><image compression='off'/></graphics>"
               "<sound model='ich9'/><audio id='1' type='spice'/>"_s;
    devices += u"<video><model type='%1'/></video>"_s.arg(w ? u"qxl"_s : u"virtio"_s);
    devices += u"<redirdev bus='usb' type='spicevmc'/><redirdev bus='usb' type='spicevmc'/>"_s;
    if (tpm->isChecked()) devices += u"<tpm model='tpm-crb'><backend type='emulator' version='2.0'/></tpm>"_s;
    devices += u"<memballoon model='virtio'/><rng model='virtio'><backend model='random'>/dev/urandom</backend></rng>"_s;
    const QString hyperv = w ? u"<hyperv mode='custom'><relaxed state='on'/><vapic state='on'/><spinlocks state='on' retries='8191'/><vpindex state='on'/>"
                                "<runtime state='on'/><synic state='on'/><stimer state='on'/><frequencies state='on'/></hyperv>"_s
                             : QString();
    const QString uuid = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QString xml =
        u"<domain type='%1'><name>%2</name><uuid>%3</uuid>"
        "<metadata><libosinfo:libosinfo xmlns:libosinfo='http://libosinfo.org/xmlns/libvirt/domain/1.0'><libosinfo:os id='%4'/></libosinfo:libosinfo></metadata>"
        "<memory unit='MiB'>%5</memory><currentMemory unit='MiB'>%5</currentMemory><vcpu>%6</vcpu>"
        "<os%7><type arch='%8' machine='%9'>hvm</type>%10</os>"
        "<features><acpi/><apic/>%11%12</features>"
        "<cpu mode='host-passthrough' check='none' migratable='on'/>"
        "<clock offset='%13'><timer name='rtc' tickpolicy='catchup'/><timer name='pit' tickpolicy='delay'/><timer name='hpet' present='no'/>%14</clock>"
        "<pm><suspend-to-mem enabled='no'/><suspend-to-disk enabled='no'/></pm>"
        "<devices>%15</devices></domain>"_s.arg(kvm ? u"kvm"_s : u"qemu"_s, domxml::escaped(vmName), uuid, domxml::escaped(picked(os)))
            .arg(memory->value())
            .arg(cpus->value())
            .arg(efi ? u" firmware='efi'"_s : QString(), arch, picked(chipset),
                 efi ? u"<firmware><feature enabled='%1' name='secure-boot'/><feature enabled='%1' name='enrolled-keys'/></firmware>"_s.arg(secure ? u"yes"_s : u"no"_s)
                     : QString(),
                 secure ? u"<smm state='on'/>"_s : QString(), hyperv, w ? u"localtime"_s : u"utc"_s, w ? u"<timer name='hypervclock' present='yes'/>"_s : QString(), devices);
    if (const QString error = host->define(xml); !error.isEmpty()) {
        if (create->isChecked()) host->deleteVolume(diskPath);
        return warn(parent, wz.windowTitle(), error);
    }
    if (wz.startAfter()) host->control(uuid.toStdString(), LibvirtVms::Action::Start);
    if (opened) opened(uuid.toStdString());
}

void cloneVm(LibvirtVms* host, std::string uuid, QWidget* parent)
{
    const LibvirtVms::Vm* vm = host->vm(uuid);
    if (!vm) return;
    const QString was = QString::fromStdString(vm->name);
    const QString title = tr("Clone: %1").arg(was);
    if (vm->state == LibvirtVms::State::Running || vm->state == LibvirtVms::State::ShuttingDown)
        return warn(parent, title, tr("Shut %1 down or pause it first: its disks change while it runs.").arg(was));
    QString error;
    QDomDocument doc;
    if (!doc.setContent(host->domainXml(uuid, false, error))) return warn(parent, title, error);
    const std::set<QString> inPools = poolVolumes(host);
    std::vector<Disk> disks = disksOf(doc.documentElement());

    Window w(parent, title);
    int n = 0;
    while (taken(host, n ? u"%1-clone%2"_s.arg(was).arg(n) : was + u"-clone"_s)) ++n;
    QLineEdit* name = line(n ? u"%1-clone%2"_s.arg(was).arg(n) : was + u"-clone"_s);
    w.add(Window::Wide, tr("Name:"), name);
    std::vector<QCheckBox*> copies;
    for (const Disk& d : disks) {
        const bool pooled = inPools.count(d.path) > 0;
        QCheckBox* copy = check(tr("Clone %1 (%2)").arg(d.path, d.target), d.writable && pooled);
        copy->setEnabled(d.writable && pooled);
        copy->setToolTip(!d.writable ? tr("Read-only or shareable: both use it")
                         : !pooled   ? tr("Not in a storage pool: both use it, libvirt copies only pool volumes")
                                     : tr("Unticked: both use the same file"));
        w.add(Window::Wide, QString(), copy);
        copies.push_back(copy);
    }
    w.add(Window::Wide, QString(), new QLabel(tr("The clone gets new MAC addresses and a new UUID.")));
    if (!w.run()) return;
    const QString newName = name->text().trimmed();
    if (newName.isEmpty() || taken(host, newName)) return warn(parent, title, tr("Pick a name no other virtual machine has."));

    std::vector<std::pair<QString, QString>> sources;
    std::vector<size_t> cloned;
    for (size_t i = 0; i < disks.size(); ++i) {
        if (!copies[i]->isChecked()) continue;
        const QString suffix = QFileInfo(disks[i].path).suffix();
        const QString file = (sources.empty() ? newName : u"%1-%2"_s.arg(newName).arg(sources.size())) + (suffix.isEmpty() ? QString() : u'.' + suffix);
        sources.emplace_back(disks[i].path, file);
        cloned.push_back(i);
    }
    QDomElement root = doc.documentElement();
    domxml::setText(domxml::child(root, u"name"_s), newName);
    root.removeChild(root.firstChildElement(u"uuid"_s));
    for (QDomElement i = root.firstChildElement(u"devices"_s).firstChildElement(u"interface"_s); !i.isNull(); i = i.nextSiblingElement(u"interface"_s))
        domxml::child(i, u"mac"_s).setAttribute(u"address"_s, domxml::randomMac());
    QDomElement os = root.firstChildElement(u"os"_s);
    os.removeChild(os.firstChildElement(u"nvram"_s)); // a fresh one from its template
    for (QDomElement g = root.firstChildElement(u"devices"_s).firstChildElement(u"graphics"_s); !g.isNull(); g = g.nextSiblingElement(u"graphics"_s))
        if (g.hasAttribute(u"port"_s) && g.attribute(u"autoport"_s) != u"yes") { // the original's port is taken
            g.removeAttribute(u"port"_s);
            g.setAttribute(u"autoport"_s, u"yes"_s);
        }

    auto* progress = new QProgressDialog(QCoreApplication::translate("KvmActions", "Cloning %n disk(s)…", nullptr, int(sources.size())), QString(), 0, 0, parent);
    progress->setWindowTitle(title);
    progress->setWindowModality(Qt::WindowModal);
    progress->setMinimumDuration(0);
    progress->show();
    const QPointer<LibvirtVms> alive = host;
    const QPointer<QWidget> owner = parent;
    host->cloneVolumes(sources, [=](const QString& error, const QStringList& paths) mutable {
        progress->deleteLater();
        if (!alive) return;
        if (!error.isEmpty()) return warn(owner, title, error);
        for (size_t k = 0; k < cloned.size(); ++k) {
            QDomElement source = disks[cloned[k]].element.firstChildElement(u"source"_s);
            source.removeAttribute(u"dev"_s);
            source.setAttribute(u"file"_s, paths.value(int(k)));
            disks[cloned[k]].element.setAttribute(u"type"_s, u"file"_s);
        }
        if (const QString e = alive->define(doc.toString()); !e.isEmpty()) {
            for (const QString& p : paths) alive->deleteVolume(p);
            warn(owner, title, e);
        }
    });
}

void deleteVm(LibvirtVms* host, std::string uuid, QWidget* parent)
{
    const LibvirtVms::Vm* vm = host->vm(uuid);
    if (!vm) return;
    const QString name = QString::fromStdString(vm->name);
    const QString title = tr("Delete: %1").arg(name);
    const bool on = vm->state == LibvirtVms::State::Running || vm->state == LibvirtVms::State::Paused ||
                    vm->state == LibvirtVms::State::ShuttingDown || vm->state == LibvirtVms::State::Suspended;
    QString error;
    QDomDocument doc;
    if (!doc.setContent(host->domainXml(uuid, false, error))) return warn(parent, title, error);
    const std::set<QString> inPools = poolVolumes(host);
    const std::vector<Disk> disks = disksOf(doc.documentElement());
    std::map<QString, QStringList> users = diskUsers(host);

    Window w(parent, title);
    auto* question = new QLabel(on ? tr("Delete %1? It runs: it is forced off first, unsaved work in it is lost.").arg(name)
                                   : tr("Delete %1? Its definition, snapshots and saved state go.").arg(name));
    question->setWordWrap(true);
    w.add(Window::Wide, QString(), question);
    std::vector<QCheckBox*> deletes;
    for (const Disk& d : disks) {
        const bool pooled = inPools.count(d.path) > 0;
        QStringList& others = users[d.path];
        others.removeAll(name);
        QCheckBox* box = check(tr("Delete %1 (%2)").arg(d.path, d.target), d.writable && pooled && others.isEmpty());
        box->setEnabled(pooled);
        box->setToolTip(!pooled            ? tr("Not in a storage pool: kept")
                        : !others.isEmpty() ? tr("Also used by %1").arg(others.join(u", "_s))
                        : !d.writable      ? tr("Read-only or shareable: other VMs may use it")
                                           : QString());
        w.add(Window::Wide, QString(), box);
        deletes.push_back(box);
    }
    if (!w.run()) return;
    if (const QString e = host->undefine(uuid); !e.isEmpty()) return warn(parent, title, e);
    QStringList failed;
    for (size_t i = 0; i < disks.size(); ++i)
        if (deletes[i]->isChecked())
            if (const QString e = host->deleteVolume(disks[i].path); !e.isEmpty()) failed << u"%1: %2"_s.arg(disks[i].path, e);
    if (!failed.isEmpty()) warn(parent, title, tr("%1 is deleted, not all of its disks:\n%2").arg(name, failed.join(u'\n')));
}

} // namespace kvm
