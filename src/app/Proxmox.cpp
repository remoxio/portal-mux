#include "app/Proxmox.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>

#include <algorithm>
#include <cmath>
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
            g.lock = o.value(QLatin1String("lock")).toString().toStdString();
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

void addItem(QUrlQuery& query, const QString& key, const QString& value) { query.addQueryItem(key, QString(value).replace(QLatin1Char('%'), QStringLiteral("%25"))); }

QByteArray formBody(const QUrlQuery& query)
{
    return query.query(QUrl::FullyEncoded).replace(QLatin1Char('+'), QLatin1String("%2B")).replace(QLatin1Char(';'), QLatin1String("%3B")).toUtf8();
}

static QJsonObject config(const QByteArray& json) { return data(json, nullptr).toObject(); }

static QStringList listed(const QByteArray& json, const char* key)
{
    QStringList out;
    for (const QJsonValue& v : data(json, nullptr).toArray()) out << v.toObject().value(QLatin1String(key)).toString();
    out.removeAll(QString());
    return out;
}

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

QString pageOf(const QString& key, bool container)
{
    static const QStringList hidden = {"parent", "template", "lock", "snaptime", "vmstate", "runningmachine", "runningcpu", "meta", "digest"};
    static const QStringList vmHardware = {"memory", "balloon", "shares", "sockets", "cores", "cpu", "vcpus", "cpulimit", "cpuunits", "numa", "affinity",
                                           "bios", "vga", "machine", "scsihw", "ide", "sata", "scsi", "virtio", "efidisk", "tpmstate", "net", "usb",
                                           "hostpci", "serial", "parallel", "audio", "rng", "virtiofs", "unused"};
    static const QStringList vmCloud = {"ciuser", "cipassword", "searchdomain", "nameserver", "sshkeys", "ciupgrade", "ipconfig", "citype", "cicustom"};
    static const QStringList ctResources = {"memory", "swap", "cores", "cpulimit", "cpuunits", "rootfs", "mp", "dev", "unused"};
    static const QStringList ctDns = {"hostname", "searchdomain", "nameserver"};
    if (hidden.contains(key)) return {};
    const QString prefix = numbered(key).first;
    if (container)
        return ctResources.contains(prefix) ? QStringLiteral("resources") : prefix == QLatin1String("net") ? QStringLiteral("network")
               : ctDns.contains(key)                                                                       ? QStringLiteral("dns")
                                                                                                           : QStringLiteral("options");
    return vmHardware.contains(prefix) ? QStringLiteral("hardware") : vmCloud.contains(prefix) ? QStringLiteral("cloudinit") : QStringLiteral("options");
}

std::vector<Item> pageItems(const std::vector<ConfigRow>& rows, bool container, const QString& page)
{
    // shown even when not set, in the web UI's order; a group is one row for several keys
    static const std::vector<Item> vmHardware = {{"memory", {"memory", "balloon", "shares"}},
                                                 {"processors", {"sockets", "cores", "cpu", "vcpus", "cpulimit", "cpuunits", "numa", "affinity"}},
                                                 {"bios", {"bios"}}, {"vga", {"vga"}}, {"machine", {"machine"}}, {"scsihw", {"scsihw"}}};
    static const std::vector<Item> ctResources = {{"memory", {"memory"}}, {"swap", {"swap"}}, {"cores", {"cores", "cpulimit", "cpuunits"}}, {"rootfs", {"rootfs"}}};
    static const std::vector<Item> ctDns = {{"hostname", {"hostname"}}, {"searchdomain", {"searchdomain"}}, {"nameserver", {"nameserver"}}};
    static const std::vector<Item> vmCloud = {{"ciuser", {"ciuser"}},           {"cipassword", {"cipassword"}}, {"searchdomain", {"searchdomain"}},
                                              {"nameserver", {"nameserver"}}, {"sshkeys", {"sshkeys"}},       {"ciupgrade", {"ciupgrade"}}};
    static const QStringList vmOptions = {"name", "onboot", "startup", "ostype", "boot", "tablet", "hotplug", "acpi", "kvm", "freeze", "localtime",
                                          "startdate", "smbios1", "agent", "protection", "spice_enhancements", "vmstatestorage", "description"};
    static const QStringList ctOptions = {"onboot", "startup", "ostype", "arch", "console", "tty", "cmode", "protection", "unprivileged", "features",
                                          "description"};
    static const QStringList order = {"ide", "sata", "scsi", "virtio", "efidisk", "tpmstate", "net", "usb", "hostpci", "serial", "parallel", "audio",
                                      "rng", "virtiofs", "numa", "ipconfig", "rootfs", "mp", "dev", "unused"};
    std::vector<Item> out;
    if (page == QLatin1String("options"))
        for (const QString& key : container ? ctOptions : vmOptions) out.push_back({key, {key}});
    else
        for (const Item& i : page == QLatin1String("hardware") ? vmHardware : page == QLatin1String("resources") ? ctResources
                             : page == QLatin1String("dns")    ? ctDns
                             : page == QLatin1String("cloudinit")
                                 ? vmCloud
                                 : std::vector<Item>{})
            out.push_back(i);
    std::vector<QString> keys;
    for (const ConfigRow& r : rows)
        if (pageOf(r.key, container) == page) keys.push_back(r.key);
    if (page == QLatin1String("cloudinit")) // an IP config for each network device
        for (const ConfigRow& r : rows)
            if (const auto [prefix, n] = numbered(r.key); prefix == QLatin1String("net") && n >= 0) keys.push_back(QStringLiteral("ipconfig%1").arg(n));
    auto rank = [](const QString& key) {
        const auto [prefix, n] = numbered(key);
        const qsizetype i = order.indexOf(prefix);
        return std::tuple(i < 0 ? order.size() : i, prefix, n);
    };
    std::sort(keys.begin(), keys.end(), [&](const QString& a, const QString& b) { return rank(a) < rank(b); });
    for (const QString& key : keys)
        if (std::none_of(out.begin(), out.end(), [&](const Item& i) { return i.keys.contains(key); })) out.push_back({key, {key}});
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
                       o.value(QLatin1String("avail")).toVariant().toLongLong(), o.value(QLatin1String("total")).toVariant().toLongLong()});
    }
    std::sort(out.begin(), out.end(), [](const Storage& a, const Storage& b) { return a.name < b.name; });
    return out;
}

bool isFileStorage(const QString& type) { return QStringList({"dir", "nfs", "cifs", "glusterfs", "cephfs"}).contains(type); }

QString newDisk(const Storage& storage, int gib, const QString& mountPath)
{
    QString value = storage.name + QLatin1Char(':') + QString::number(gib);
    if (!mountPath.isEmpty()) return value + QStringLiteral(",mp=") + mountPath;
    if (isFileStorage(storage.type)) value += QStringLiteral(",format=qcow2"); // for snapshots
    return value;
}

QString humanSize(long long bytes)
{
    static const char* const units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = double(bytes);
    int u = 0;
    while (v >= 1024 && u < 4) {
        v /= 1024;
        ++u;
    }
    return u ? QStringLiteral("%1 %2").arg(v, 0, 'f', 2).arg(QLatin1String(units[u])) : QStringLiteral("%1 B").arg(bytes);
}

static QString usbSpeed(const QString& mbps)
{
    const double v = mbps.toDouble();
    return v >= 20000 ? QStringLiteral("USB 3.2") : v >= 10000 ? QStringLiteral("USB 3.1") : v >= 5000 ? QStringLiteral("USB 3.0")
         : v >= 480   ? QStringLiteral("USB 2.0")
         : v > 0      ? QStringLiteral("USB 1.x")
                      : QString();
}

std::vector<GridRow> usbDevices(const QByteArray& json, bool ports)
{
    std::vector<GridRow> out;
    for (const QJsonValue& v : data(json, nullptr).toArray()) {
        const QJsonObject o = v.toObject();
        const QString path = text(o.value(QLatin1String("usbpath")));
        if (o.value(QLatin1String("class")).toInt() == 9 || (ports && path.isEmpty())) continue; // hubs
        const QString id = ports ? text(o.value(QLatin1String("busnum"))) + QLatin1Char('-') + path
                                 : text(o.value(QLatin1String("vendid"))) + QLatin1Char(':') + text(o.value(QLatin1String("prodid")));
        if (std::any_of(out.begin(), out.end(), [&](const GridRow& r) { return r.value == id; })) continue;
        out.push_back({id, {id, text(o.value(QLatin1String("manufacturer"))), text(o.value(QLatin1String("product"))), usbSpeed(text(o.value(QLatin1String("speed"))))}});
    }
    return out;
}

std::vector<GridRow> pciDevices(const QByteArray& json)
{
    std::vector<GridRow> out;
    for (const QJsonValue& v : data(json, nullptr).toArray()) {
        const QJsonObject o = v.toObject();
        const QString id = o.value(QLatin1String("id")).toString();
        const QJsonValue group = o.value(QLatin1String("iommugroup"));
        out.push_back({id,
                       {id, group.toInt(-1) < 0 ? QString() : text(group), o.value(QLatin1String("vendor_name")).toString(),
                        o.value(QLatin1String("device_name")).toString(), o.value(QLatin1String("mdev")).toVariant().toBool() ? tr("Yes") : QString()}});
    }
    std::sort(out.begin(), out.end(), [](const GridRow& a, const GridRow& b) { return a.value < b.value; });
    return out;
}

std::vector<GridRow> cpuModels(const QByteArray& json)
{
    std::vector<GridRow> out;
    for (const QJsonValue& v : data(json, nullptr).toArray()) {
        const QJsonObject o = v.toObject();
        const QString vendor = o.value(QLatin1String("vendor")).toString();
        out.push_back({o.value(QLatin1String("name")).toString(),
                       {o.value(QLatin1String("name")).toString(), vendor == QLatin1String("AuthenticAMD") ? QStringLiteral("AMD")
                                                                 : vendor == QLatin1String("GenuineIntel") ? QStringLiteral("Intel")
                                                                                                           : tr("Other")}});
    }
    for (const char* name : {"host", "max"}) // the host's own, not in every version's list
        if (!out.empty() && std::none_of(out.begin(), out.end(), [&](const GridRow& r) { return r.value == QLatin1String(name); }))
            out.push_back({QLatin1String(name), {QLatin1String(name), tr("Other")}});
    std::sort(out.begin(), out.end(), [](const GridRow& a, const GridRow& b) {
        const bool otherA = a.columns[1] == tr("Other"), otherB = b.columns[1] == tr("Other");
        if (otherA != otherB) return otherB;
        if (a.columns[1] != b.columns[1]) return a.columns[1] < b.columns[1];
        return a.value.compare(b.value, Qt::CaseInsensitive) < 0;
    });
    return out;
}

std::vector<GridRow> machineVersions(const QByteArray& json)
{
    std::vector<GridRow> out;
    for (const QJsonValue& v : data(json, nullptr).toArray()) {
        const QJsonObject o = v.toObject();
        out.push_back({o.value(QLatin1String("id")).toString(),
                       {o.value(QLatin1String("version")).toString(), o.value(QLatin1String("type")).toString(), o.value(QLatin1String("changes")).toString()}});
    }
    return out;
}

std::vector<GridRow> isoImages(const QByteArray& json)
{
    std::vector<GridRow> out;
    for (const QJsonValue& v : data(json, nullptr).toArray()) {
        const QJsonObject o = v.toObject();
        const QString volid = o.value(QLatin1String("volid")).toString();
        out.push_back({volid, {volid.section(QLatin1Char('/'), -1), humanSize(o.value(QLatin1String("size")).toVariant().toLongLong())}});
    }
    std::sort(out.begin(), out.end(), [](const GridRow& a, const GridRow& b) { return a.columns[0].compare(b.columns[0], Qt::CaseInsensitive) < 0; });
    return out;
}

Rrd parseRrd(const QByteArray& json)
{
    Rrd out;
    const QJsonArray samples = data(json, nullptr).toArray();
    for (const QJsonValue& v : samples) {
        const QJsonObject o = v.toObject();
        const size_t i = out.times.size();
        out.times.push_back(o.value(QLatin1String("time")).toVariant().toLongLong());
        for (auto f = o.begin(); f != o.end(); ++f) {
            if (f.key() == QLatin1String("time")) continue;
            std::vector<double>& values = out.values[f.key()];
            values.resize(i, std::nan(""));
            values.push_back(f.value().toDouble(std::nan("")));
        }
        for (std::vector<double>& values : out.values) values.resize(i + 1, std::nan(""));
    }
    return out;
}

std::vector<GuestNic> guestNics(const QByteArray& json)
{
    QJsonValue d = data(json, nullptr);
    if (d.isObject()) d = d.toObject().value(QLatin1String("result")); // the guest agent's answer
    std::vector<GuestNic> out;
    for (const QJsonValue& v : d.toArray()) {
        const QJsonObject o = v.toObject();
        GuestNic nic{o.value(QLatin1String("name")).toString(), o.value(QLatin1String("hardware-address")).toString(), {}};
        if (nic.mac.isEmpty()) nic.mac = o.value(QLatin1String("hwaddr")).toString(); // a container's before Proxmox VE 9
        const QJsonArray ips = o.value(QLatin1String("ip-addresses")).toArray();
        for (const QJsonValue& i : ips) {
            const QJsonObject ip = i.toObject();
            const QString address = ip.value(QLatin1String("ip-address")).toString(), prefix = ip.value(QLatin1String("prefix")).toVariant().toString();
            if (!address.isEmpty()) nic.addresses << (prefix.isEmpty() ? address : address + QLatin1Char('/') + prefix);
        }
        if (ips.isEmpty())
            for (const char* key : {"inet", "inet6"})
                if (const QString a = o.value(QLatin1String(key)).toString(); !a.isEmpty()) nic.addresses << a;
        out.push_back(std::move(nic));
    }
    return out;
}

QStringList defaultAddresses(const std::vector<GuestNic>& nics)
{
    QStringList out;
    for (const GuestNic& nic : nics) {
        if (nic.mac.isEmpty() || nic.mac == QLatin1String("00:00:00:00:00:00") || nic.mac == QLatin1String("0:0:0:0:0:0")) continue;
        for (const QString& a : nic.addresses)
            if (out.size() < 2) out << a.section(QLatin1Char('/'), 0, 0);
    }
    return out;
}

std::vector<Backup> parseBackups(const QByteArray& json)
{
    std::vector<Backup> out;
    for (const QJsonValue& v : data(json, nullptr).toArray()) {
        const QJsonObject o = v.toObject();
        Backup b;
        b.volid = o.value(QLatin1String("volid")).toString();
        b.notes = o.value(QLatin1String("notes")).toString();
        b.format = o.value(QLatin1String("format")).toString();
        b.ctime = o.value(QLatin1String("ctime")).toVariant().toLongLong();
        b.size = o.value(QLatin1String("size")).toVariant().toLongLong();
        b.isProtected = o.value(QLatin1String("protected")).toVariant().toBool();
        b.encrypted = !o.value(QLatin1String("encrypted")).toString().isEmpty();
        b.verified = o.value(QLatin1String("verification")).toObject().value(QLatin1String("state")).toString();
        out.push_back(std::move(b));
    }
    std::sort(out.begin(), out.end(), [](const Backup& a, const Backup& b) { return a.ctime > b.ctime; });
    return out;
}

MigrateCheck migrateCheck(const QByteArray& json, int vmid, const QString& target)
{
    auto tr = [](const char* text) { return QCoreApplication::translate("Proxmox", text); };
    const QJsonObject o = data(json, nullptr).toObject();
    MigrateCheck out;
    const bool running = o.value(QLatin1String("running")).toVariant().toBool();
    const QJsonArray allowed = o.value(QLatin1String("allowed_nodes")).toArray();
    if (!running && o.contains(QLatin1String("allowed_nodes")) && !allowed.contains(target)) {
        QStringList missing;
        for (const QJsonValue& v : o.value(QLatin1String("not_allowed_nodes")).toObject().value(target).toObject().value(QLatin1String("unavailable_storages")).toArray())
            missing << v.toString();
        out.errors << tr("Storage (%1) not available on selected target. Start VM to use live storage migration or select other target node.").arg(missing.join(QStringLiteral(", ")));
    }
    QStringList local;
    for (const QJsonValue& v : o.value(QLatin1String("local_resources")).toArray()) local << v.toString();
    if (!local.isEmpty()) out.errors << tr("Cannot migrate VM with local resources: %1").arg(local.join(QStringLiteral(", ")));
    for (const QJsonValue& v : o.value(QLatin1String("local_disks")).toArray()) {
        const QJsonObject d = v.toObject();
        const QString volid = d.value(QLatin1String("volid")).toString();
        if (d.value(QLatin1String("cdrom")).toVariant().toBool()) {
            if (!volid.contains(QStringLiteral("vm-%1-cloudinit").arg(vmid))) out.errors << tr("Cannot migrate VM with local CD/DVD");
            continue;
        }
        const long long size = d.value(QLatin1String("size")).toVariant().toLongLong();
        out.warnings << tr("Migration with local disk might take long: %1%2").arg(volid, size ? QStringLiteral(" (%1)").arg(humanSize(size)) : QString());
        out.localDisks = true;
    }
    out.errors.removeDuplicates();
    return out;
}

} // namespace proxmox
