#include "app/Proxmox.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>

#include <algorithm>
#include <tuple>

namespace proxmox {

static QString tr(const char* text) { return QCoreApplication::translate("Proxmox", text); }

bool isApiToken(const std::string& user) { return user.find('!') != std::string::npos; }

bool parseAddress(const QString& input, std::string& host, int& port)
{
    const QString text = input.trimmed();
    port = 8006;
    QString h = text;
    if (text.startsWith(QLatin1Char('['))) { // [v6]:port
        const qsizetype end = text.indexOf(QLatin1Char(']'));
        if (end < 0) return false;
        h = text.mid(1, end - 1);
        if (text.mid(end + 1).startsWith(QLatin1Char(':'))) port = text.mid(end + 2).toInt();
    } else if (text.count(QLatin1Char(':')) == 1) {
        h = text.section(QLatin1Char(':'), 0, 0);
        port = text.section(QLatin1Char(':'), 1).toInt();
    }
    host = h.trimmed().toStdString();
    return !host.empty() && port > 0 && port < 65536;
}

static QJsonValue data(const QByteArray& json, QString* error)
{
    QJsonParseError parse{};
    const QJsonDocument doc = QJsonDocument::fromJson(json, &parse);
    if (parse.error != QJsonParseError::NoError || !doc.isObject()) {
        if (error) *error = tr("Proxmox sent an answer that isn't JSON.");
        return {};
    }
    return doc.object().value(QLatin1String("data"));
}

std::optional<Resources> parseResources(const QByteArray& json, QString* error)
{
    const QJsonValue value = data(json, error);
    if (!value.isArray()) {
        if (error && error->isEmpty()) *error = tr("Proxmox sent no resource list.");
        return std::nullopt;
    }
    Resources r;
    for (const QJsonValue& item : value.toArray()) {
        const QJsonObject o = item.toObject();
        const QString type = o.value(QLatin1String("type")).toString();
        if (type == QLatin1String("node")) {
            r.nodes.push_back({o.value(QLatin1String("node")).toString().toStdString(),
                               o.value(QLatin1String("status")).toString() == QLatin1String("online"), o.value(QLatin1String("cpu")).toDouble(),
                               o.value(QLatin1String("maxcpu")).toInt(), o.value(QLatin1String("mem")).toInteger(),
                               o.value(QLatin1String("maxmem")).toInteger(), o.value(QLatin1String("uptime")).toInteger()});
        } else if (type == QLatin1String("qemu") || type == QLatin1String("lxc")) {
            Guest g;
            g.node = o.value(QLatin1String("node")).toString().toStdString();
            g.type = type.toStdString();
            g.vmid = o.value(QLatin1String("vmid")).toInt();
            g.name = o.value(QLatin1String("name")).toString().toStdString();
            g.status = o.value(QLatin1String("status")).toString().toStdString();
            g.cpu = o.value(QLatin1String("cpu")).toDouble();
            g.mem = o.value(QLatin1String("mem")).toInteger();
            g.maxmem = o.value(QLatin1String("maxmem")).toInteger();
            g.isTemplate = o.value(QLatin1String("template")).toInt() == 1;
            if (g.name.empty()) g.name = std::to_string(g.vmid);
            r.guests.push_back(std::move(g));
        }
    }
    std::sort(r.nodes.begin(), r.nodes.end(), [](const Node& a, const Node& b) { return a.name < b.name; });
    std::sort(r.guests.begin(), r.guests.end(), [](const Guest& a, const Guest& b) {
        return a.node != b.node ? a.node < b.node : a.vmid < b.vmid;
    });
    return r;
}

QByteArray spiceCa(const QByteArray& json)
{
    QString ca = data(json, nullptr).toObject().value(QLatin1String("ca")).toString();
    ca.replace(QLatin1String("\\n"), QLatin1String("\n"));
    return ca.toUtf8();
}

std::optional<rdc::Connection> spiceConnection(const QByteArray& json, const std::string& name, const std::string& caFile,
                                               QString* error)
{
    const QJsonObject o = data(json, error).toObject();
    const QString host = o.value(QLatin1String("host")).toString();
    if (host.isEmpty()) {
        if (error && error->isEmpty()) *error = tr("Proxmox sent no SPICE details.");
        return std::nullopt;
    }
    rdc::Connection c;
    c.protocol = rdc::Protocol::SPICE;
    c.name = name;
    c.host = host.toStdString(); // "pvespiceproxy:…", resolved by the proxy
    c.port = o.value(QLatin1String("port")).toInt();
    c.password = o.value(QLatin1String("password")).toString().toStdString(); // one-time ticket
    const QJsonValue tls = o.value(QLatin1String("tls-port"));
    if (const int port = tls.isString() ? tls.toString().toInt() : tls.toInt(); port > 0) c.options["tlsPort"] = std::to_string(port);
    if (const QString proxy = o.value(QLatin1String("proxy")).toString(); !proxy.isEmpty()) c.options["proxy"] = proxy.toStdString();
    if (const QString subject = o.value(QLatin1String("host-subject")).toString(); !subject.isEmpty())
        c.options["hostSubject"] = subject.toStdString();
    if (!caFile.empty() && !o.value(QLatin1String("ca")).toString().isEmpty()) c.options["caFile"] = caFile;
    return c;
}

std::optional<VncTicket> parseVncProxy(const QByteArray& json, QString* error)
{
    const QJsonObject o = data(json, error).toObject();
    VncTicket t;
    const QJsonValue port = o.value(QLatin1String("port")); // number or string
    t.port = port.isString() ? port.toString().toInt() : port.toInt();
    t.ticket = o.value(QLatin1String("ticket")).toString().toStdString();
    t.password = o.value(QLatin1String("password")).toString().toStdString();
    t.user = o.value(QLatin1String("user")).toString().toStdString();
    if (t.password.empty()) t.password = t.ticket;
    if (t.port <= 0 || t.ticket.empty()) {
        if (error && error->isEmpty()) *error = tr("Proxmox sent no VNC ticket.");
        return std::nullopt;
    }
    return t;
}

QByteArray termInput(const QByteArray& bytes) { return "0:" + QByteArray::number(bytes.size()) + ':' + bytes; }

QByteArray termResize(int cols, int rows) { return "1:" + QByteArray::number(cols) + ':' + QByteArray::number(rows) + ':'; }

bool usesSpice(const QByteArray& statusJson)
{
    const QJsonValue spice = data(statusJson, nullptr).toObject().value(QLatin1String("spice"));
    return spice.toBool() || spice.toInt() == 1;
}

QString errorText(const QByteArray& json)
{
    const QJsonObject o = QJsonDocument::fromJson(json).object();
    QString text = o.value(QLatin1String("message")).toString().trimmed();
    const QJsonObject errors = o.value(QLatin1String("errors")).toObject();
    for (auto it = errors.begin(); it != errors.end(); ++it)
        text += (text.isEmpty() ? QString() : QStringLiteral("; ")) + it.key() + QStringLiteral(": ") + it.value().toString().trimmed();
    return text;
}

QByteArray formBody(const QUrlQuery& query)
{
    return query.query(QUrl::FullyEncoded).replace(QLatin1Char('+'), QLatin1String("%2B")).replace(QLatin1Char(';'), QLatin1String("%3B")).toUtf8();
}

static QJsonObject config(const QByteArray& json) { return data(json, nullptr).toObject(); }

static int number(const QJsonObject& o, const char* key, int fallback) // numbers come as either
{
    const QJsonValue v = o.value(QLatin1String(key));
    return v.isUndefined() ? fallback : v.toVariant().toInt();
}

static QString cdDrive(const QJsonObject& c) // the first CD/DVD drive's key: ide2…
{
    static const QRegularExpression drive(QStringLiteral("^(ide|sata|scsi)(\\d+)$"));
    QString first;
    int rank = 1 << 30;
    for (auto it = c.begin(); it != c.end(); ++it)
        if (const auto m = drive.match(it.key()); m.hasMatch() && it.value().toString().contains(QLatin1String("media=cdrom")))
            if (const int r = QStringList{QStringLiteral("ide"), QStringLiteral("sata"), QStringLiteral("scsi")}.indexOf(m.captured(1)) * 100 +
                              m.captured(2).toInt();
                r < rank) {
                rank = r;
                first = it.key();
            }
    return first;
}

static QStringList bootOrder(const QString& boot) // "order=scsi0;ide2;net0"; empty for the legacy "cdn"
{
    for (const QString& part : boot.split(QLatin1Char(',')))
        if (part.startsWith(QLatin1String("order="))) return part.mid(6).split(QLatin1Char(';'), Qt::SkipEmptyParts);
    return {};
}

static QString legacyBoot(const QString& boot)
{
    if (boot.isEmpty()) return QStringLiteral("cdn"); // Proxmox's default
    for (const QString& part : boot.split(QLatin1Char(',')))
        if (!part.contains(QLatin1Char('=')) || part.startsWith(QLatin1String("legacy="))) return part.section(QLatin1Char('='), -1);
    return {};
}

std::optional<VmSettings> guestSettings(const QByteArray& json, bool container, const Node& node, QString* error)
{
    const QJsonObject c = config(json);
    if (c.isEmpty()) {
        if (error) *error = errorText(json).isEmpty() ? tr("Proxmox sent no configuration.") : errorText(json);
        return std::nullopt;
    }
    VmSettings s;
    s.container = container;
    s.maxCpus = node.maxcpu;
    s.maxMemoryMiB = int(node.maxmem >> 20);
    s.memoryMiB = c.value(QLatin1String("memory")).toVariant().toString().section(QLatin1Char(','), 0, 0).remove(QLatin1String("current=")).toInt();
    if (!s.memoryMiB) s.memoryMiB = 512; // Proxmox's default
    if (container) {
        s.cpus = number(c, "cores", node.maxcpu); // none: all of the node's
        s.swapMiB = number(c, "swap", 512);
        return s;
    }
    s.cpus = number(c, "sockets", 1) * number(c, "cores", 1);
    s.cpusFixed = c.contains(QLatin1String("vcpus")); // hot-plugged ones: the web UI's
    const QString cd = cdDrive(c);
    s.hasCd = !cd.isEmpty();
    if (s.hasCd) {
        const QString volume = c.value(cd).toString().section(QLatin1Char(','), 0, 0);
        s.iso = volume == QLatin1String("none") ? QString() : volume;
        const QString boot = c.value(QLatin1String("boot")).toString();
        const QStringList order = bootOrder(boot);
        s.cdFirst = order.isEmpty() ? legacyBoot(boot).startsWith(QLatin1Char('d')) : order.first() == cd;
    }
    return s;
}

QUrlQuery settingsChange(const QByteArray& json, const VmSettings& was, const VmSettings& now)
{
    const QJsonObject c = config(json);
    QUrlQuery q;
    auto set = [&q](const char* key, const QString& value) { q.addQueryItem(QLatin1String(key), value); };
    if (now.cpus != was.cpus) {
        const int sockets = now.container ? 1 : number(c, "sockets", 1);
        if (sockets > 1 && now.cpus % sockets) set("sockets", QStringLiteral("1"));
        set("cores", QString::number(now.cpus % sockets ? now.cpus : now.cpus / sockets));
    }
    if (now.memoryMiB != was.memoryMiB) set("memory", QString::number(now.memoryMiB));
    if (now.container && now.swapMiB != was.swapMiB) set("swap", QString::number(now.swapMiB));
    const QString cd = cdDrive(c);
    if (!now.container && !cd.isEmpty()) {
        if (now.iso != was.iso) set(cd.toLatin1().constData(), (now.iso.isEmpty() ? QStringLiteral("none") : now.iso) + QStringLiteral(",media=cdrom"));
        if (now.cdFirst != was.cdFirst) {
            const QString boot = c.value(QLatin1String("boot")).toString();
            QStringList order = bootOrder(boot);
            if (!order.isEmpty()) {
                order.removeAll(cd);
                if (now.cdFirst) order.prepend(cd);
                else order.append(cd);
                set("boot", QStringLiteral("order=") + order.join(QLatin1Char(';')));
            } else {
                QString legacy = legacyBoot(boot).remove(QLatin1Char('d'));
                set("boot", QStringLiteral("legacy=") + (now.cdFirst ? QLatin1Char('d') + legacy : legacy + QLatin1Char('d')));
            }
        }
    }
    if (!q.isEmpty()) set("digest", c.value(QLatin1String("digest")).toString()); // refused if it changed meanwhile
    return q;
}

QStringList pendingKeys(const QByteArray& json)
{
    QStringList keys;
    for (const QJsonValue& v : data(json, nullptr).toArray())
        if (const QJsonObject o = v.toObject(); o.contains(QLatin1String("pending")) || o.contains(QLatin1String("delete")))
            keys << o.value(QLatin1String("key")).toString();
    return keys;
}

static QStringList listed(const QByteArray& json, const char* key)
{
    QStringList out;
    for (const QJsonValue& v : data(json, nullptr).toArray()) out << v.toObject().value(QLatin1String(key)).toString();
    out.removeAll(QString());
    return out;
}

QStringList storageNames(const QByteArray& json) { return listed(json, "storage"); }

QStringList volumeIds(const QByteArray& json) { return listed(json, "volid"); }

std::vector<VmSnapshot> parseSnapshots(const QByteArray& json)
{
    std::vector<VmSnapshot> out;
    QString current;
    for (const QJsonValue& v : data(json, nullptr).toArray()) {
        const QJsonObject o = v.toObject();
        const QString name = o.value(QLatin1String("name")).toString();
        if (name == QLatin1String("current")) { // "You are here!": its parent is the current one
            current = o.value(QLatin1String("parent")).toString();
            continue;
        }
        out.push_back({name, o.value(QLatin1String("description")).toString().trimmed(),
                       QDateTime::fromSecsSinceEpoch(o.value(QLatin1String("snaptime")).toInteger()), o.value(QLatin1String("vmstate")).toInt() == 1});
    }
    for (VmSnapshot& s : out) s.current = s.name == current;
    std::stable_sort(out.begin(), out.end(), [](const VmSnapshot& a, const VmSnapshot& b) { return a.created < b.created; });
    return out;
}

bool taskEnded(const QByteArray& json, QString* error)
{
    const QJsonObject o = config(json);
    if (o.value(QLatin1String("status")).toString() != QLatin1String("stopped")) return false;
    const QString exit = o.value(QLatin1String("exitstatus")).toString();
    if (error && exit != QLatin1String("OK") && !exit.startsWith(QLatin1String("WARNINGS"))) *error = exit.isEmpty() ? tr("The task failed.") : exit;
    return true;
}

static QString text(const QJsonValue& v) { return v.isString() ? v.toString() : v.toVariant().toString(); }

std::vector<ConfigRow> configRows(const QByteArray& json, QString* digest)
{
    std::vector<ConfigRow> out;
    for (const QJsonValue& v : data(json, nullptr).toArray()) {
        const QJsonObject o = v.toObject();
        ConfigRow r;
        r.key = o.value(QLatin1String("key")).toString();
        if (r.key == QLatin1String("digest")) {
            if (digest) *digest = text(o.value(QLatin1String("value")));
            continue;
        }
        r.hasValue = o.contains(QLatin1String("value"));
        r.value = text(o.value(QLatin1String("value")));
        r.hasPending = o.contains(QLatin1String("pending"));
        r.pending = text(o.value(QLatin1String("pending")));
        r.deleting = o.value(QLatin1String("delete")).toVariant().toInt() > 0;
        if (!r.key.isEmpty()) out.push_back(r);
    }
    return out;
}

static std::pair<QString, int> numbered(const QString& key) // "scsi0": ("scsi", 0); "memory": ("memory", -1)
{
    static const QRegularExpression re(QStringLiteral("^([a-z_]+?)(\\d+)$"));
    const auto m = re.match(key);
    return m.hasMatch() ? std::pair{m.captured(1), m.captured(2).toInt()} : std::pair{key, -1};
}

std::vector<ConfigRow> pageRows(const std::vector<ConfigRow>& rows, bool container, bool options)
{
    static const QStringList vmHardware = {
        "memory", "balloon", "shares", "sockets", "cores", "cpu", "vcpus", "cpulimit", "cpuunits", "numa", "affinity", "bios", "vga", "machine", "scsihw",
        "ide", "sata", "scsi", "virtio", "efidisk", "tpmstate", "net", "usb", "hostpci", "serial", "parallel", "audio", "rng", "virtiofs", "unused"};
    static const QStringList ctHardware = {"memory", "swap", "cores", "cpulimit", "cpuunits", "rootfs", "mp", "net", "dev", "unused"};
    static const QStringList vmOptions = {"name", "onboot", "startup", "ostype", "boot", "tablet", "hotplug", "acpi", "kvm", "freeze", "localtime",
                                          "startdate", "smbios", "agent", "protection", "spice_enhancements", "vmstatestorage", "description"};
    static const QStringList ctOptions = {"hostname", "onboot", "startup", "ostype", "arch", "console", "tty", "cmode", "protection", "unprivileged",
                                          "features", "description"};
    static const QStringList hidden = {"parent", "template", "lock", "snaptime", "vmstate", "runningmachine", "runningcpu", "meta"};
    const QStringList& hardware = container ? ctHardware : vmHardware;
    const QStringList& order = options ? (container ? ctOptions : vmOptions) : hardware;
    std::vector<ConfigRow> out;
    for (const ConfigRow& r : rows)
        if (!hidden.contains(r.key) && hardware.contains(numbered(r.key).first) != options) out.push_back(r);
    static const QStringList vmUsual = {"name", "onboot", "startup", "ostype", "boot", "tablet", "hotplug", "acpi", "kvm", "freeze", "localtime",
                                        "agent", "protection", "description"};
    if (options)
        for (const QString& key : container ? ctOptions : vmUsual)
            if (std::none_of(out.begin(), out.end(), [&](const ConfigRow& r) { return r.key == key; }))
                out.push_back([&] {
                    ConfigRow r;
                    r.key = key;
                    return r;
                }());
    auto rank = [&](const ConfigRow& r) {
        const auto [prefix, n] = numbered(r.key);
        const qsizetype i = order.indexOf(prefix);
        return std::tuple{i < 0 ? order.size() : i, prefix, n};
    };
    std::stable_sort(out.begin(), out.end(), [&](const ConfigRow& a, const ConfigRow& b) { return rank(a) < rank(b); });
    return out;
}

bool isDisk(const ConfigRow& row)
{
    static const QRegularExpression drive(QStringLiteral("^((ide|sata|scsi|virtio|mp)\\d+|rootfs)$"));
    return drive.match(row.key).hasMatch() && !row.shown().contains(QLatin1String("media=cdrom"));
}

QString freeKey(const std::vector<ConfigRow>& rows, const QString& prefix, int count)
{
    for (int i = 0; i < count; ++i)
        if (const QString key = prefix + QString::number(i); std::none_of(rows.begin(), rows.end(), [&](const ConfigRow& r) { return r.key == key; }))
            return key;
    return {};
}

Props splitProps(const QString& text)
{
    Props out;
    for (const QString& item : text.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
        const qsizetype eq = item.indexOf(QLatin1Char('='));
        out.append(eq < 0 ? std::pair{QString(), item} : std::pair{item.left(eq), item.mid(eq + 1)});
    }
    return out;
}

QString joinProps(const Props& props)
{
    QStringList items;
    for (const auto& [name, value] : props) items << (name.isEmpty() ? value : name + QLatin1Char('=') + value);
    return items.join(QLatin1Char(','));
}

QString prop(const Props& props, const QString& name)
{
    for (const auto& [n, value] : props)
        if (n == name) return value;
    return {};
}

void setProp(Props& props, const QString& name, const QString& value)
{
    const auto it = std::find_if(props.begin(), props.end(), [&](const auto& p) { return p.first == name; });
    if (value.isEmpty()) {
        props.removeIf([&](const auto& p) { return p.first == name; });
    } else if (it != props.end()) {
        it->second = value;
    } else {
        props.append({name, value});
    }
}

QStringList bridgeNames(const QByteArray& json)
{
    QStringList out = listed(json, "iface");
    out.sort();
    return out;
}

std::vector<Storage> parseStorages(const QByteArray& json)
{
    std::vector<Storage> out;
    for (const QJsonValue& v : data(json, nullptr).toArray()) {
        const QJsonObject o = v.toObject();
        out.push_back({o.value(QLatin1String("storage")).toString(), o.value(QLatin1String("type")).toString(),
                       o.value(QLatin1String("avail")).toVariant().toLongLong()});
    }
    std::sort(out.begin(), out.end(), [](const Storage& a, const Storage& b) { return a.name < b.name; });
    return out;
}

QString newDisk(const Storage& storage, int gib, const QString& mountPath)
{
    static const QStringList files = {"dir", "nfs", "cifs", "glusterfs", "cephfs"}; // qcow2 there, for snapshots
    QString value = storage.name + QLatin1Char(':') + QString::number(gib);
    if (!mountPath.isEmpty()) return value + QStringLiteral(",mp=") + mountPath;
    if (files.contains(storage.type)) value += QStringLiteral(",format=qcow2");
    return value;
}

std::vector<HostDevice> usbDevices(const QByteArray& json)
{
    std::vector<HostDevice> out;
    for (const QJsonValue& v : data(json, nullptr).toArray()) {
        const QJsonObject o = v.toObject();
        const QString id = text(o.value(QLatin1String("vendid"))) + QLatin1Char(':') + text(o.value(QLatin1String("prodid")));
        if (o.value(QLatin1String("class")).toInt() == 9 || std::any_of(out.begin(), out.end(), [&](const HostDevice& d) { return d.id == id; })) continue;
        const QString name = (text(o.value(QLatin1String("manufacturer"))) + QLatin1Char(' ') + text(o.value(QLatin1String("product")))).trimmed();
        out.push_back({id, name.isEmpty() ? id : QStringLiteral("%1 (%2)").arg(name, id)});
    }
    return out;
}

std::vector<HostDevice> pciDevices(const QByteArray& json)
{
    std::vector<HostDevice> out;
    for (const QJsonValue& v : data(json, nullptr).toArray()) {
        const QJsonObject o = v.toObject();
        const QString id = o.value(QLatin1String("id")).toString(), name = o.value(QLatin1String("device_name")).toString();
        out.push_back({id, name.isEmpty() ? id : QStringLiteral("%1  %2").arg(id, name)});
    }
    std::sort(out.begin(), out.end(), [](const HostDevice& a, const HostDevice& b) { return a.id < b.id; });
    return out;
}

} // namespace proxmox
