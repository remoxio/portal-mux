#include "app/DomainXml.h"

#include <QCoreApplication>
#include <QRandomGenerator>
#include <QDomDocument>
#include <QHash>
#include <QTextStream>
#include <QXmlStreamReader>

#include <algorithm>
#include <cmath>
#include <vector>

using rdc::Connection;
using rdc::Protocol;
using namespace Qt::StringLiterals;

std::optional<Connection> connectionFromDomainXml(const QString& xml)
{
    QXmlStreamReader r(xml);
    Connection c;
    std::optional<Connection> display;
    int depth = 0;
    bool inGraphics = false, tcp = true;
    while (!r.atEnd()) {
        const QXmlStreamReader::TokenType token = r.readNext();
        if (token == QXmlStreamReader::EndElement) {
            if (inGraphics && depth == 3) {
                if (tcp && (c.port > 0 || c.number("tlsPort") > 0) && !display) display = c;
                inGraphics = false;
            }
            --depth;
            continue;
        }
        if (token != QXmlStreamReader::StartElement) continue;
        ++depth;
        const auto a = r.attributes();
        const QStringView name = r.name();
        if (depth == 2 && name == u"name") {
            c.name = r.readElementText().toStdString();
            --depth; // readElementText() consumed the end element
        } else if (depth == 2 && name == u"uuid") {
            c.id = "libvirt:" + r.readElementText().toStdString();
            --depth;
        } else if (depth == 3 && name == u"graphics") {
            const QStringView type = a.value(u"type");
            if (type != u"spice" && type != u"vnc") continue;
            inGraphics = true;
            tcp = true;
            c.protocol = type == u"spice" ? Protocol::SPICE : Protocol::VNC;
            c.port = std::max(0, a.value(u"port").toInt()); // -1: none (SPICE with only a TLS port)
            c.options.clear();
            if (const int tls = a.value(u"tlsPort").toInt(); tls > 0 && c.protocol == Protocol::SPICE)
                c.options["tlsPort"] = std::to_string(tls); // shortcut: no CA or subject set, spice TLS untested
            c.password = a.value(u"passwd").toString().toStdString(); // only with VIR_DOMAIN_XML_SECURE
            c.host = a.value(u"listen").toString().toStdString();
        } else if (inGraphics && depth == 4 && name == u"listen") {
            const QStringView type = a.value(u"type");
            if (type == u"socket" || type == u"none") tcp = false;
            if (a.hasAttribute(u"address")) c.host = a.value(u"address").toString().toStdString();
        }
    }
    if (!display || r.hasError()) return std::nullopt;
    const std::string& host = display->host;
    if (host.empty() || host == "0.0.0.0" || host == "::") display->host = "127.0.0.1"; // any address: reach it here
    display->name = c.name;
    display->id = c.id;
    return display;
}

namespace domxml {

namespace {

QString tr(const char* text) { return QCoreApplication::translate("DomainXml", text); }

QString attr(const QDomElement& e, const char* path, const char* name)
{
    QDomElement at = e;
    for (const QString& step : QString::fromLatin1(path).split(u'/', Qt::SkipEmptyParts)) at = at.firstChildElement(step);
    return at.attribute(QLatin1String(name));
}

QString capitalized(QString s)
{
    if (!s.isEmpty()) s[0] = s[0].toUpper();
    return s;
}

QString kib(long long n)
{
    const double gib = double(n) / (1024 * 1024);
    return gib >= 1 ? QStringLiteral("%1 GiB").arg(gib, 0, 'f', gib == std::floor(gib) ? 0 : 2) : QStringLiteral("%1 MiB").arg(n / 1024);
}

long long kibOf(const QDomElement& e) // a <memory unit=…> in KiB
{
    static const QHash<QString, long long> units = {{"b", 1}, {"bytes", 1}, {"k", 1024}, {"kib", 1024}, {"kb", 1000}, {"m", 1 << 20}, {"mib", 1 << 20},
                                                    {"mb", 1000000}, {"g", 1LL << 30}, {"gib", 1LL << 30}, {"gb", 1000000000}, {"t", 1LL << 40}, {"tib", 1LL << 40}};
    const long long unit = units.value(e.attribute(u"unit"_s, u"KiB"_s).toLower(), 1024);
    return (long long)(e.text().toDouble() * double(unit) / 1024);
}

// a disk's or a controller's bus as virt-manager writes it
const QHash<QString, QString>& buses()
{
    static const QHash<QString, QString> names = {{"virtio", "VirtIO"}, {"sata", "SATA"}, {"scsi", "SCSI"}, {"ide", "IDE"}, {"usb", "USB"},
                                                  {"fdc", "Floppy"},   {"xen", "Xen"},   {"sd", "SD"},     {"virtio-serial", "VirtIO Serial"},
                                                  {"ccid", "CCID"},    {"pci", "PCI"},   {"xenbus", "Xen"}};
    return names;
}

QString channelName(const QString& target)
{
    static const QHash<QString, QString> names = {{"org.qemu.guest_agent.0", "qemu-ga"}, {"com.redhat.spice.0", "spice"},
                                                  {"org.spice-space.webdav.0", "spice-webdav"}, {"org.libguestfs.channel.0", "libguestfs"}};
    return names.value(target, target);
}

QString source(const QDomElement& disk)
{
    const QDomElement s = disk.firstChildElement(u"source"_s);
    if (s.isNull()) return {};
    if (s.hasAttribute(u"pool"_s)) return s.attribute(u"pool"_s) + u'/' + s.attribute(u"volume"_s);
    for (const char* a : {"file", "dev", "dir", "name"})
        if (s.hasAttribute(QLatin1String(a))) return s.attribute(QLatin1String(a));
    return {};
}

QString graphicsValue(const QDomElement& g)
{
    QStringList parts = {g.attribute(u"type"_s) == u"vnc" ? u"VNC"_s : capitalized(g.attribute(u"type"_s))};
    const QDomElement listen = g.firstChildElement(u"listen"_s);
    const QString type = listen.attribute(u"type"_s, u"address"_s);
    if (type == u"none") parts << tr("no network: a local console only");
    else if (type == u"socket") parts << tr("listening on a socket");
    else if (type == u"address" || type == u"network") parts << tr("listening on %1").arg(listen.attribute(u"address"_s, g.attribute(u"listen"_s, u"127.0.0.1"_s)));
    if (type != u"none" && type != u"socket") {
        const bool autoport = g.attribute(u"autoport"_s) == u"yes" || g.attribute(u"port"_s) == u"-1";
        if (!autoport) parts << tr("port %1").arg(g.attribute(u"port"_s));
        else parts << tr("port automatic");
    }
    if (g.hasAttribute(u"passwd"_s)) parts << tr("password");
    if (attr(g, "gl", "enable") == u"yes") parts << u"OpenGL"_s;
    return parts.join(u", "_s);
}

int rankOf(const QString& tag)
{
    static const QStringList order = {"disk", "interface", "input", "graphics", "sound", "serial", "parallel", "console", "channel", "hostdev",
                                      "redirdev", "video", "watchdog", "controller", "filesystem", "smartcard", "tpm", "rng", "panic", "vsock"};
    const int i = order.indexOf(tag);
    return i < 0 ? int(order.size()) : i;
}

} // namespace

QString busName(const QString& bus) { return buses().value(bus, bus.toUpper()); }

QDomElement device(const QDomElement& domain, int index)
{
    QDomElement d = domain.firstChildElement(u"devices"_s).firstChildElement();
    for (int i = 0; i < index && !d.isNull(); ++i) d = d.nextSiblingElement();
    return d;
}

QDomElement child(QDomElement parent, const QString& name)
{
    QDomElement c = parent.firstChildElement(name);
    if (c.isNull()) c = parent.appendChild(parent.ownerDocument().createElement(name)).toElement();
    return c;
}

void setText(QDomElement e, const QString& text)
{
    while (e.hasChildNodes()) e.removeChild(e.firstChild());
    e.appendChild(e.ownerDocument().createTextNode(text));
}

void removeAll(QDomElement parent, const QString& name)
{
    while (!parent.firstChildElement(name).isNull()) parent.removeChild(parent.firstChildElement(name));
}

QString randomMac()
{
    const quint32 r = QRandomGenerator::global()->generate();
    return QStringLiteral("52:54:00:%1:%2:%3").arg(r & 0xff, 2, 16, QLatin1Char('0')).arg((r >> 8) & 0xff, 2, 16, QLatin1Char('0')).arg((r >> 16) & 0xff, 2, 16, QLatin1Char('0'));
}

QString escaped(const QString& text) { return text.toHtmlEscaped().replace(QLatin1Char('\''), QStringLiteral("&apos;")); }

QString elementXml(const QDomElement& e)
{
    QString out;
    QTextStream stream(&out);
    e.save(stream, 2);
    return out;
}

QString nextTarget(const QDomElement& domain, const QString& bus)
{
    const QString prefix = bus == u"virtio" ? u"vd"_s : bus == u"ide" ? u"hd"_s : bus == u"fdc" ? u"fd"_s : u"sd"_s;
    QStringList used;
    for (QDomElement d = domain.firstChildElement(u"devices"_s).firstChildElement(u"disk"_s); !d.isNull(); d = d.nextSiblingElement(u"disk"_s))
        used << attr(d, "target", "dev");
    for (int i = 0;; ++i) {
        const QString letters = i < 26 ? QString(QChar(u'a' + i)) : QString(QChar(u'a' + i / 26 - 1)) + QChar(u'a' + i % 26);
        if (!used.contains(prefix + letters)) return prefix + letters;
    }
}

std::vector<Row> hardware(const QDomElement& domain, bool runtime)
{
    std::vector<Row> rows;
    const QDomElement vcpu = domain.firstChildElement(u"vcpu"_s);
    const QDomElement cpu = domain.firstChildElement(u"cpu"_s), topology = cpu.firstChildElement(u"topology"_s);
    Row processors{u"cpu"_s, tr("Processors"), vcpu.attribute(u"current"_s, vcpu.text()), {}, u"cpu"_s};
    if (vcpu.hasAttribute(u"current"_s)) processors.value += tr(" of %1").arg(vcpu.text());
    if (!topology.isNull())
        processors.value += tr(" (%1 sockets, %2 cores, %3 threads)").arg(topology.attribute(u"sockets"_s, u"1"_s), topology.attribute(u"cores"_s, u"1"_s),
                                                                         topology.attribute(u"threads"_s, u"1"_s));
    processors.same = processors.value; // its model: expanded while it runs
    const QString mode = cpu.attribute(u"mode"_s);
    if (!runtime && (mode == u"host-passthrough" || mode == u"host-model")) processors.value += u", "_s + mode;
    else if (!runtime && !cpu.firstChildElement(u"model"_s).text().isEmpty()) processors.value += u", "_s + cpu.firstChildElement(u"model"_s).text();
    const long long memory = kibOf(domain.firstChildElement(u"memory"_s));
    const QDomElement current = domain.firstChildElement(u"currentMemory"_s);
    Row ram{u"memory"_s, tr("Memory"), kib(current.isNull() ? memory : kibOf(current)), {}, u"memory-stick"_s};
    if (!current.isNull() && kibOf(current) != memory) ram.value += tr(", at most %1").arg(kib(memory));
    if (!domain.firstChildElement(u"memoryBacking"_s).firstChildElement(u"source"_s).isNull()) ram.value += tr(", shared");
    rows.push_back(ram);
    rows.push_back(processors);

    std::vector<Row> devices;
    QHash<QString, int> perBus, perTag;
    int index = -1;
    const QDomElement firstSerial = domain.firstChildElement(u"devices"_s).firstChildElement(u"serial"_s);
    for (QDomElement d = domain.firstChildElement(u"devices"_s).firstChildElement(); !d.isNull(); d = d.nextSiblingElement()) {
        ++index;
        const QString tag = d.tagName(), type = d.attribute(u"type"_s), model = d.attribute(u"model"_s, attr(d, "model", "type"));
        Row r;
        r.tag = tag;
        r.index = index;
        r.id = tag + u':' + QString::number(perTag[tag]++);
        if (tag == u"emulator" || tag == u"memballoon") continue;
        if (tag == u"disk") {
            const QString bus = attr(d, "target", "bus"), dev = d.attribute(u"device"_s, u"disk"_s);
            const int n = ++perBus[dev == u"floppy" ? u"fdc"_s : bus];
            r.id = u"disk:"_s + attr(d, "target", "dev");
            r.title = dev == u"floppy" ? tr("Floppy %1").arg(n) : dev == u"cdrom" ? tr("%1 CDROM %2").arg(busName(bus)).arg(n)
                                                                               : tr("%1 Disk %2").arg(busName(bus)).arg(n);
            r.icon = dev == u"cdrom" ? u"disc"_s : dev == u"floppy" ? u"save"_s : u"hard-drive"_s;
            const QString from = source(d), format = attr(d, "driver", "type");
            r.value = from.isEmpty() ? tr("Empty") : format.isEmpty() || dev == u"cdrom" ? from : u"%1 (%2)"_s.arg(from, format);
        } else if (tag == u"interface") {
            const QString mac = attr(d, "mac", "address");
            r.id = u"interface:"_s + mac;
            r.title = tr("NIC %1").arg(mac.right(9));
            r.icon = u"network"_s;
            const QString net = attr(d, "source", "network"), bridge = attr(d, "source", "bridge"), dev = attr(d, "source", "dev");
            r.value = type == u"network" ? tr("Virtual network '%1'").arg(net)
                      : type == u"bridge" ? tr("Bridge %1").arg(bridge)
                      : type == u"direct" ? tr("Macvtap %1: %2").arg(dev, attr(d, "source", "mode"))
                      : type == u"user"   ? tr("Usermode networking")
                                          : capitalized(type);
            if (!model.isEmpty()) r.value += u", "_s + model;
            if (attr(d, "link", "state") == u"down") r.value += tr(", disconnected");
        } else if (tag == u"input") {
            r.title = type == u"tablet" ? tr("Tablet") : type == u"mouse" ? tr("Mouse") : type == u"keyboard" ? tr("Keyboard") : tr("Input");
            r.icon = type == u"keyboard" ? u"keyboard"_s : u"mouse"_s;
            const QString bus = d.attribute(u"bus"_s);
            r.value = bus == u"ps2" ? u"PS/2"_s : busName(bus);
        } else if (tag == u"graphics") {
            r.title = tr("Display %1").arg(type == u"vnc" ? u"VNC"_s : capitalized(type));
            r.icon = u"monitor"_s;
            r.value = graphicsValue(d);
        } else if (tag == u"sound") {
            r.title = tr("Sound %1").arg(model);
            r.icon = u"volume-2"_s;
            r.value = model;
        } else if (tag == u"serial" || tag == u"parallel" || tag == u"console" || tag == u"channel") {
            const int port = attr(d, "target", "port").toInt() + 1;
            if (tag == u"console" && !firstSerial.isNull() && attr(d, "target", "type") == u"serial" && port == 1) continue; // the first serial port's
            const QString name = channelName(attr(d, "target", "name"));
            r.title = tag == u"serial" ? tr("Serial %1").arg(port) : tag == u"parallel" ? tr("Parallel %1").arg(port)
                      : tag == u"console" ? tr("Console %1").arg(port)
                      : name.isEmpty() || type == u"qemu-vdagent" ? tr("Channel %1").arg(type) : tr("Channel (%1)").arg(name);
            r.icon = u"terminal"_s;
            r.value = type == u"pty" ? tr("Pseudo TTY") : type;
            if (tag == u"channel" && type == u"unix") r.same = r.value; // libvirt makes its path up at start
            if (const QString path = attr(d, "source", "path"); !path.isEmpty() && type != u"pty") r.value += u' ' + path;
            if (const QString host = attr(d, "source", "host"); !host.isEmpty()) r.value += u" %1:%2"_s.arg(host, attr(d, "source", "service"));
            if (tag != u"channel" && !attr(d, "target", "type").isEmpty()) r.value += u", "_s + attr(d, "target", "type");
        } else if (tag == u"hostdev") {
            const QDomElement src = d.firstChildElement(u"source"_s);
            const QString vendor = attr(src, "vendor", "id").mid(2), product = attr(src, "product", "id").mid(2);
            const QDomElement address = src.firstChildElement(u"address"_s);
            auto hex = [&](const char* name, int width) { return u"%1"_s.arg(address.attribute(QLatin1String(name)).toInt(nullptr, 16), width, 16, u'0'); };
            const QString key = type == u"pci" ? u"%1:%2:%3.%4"_s.arg(hex("domain", 4), hex("bus", 2), hex("slot", 2)).arg(address.attribute(u"function"_s).toInt(nullptr, 16))
                                : !vendor.isEmpty() ? u"%1:%2"_s.arg(vendor, product)
                                                    : u"%1:%2"_s.arg(hex("bus", 3), hex("device", 3));
            r.id = u"hostdev:"_s + key;
            r.title = (type == u"pci" ? u"PCI %1"_s : u"USB %1"_s).arg(key);
            r.icon = type == u"pci" ? u"circuit-board"_s : u"usb"_s;
            r.value = key;
        } else if (tag == u"redirdev") {
            r.title = tr("%1 Redirector %2").arg(busName(d.attribute(u"bus"_s))).arg(perTag[tag]);
            r.icon = u"usb"_s;
            r.value = type == u"spicevmc" ? tr("SPICE channel") : u"%1 %2:%3"_s.arg(type, attr(d, "source", "host"), attr(d, "source", "service"));
        } else if (tag == u"video") {
            r.title = tr("Video %1").arg(model == u"qxl" ? u"QXL"_s : model == u"vga" ? u"VGA"_s : capitalized(model));
            r.icon = u"monitor"_s;
            r.value = model;
            if (attr(d, "model/acceleration", "accel3d") == u"yes") r.value += tr(", 3D acceleration");
        } else if (tag == u"watchdog") {
            r.title = tr("Watchdog");
            r.icon = u"shield-alert"_s;
            r.value = d.attribute(u"model"_s) + u", "_s + d.attribute(u"action"_s, u"reset"_s);
        } else if (tag == u"controller") {
            if (QStringList{"pcie-root-port", "dmi-to-pci-bridge", "pci-bridge", "ich9-uhci1", "ich9-uhci2", "ich9-uhci3", "pcie-to-pci-bridge"}.contains(model)) continue;
            const QString name = type == u"pci" && model == u"pcie-root" ? u"PCIe"_s : busName(type);
            r.id = u"controller:%1:%2"_s.arg(type, d.attribute(u"index"_s));
            r.title = tr("Controller %1 %2").arg(name, d.attribute(u"index"_s, u"0"_s));
            r.icon = u"cable"_s;
            r.value = model.isEmpty() ? tr("Hypervisor default") : model;
        } else if (tag == u"filesystem") {
            const QString target = attr(d, "target", "dir");
            r.id = u"filesystem:"_s + target;
            r.title = tr("Filesystem %1").arg(target.left(8));
            r.icon = u"folder"_s;
            r.value = u"%1 → %2"_s.arg(source(d), target);
            if (const QString driver = attr(d, "driver", "type"); !driver.isEmpty()) r.value += u" (%1)"_s.arg(driver);
        } else if (tag == u"smartcard") {
            r.title = tr("Smartcard");
            r.icon = u"credit-card"_s;
            r.value = d.attribute(u"mode"_s);
        } else if (tag == u"tpm") {
            const QString version = attr(d, "backend", "version");
            const QString path = attr(d, "backend/device", "path");
            r.title = path.isEmpty() ? tr("TPM v%1").arg(version.isEmpty() ? u"2.0"_s : version) : tr("TPM %1").arg(path);
            r.icon = u"shield-check"_s;
            r.value = d.attribute(u"model"_s) + u", "_s + attr(d, "backend", "type");
        } else if (tag == u"rng") {
            const QString backend = d.firstChildElement(u"backend"_s).text();
            r.title = backend.isEmpty() ? tr("RNG") : tr("RNG %1").arg(backend);
            r.icon = u"dices"_s;
            r.value = d.attribute(u"model"_s) + u", "_s + attr(d, "backend", "model");
        } else if (tag == u"panic") {
            r.title = tr("Panic Notifier");
            r.icon = u"siren"_s;
            r.value = d.attribute(u"model"_s);
        } else if (tag == u"vsock") {
            r.title = tr("VirtIO VSOCK");
            r.icon = u"plug"_s;
            r.value = attr(d, "cid", "auto") == u"yes" ? tr("CID automatic") : tr("CID %1").arg(attr(d, "cid", "address"));
        } else {
            r.title = capitalized(tag);
            r.icon = u"plug"_s;
            r.value = model.isEmpty() ? type : model;
        }
        if (r.same.isEmpty()) r.same = r.value;
        devices.push_back(std::move(r));
    }
    std::stable_sort(devices.begin(), devices.end(), [](const Row& a, const Row& b) { return rankOf(a.tag) < rankOf(b.tag); });
    rows.insert(rows.end(), devices.begin(), devices.end());
    for (Row& r : rows)
        if (r.same.isEmpty()) r.same = r.value;
    return rows;
}

std::vector<QDomElement> bootDevices(const QDomElement& domain)
{
    std::vector<QDomElement> devices;
    for (QDomElement d = domain.firstChildElement(u"devices"_s).firstChildElement(); !d.isNull(); d = d.nextSiblingElement())
        if (!d.firstChildElement(u"boot"_s).isNull()) devices.push_back(d);
    std::stable_sort(devices.begin(), devices.end(), [](const QDomElement& a, const QDomElement& b) {
        return a.firstChildElement(u"boot"_s).attribute(u"order"_s).toInt() < b.firstChildElement(u"boot"_s).attribute(u"order"_s).toInt();
    });
    return devices;
}

void setBootOrder(QDomElement domain, const std::vector<QDomElement>& devices)
{
    QDomElement os = domain.firstChildElement(u"os"_s);
    while (!os.firstChildElement(u"boot"_s).isNull()) os.removeChild(os.firstChildElement(u"boot"_s));
    for (QDomElement d = domain.firstChildElement(u"devices"_s).firstChildElement(); !d.isNull(); d = d.nextSiblingElement())
        d.removeChild(d.firstChildElement(u"boot"_s));
    int order = 0;
    for (QDomElement d : devices) {
        QDomElement boot = domain.ownerDocument().createElement(u"boot"_s);
        boot.setAttribute(u"order"_s, ++order);
        const QDomElement before = d.firstChildElement(u"address"_s); // libvirt writes <boot> before its <address>
        if (before.isNull()) d.appendChild(boot);
        else d.insertBefore(boot, before);
    }
}

QString firmware(const QDomElement& domain)
{
    const QDomElement os = domain.firstChildElement(u"os"_s);
    QString loader = os.firstChildElement(u"loader"_s).text();
    const bool efi = os.attribute(u"firmware"_s) == u"efi" || loader.contains(u"OVMF"_s, Qt::CaseInsensitive) || loader.contains(u"edk2"_s);
    if (!efi) return loader.isEmpty() ? u"BIOS"_s : loader;
    bool secure = os.firstChildElement(u"loader"_s).attribute(u"secure"_s) == u"yes" || loader.contains(u".secboot"_s);
    for (QDomElement f = os.firstChildElement(u"firmware"_s).firstChildElement(u"feature"_s); !f.isNull(); f = f.nextSiblingElement(u"feature"_s))
        if (f.attribute(u"name"_s) == u"secure-boot") secure = f.attribute(u"enabled"_s) == u"yes";
    return secure ? tr("UEFI with Secure Boot") : u"UEFI"_s;
}

std::vector<Row> options(const QDomElement& domain)
{
    const QDomElement os = domain.firstChildElement(u"os"_s);
    std::vector<Row> rows;
    auto add = [&rows](const char* id, const QString& title, const QString& value, const char* icon) {
        rows.push_back(Row{QLatin1String(id), title, value, value, QLatin1String(icon)});
    };
    add("name", tr("Name"), domain.firstChildElement(u"name"_s).text(), "tag");
    add("title", tr("Title"), domain.firstChildElement(u"title"_s).text(), "type");
    add("description", tr("Description"), domain.firstChildElement(u"description"_s).text().section(u'\n', 0, 0), "notebook-text");
    add("autostart", tr("Start at host boot"), {}, "power");
    QStringList boot;
    QHash<int, QString> titles;
    for (const Row& r : hardware(domain, false))
        if (r.index >= 0) titles[r.index] = r.title;
    for (const QDomElement& b : bootDevices(domain)) {
        int i = 0;
        for (QDomElement d = domain.firstChildElement(u"devices"_s).firstChildElement(); !d.isNull() && d != b; d = d.nextSiblingElement()) ++i;
        boot << titles.value(i);
    }
    static const QHash<QString, QString> legacy = {{"hd", "Hard disk"}, {"cdrom", "CD-ROM"}, {"network", "Network (PXE)"}, {"fd", "Floppy"}};
    for (QDomElement b = os.firstChildElement(u"boot"_s); !b.isNull(); b = b.nextSiblingElement(u"boot"_s))
        boot << tr(legacy.value(b.attribute(u"dev"_s), b.attribute(u"dev"_s)).toUtf8().constData());
    add("boot", tr("Boot order"), boot.isEmpty() ? tr("Hard disk") : boot.join(u", "_s), "list-ordered");
    add("bootmenu", tr("Boot menu"), attr(os, "bootmenu", "enable") == u"yes" ? tr("Yes") : tr("No"), "list");
    add("firmware", tr("Firmware"), firmware(domain), "microchip");
    const QString machine = attr(os, "type", "machine");
    add("machine", tr("Chipset"), machine.contains(u"q35"_s) ? u"Q35 (%1)"_s.arg(machine) : machine.contains(u"i440fx"_s) || machine == u"pc" ? u"i440FX (%1)"_s.arg(machine) : machine, "server");
    QString osId;
    for (QDomElement m = domain.firstChildElement(u"metadata"_s).firstChildElement(); !m.isNull(); m = m.nextSiblingElement())
        if (m.localName() == u"libosinfo" || m.tagName().endsWith(u":libosinfo"_s)) osId = m.firstChildElement().attribute(u"id"_s);
    add("os", tr("Operating system"), osId, "app-window");
    QStringList features;
    for (QDomElement f = domain.firstChildElement(u"features"_s).firstChildElement(); !f.isNull(); f = f.nextSiblingElement()) {
        const QString state = f.attribute(u"state"_s);
        if (f.tagName() == u"kvm") features << (attr(f, "hidden", "state") == u"on" ? tr("KVM hidden") : u"KVM"_s);
        else if (f.tagName() == u"hyperv") features << u"Hyper-V"_s;
        else features << (state == u"off" ? tr("%1 off").arg(f.tagName().toUpper()) : f.tagName().toUpper());
    }
    add("features", tr("Hypervisor features"), features.join(u", "_s), "settings-2");
    const QString offset = attr(domain, "clock", "offset");
    add("clock", tr("Clock"), offset == u"localtime" ? tr("Local time") : offset == u"utc" ? u"UTC"_s : offset, "clock");
    auto then = [&domain](const char16_t* name, const char* fallback) {
        static const QHash<QString, const char*> texts = {{u"destroy"_s, "Stop it"}, {u"restart"_s, "Restart it"}, {u"preserve"_s, "Keep it as it is"},
                                                          {u"rename-restart"_s, "Rename it and start a new one"},
                                                          {u"coredump-destroy"_s, "Dump its core, then stop it"},
                                                          {u"coredump-restart"_s, "Dump its core, then restart it"}};
        const QString v = domain.firstChildElement(QString::fromUtf16(name)).text();
        const char* text = texts.value(v.isEmpty() ? QLatin1String(fallback) : v);
        return text ? tr(text) : v;
    };
    add("on_poweroff", tr("On power off"), then(u"on_poweroff", "destroy"), "power-off");
    add("on_reboot", tr("On reboot"), then(u"on_reboot", "restart"), "rotate-cw");
    add("on_crash", tr("On crash"), then(u"on_crash", "destroy"), "triangle-alert");
    add("kernel", tr("Direct kernel boot"), os.firstChildElement(u"kernel"_s).text(), "terminal");
    return rows;
}

} // namespace domxml

VmSnapshot snapshotFromXml(const QString& xml)
{
    QDomDocument doc;
    if (!doc.setContent(xml)) return {};
    const QDomElement root = doc.documentElement();
    VmSnapshot s;
    s.name = root.firstChildElement(u"name"_s).text();
    s.description = root.firstChildElement(u"description"_s).text();
    s.created = QDateTime::fromSecsSinceEpoch(root.firstChildElement(u"creationTime"_s).text().toLongLong());
    const QString state = root.firstChildElement(u"state"_s).text();
    s.memory = state != u"shutoff" && state != u"disk-snapshot" && root.firstChildElement(u"memory"_s).attribute(u"snapshot"_s) != u"no";
    return s;
}
