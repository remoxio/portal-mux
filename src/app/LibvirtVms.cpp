#include "app/LibvirtVms.h"

#include "app/DomainXml.h"
#include "app/LibvirtConsole.h"

#include <QCoreApplication>
#include <QHostAddress>
#include <QDir>
#include <QDomDocument>
#include <QFileInfo>
#include <QPointer>
#include <QUrl>
#include <QUrlQuery>

#include <libvirt/libvirt.h>
#include <libvirt/virterror.h>

#include <algorithm>
#include <cstdlib>
#include <thread>
#include <bit>
#include <utility>

using rdc::Connection;

// ssh can't ask for a password here: keys, agent or nothing
static std::string openUri(std::string uri)
{
#ifdef _WIN32
    // libvirt cannot run ssh on Windows
    if (const size_t at = uri.find("+ssh://"); at != std::string::npos) uri.replace(at, 7, "+libssh://");
    return uri;
#endif
    if (uri.find("+ssh://") == std::string::npos || uri.find("no_tty") != std::string::npos) return uri;
    return uri + (uri.find('?') == std::string::npos ? "?no_tty=1" : "&no_tty=1");
}

// [user@]host[:port] of a qemu+ssh:// URI, for tunnels to its VMs' displays
static std::string sshTarget(const std::string& uri)
{
    const QUrl url(QString::fromStdString(uri));
    if (url.host().isEmpty()) return {};
    QString target = url.userName().isEmpty() ? url.host() : url.userName() + QLatin1Char('@') + url.host();
    if (url.port() > 0) target += QStringLiteral(":%1").arg(url.port());
    return target.toStdString();
}

static LibvirtVms::State stateOf(virDomainPtr d)
{
    int state = VIR_DOMAIN_NOSTATE, reason = 0;
    if (virDomainGetState(d, &state, &reason, 0) < 0) return LibvirtVms::State::Other;
    switch (state) {
    case VIR_DOMAIN_RUNNING:
    case VIR_DOMAIN_BLOCKED: return LibvirtVms::State::Running;
    case VIR_DOMAIN_PAUSED: return LibvirtVms::State::Paused;
    case VIR_DOMAIN_SHUTDOWN: return LibvirtVms::State::ShuttingDown;
    case VIR_DOMAIN_SHUTOFF:
        return virDomainHasManagedSaveImage(d, 0) > 0 ? LibvirtVms::State::Saved : LibvirtVms::State::ShutOff;
    case VIR_DOMAIN_CRASHED: return LibvirtVms::State::Crashed;
    case VIR_DOMAIN_PMSUSPENDED: return LibvirtVms::State::Suspended;
    default: return LibvirtVms::State::Other;
    }
}

// callbacks on the UI thread, open() and control() elsewhere
// shortcut: a remote host's listing still blocks the UI thread
struct LibvirtVms::Worker {
    LibvirtVms* owner;
    std::string uri;
    std::string tunnel;    // remote hosts: displays through SSH
    std::string tunnelKey; // the URI's keyfile, for the tunnel too
    std::string error;
    bool opening = false;
    int timer = -1;
    virConnectPtr conn = nullptr;
    int lifecycle = -1;
    bool lost = false;     // libvirt closed the connection: cleaned up and reopened by the timer
    bool readOnly = false;

    void publish(std::vector<Vm> vms)
    {
        owner->vms_ = std::move(vms);
        emit owner->changed();
    }

    static void onClosed(virConnectPtr, int, void* self)
    {
        auto* w = static_cast<Worker*>(self);
        w->lost = true; // not closed from inside its own close callback
        w->publish({});
    }

    static int onLifecycle(virConnectPtr, virDomainPtr, int, int, void* self)
    {
        static_cast<Worker*>(self)->refresh();
        return 0;
    }

    void connect()
    {
        if (lost) disconnect();
        if (conn || opening) return;
        opening = true;
        // off the UI thread: ssh may take seconds, or its timeout
        std::thread([uri = openUri(uri), self = QPointer<LibvirtVms>(owner)] {
            virConnectPtr c = virConnectOpen(uri.c_str()); // read-write: display passwords and control, as virt-manager
            const bool readOnly = !c;
            if (!c) c = virConnectOpenReadOnly(uri.c_str());
            const std::string error = c ? std::string() : std::string(virGetLastErrorMessage());
            QMetaObject::invokeMethod(qApp, [self, c, readOnly, error] {
                if (self) self->worker_->opened(c, readOnly, error);
                else if (c) virConnectClose(c);
            });
        }).detach();
        publish(owner->vms_); // "connecting"
    }

    void opened(virConnectPtr c, bool ro, const std::string& why)
    {
        opening = false;
        error = why;
        conn = c;
        readOnly = ro;
        if (!conn) return publish({});
        virConnectRegisterCloseCallback(conn, onClosed, this, nullptr);
        lifecycle = virConnectDomainEventRegisterAny(conn, nullptr, VIR_DOMAIN_EVENT_ID_LIFECYCLE,
                                                     VIR_DOMAIN_EVENT_CALLBACK(onLifecycle), this, nullptr);
        refresh();
    }

    void disconnect()
    {
        if (!conn) return;
        if (lifecycle >= 0) virConnectDomainEventDeregisterAny(conn, lifecycle);
        virConnectUnregisterCloseCallback(conn, onClosed);
        virConnectClose(conn);
        conn = nullptr;
        lifecycle = -1;
        lost = false;
    }

    void refresh()
    {
        virDomainPtr* domains = nullptr;
        const int n = virConnectListAllDomains(conn, &domains, 0);
        if (n < 0) return;
        std::vector<Vm> vms;
        for (int i = 0; i < n; ++i) {
            Vm vm;
            char uuid[VIR_UUID_STRING_BUFLEN] = {};
            virDomainGetUUIDString(domains[i], uuid);
            vm.uuid = uuid;
            if (const char* name = virDomainGetName(domains[i])) vm.name = name;
            vm.state = stateOf(domains[i]);
            if (virDomainIsActive(domains[i]) == 1) {
                char* xml = virDomainGetXMLDesc(domains[i], VIR_DOMAIN_XML_SECURE);
                if (!xml) xml = virDomainGetXMLDesc(domains[i], 0); // read-only connection: no passwords
                if (xml) {
                    vm.display = connectionFromDomainXml(QString::fromUtf8(xml));
                    std::free(xml);
                }
            }
            if (vm.display && !tunnel.empty()) vm.display->options["tunnel"] = tunnel;
            if (vm.display && !tunnelKey.empty()) vm.display->options["tunnel.keyFile"] = tunnelKey;
            virDomainFree(domains[i]);
            vms.push_back(std::move(vm));
        }
        std::free(domains);
        std::sort(vms.begin(), vms.end(), [](const Vm& a, const Vm& b) {
            return QString::fromStdString(a.name).compare(QString::fromStdString(b.name), Qt::CaseInsensitive) < 0;
        });
        publish(std::move(vms));
    }
};

LibvirtVms::LibvirtVms(QString name, std::string uri, QObject* parent)
    : QObject(parent), worker_(std::make_unique<Worker>()), name_(std::move(name))
{
    static const bool once = [] {
        virSetErrorFunc(nullptr, [](void*, virErrorPtr) {}); // not on stderr every few seconds while libvirt is down
        return virEventRegisterDefaultImpl() == 0;
    }();
    (void)once;
    Worker* w = worker_.get();
    w->owner = this;
    w->uri = std::move(uri);
    w->tunnel = sshTarget(w->uri);
    w->tunnelKey = QUrlQuery(QUrl(QString::fromStdString(w->uri))).queryItemValue(QStringLiteral("keyfile"), QUrl::FullyDecoded).toStdString();
    w->timer = virEventAddTimeout(5000, [](int, void* self) { static_cast<Worker*>(self)->connect(); }, w, nullptr);
    w->connect();
}

LibvirtVms::~LibvirtVms()
{
    worker_->disconnect(); // an open still under way closes its connection when it finds us gone
    virEventRemoveTimeout(worker_->timer);
}

std::vector<Connection> LibvirtVms::connections() const
{
    std::vector<Connection> displays;
    for (const Vm& vm : vms_)
        if (vm.display) displays.push_back(*vm.display);
    return displays;
}

std::unique_ptr<rdc::TerminalSession> LibvirtVms::serialConsole(const std::string& uuid, rdc::TerminalListener& listener) const
{
    if (!connected()) return nullptr;
    return std::make_unique<LibvirtConsoleSession>(listener, worker_->conn, uuid);
}

bool LibvirtVms::connected() const { return worker_->conn && !worker_->lost; }
bool LibvirtVms::readOnly() const { return worker_->readOnly; }
bool LibvirtVms::connecting() const { return worker_->opening; }
QString LibvirtVms::uri() const { return QString::fromStdString(worker_->uri); }
bool LibvirtVms::remote() const { return !worker_->tunnel.empty(); }
const LibvirtVms::Vm* LibvirtVms::vm(const std::string& uuid) const
{
    const auto it = std::find_if(vms_.begin(), vms_.end(), [&](const Vm& v) { return v.uuid == uuid; });
    return it == vms_.end() ? nullptr : &*it;
}

QString LibvirtVms::lastError() const { return QString::fromStdString(worker_->error); }

bool LibvirtVms::allowed(Action action, State state)
{
    switch (action) {
    case Action::Start: return state == State::ShutOff || state == State::Saved || state == State::Crashed;
    case Action::Shutdown:
    case Action::Reboot:
    case Action::Pause: return state == State::Running;
    case Action::Reset:
    case Action::Save: return state == State::Running || state == State::Paused;
    case Action::Resume: return state == State::Paused || state == State::Suspended;
    case Action::ForceOff:
        return state == State::Running || state == State::Paused || state == State::ShuttingDown || state == State::Crashed ||
               state == State::Suspended;
    }
    return false;
}

using Qt::StringLiterals::operator""_s;

namespace {

QString libvirtError() { return QString::fromUtf8(virGetLastErrorMessage()); }

QString gone() { return LibvirtVms::tr("The virtual machine is gone, or libvirt is not reachable."); }

// a string libvirt allocated
QString taken(char* text)
{
    const QString out = text ? QString::fromUtf8(text) : QString();
    std::free(text);
    return out;
}

QDomElement parsed(QDomDocument& doc, const QString& xml)
{
    doc.setContent(xml);
    return doc.documentElement();
}

} // namespace

// a domain looked up by its uuid, freed with it
struct LibvirtVms::Domain {
    virDomainPtr p = nullptr;
    Domain(const LibvirtVms* vms, const std::string& uuid)
    {
        if (vms->connected()) p = virDomainLookupByUUIDString(vms->worker_->conn, uuid.c_str());
    }
    ~Domain()
    {
        if (p) virDomainFree(p);
    }
    Domain(const Domain&) = delete;
    Domain& operator=(const Domain&) = delete;
    bool active() const { return virDomainIsActive(p) == 1; }
    unsigned config() const { return VIR_DOMAIN_AFFECT_CONFIG | (active() ? VIR_DOMAIN_AFFECT_LIVE : 0); }
};

QString LibvirtVms::domainXml(const std::string& uuid, bool live, QString& error) const
{
    const Domain dom(this, uuid);
    if (!dom.p) return error = gone(), QString();
    char* xml = virDomainGetXMLDesc(dom.p, VIR_DOMAIN_XML_SECURE | (live ? 0 : VIR_DOMAIN_XML_INACTIVE));
    if (!xml) xml = virDomainGetXMLDesc(dom.p, live ? 0 : VIR_DOMAIN_XML_INACTIVE); // read-only: no passwords
    if (!xml) error = libvirtError();
    return taken(xml);
}

QString LibvirtVms::define(const QString& xml)
{
    if (!connected()) return gone();
    virDomainPtr d = virDomainDefineXML(worker_->conn, xml.toUtf8().constData());
    if (!d) return libvirtError();
    virDomainFree(d);
    return {};
}

QString LibvirtVms::liveDevice(const std::string& uuid, DeviceOp op, const QString& xml)
{
    const Domain dom(this, uuid);
    if (!dom.p) return gone();
    const QByteArray x = xml.toUtf8();
    const int rc = op == DeviceOp::Attach   ? virDomainAttachDeviceFlags(dom.p, x.constData(), VIR_DOMAIN_AFFECT_LIVE)
                   : op == DeviceOp::Detach ? virDomainDetachDeviceFlags(dom.p, x.constData(), VIR_DOMAIN_AFFECT_LIVE)
                                            : virDomainUpdateDeviceFlags(dom.p, x.constData(), unsigned(VIR_DOMAIN_AFFECT_LIVE) | unsigned(VIR_DOMAIN_DEVICE_MODIFY_FORCE));
    return rc < 0 ? libvirtError() : QString();
}

QString LibvirtVms::setLiveCpus(const std::string& uuid, int count)
{
    const Domain dom(this, uuid);
    if (!dom.p) return gone();
    return virDomainSetVcpusFlags(dom.p, unsigned(count), VIR_DOMAIN_AFFECT_LIVE) < 0 ? libvirtError() : QString();
}

QString LibvirtVms::setLiveMemory(const std::string& uuid, long long kib)
{
    const Domain dom(this, uuid);
    if (!dom.p) return gone();
    return virDomainSetMemoryFlags(dom.p, (unsigned long)kib, VIR_DOMAIN_AFFECT_LIVE) < 0 ? libvirtError() : QString();
}

QString LibvirtVms::setMetadata(const std::string& uuid, bool description, const QString& text)
{
    const Domain dom(this, uuid);
    if (!dom.p) return gone();
    const QByteArray t = text.toUtf8();
    return virDomainSetMetadata(dom.p, description ? VIR_DOMAIN_METADATA_DESCRIPTION : VIR_DOMAIN_METADATA_TITLE, text.isEmpty() ? nullptr : t.constData(),
                                nullptr, nullptr, dom.config()) < 0
               ? libvirtError()
               : QString();
}

bool LibvirtVms::autostart(const std::string& uuid) const
{
    const Domain dom(this, uuid);
    int on = 0;
    return dom.p && virDomainGetAutostart(dom.p, &on) == 0 && on;
}

QString LibvirtVms::setAutostart(const std::string& uuid, bool on)
{
    const Domain dom(this, uuid);
    if (!dom.p) return gone();
    return virDomainSetAutostart(dom.p, on) < 0 ? libvirtError() : QString();
}

QString LibvirtVms::rename(const std::string& uuid, const QString& name)
{
    const Domain dom(this, uuid);
    if (!dom.p) return gone();
    if (virDomainRename(dom.p, name.toUtf8().constData(), 0) < 0) return libvirtError();
    worker_->refresh();
    return {};
}

QString LibvirtVms::capabilities() const { return connected() ? taken(virConnectGetCapabilities(worker_->conn)) : QString(); }

QString LibvirtVms::domainCapabilities(const QString& emulator, const QString& arch, const QString& machine, const QString& type) const
{
    if (!connected()) return {};
    auto c = [](const QString& s) { return s.toUtf8(); };
    const QByteArray e = c(emulator), a = c(arch), m = c(machine), t = c(type);
    auto ptr = [](const QByteArray& b) { return b.isEmpty() ? nullptr : b.constData(); };
    return taken(virConnectGetDomainCapabilities(worker_->conn, ptr(e), ptr(a), ptr(m), ptr(t), 0));
}

LibvirtVms::Host LibvirtVms::host() const
{
    Host h;
    virNodeInfo node{};
    if (!connected() || virNodeGetInfo(worker_->conn, &node) < 0) return h;
    h.cpus = int(node.cpus);
    h.memoryKiB = (long long)node.memory;
    h.model = QString::fromUtf8(node.model);
    h.hostname = taken(virConnectGetHostname(worker_->conn));
    auto version = [](unsigned long v) { return u"%1.%2.%3"_s.arg(v / 1000000).arg(v / 1000 % 1000).arg(v % 1000); };
    unsigned long v = 0;
    if (const char* type = virConnectGetType(worker_->conn)) h.hypervisor = QString::fromUtf8(type);
    if (virConnectGetVersion(worker_->conn, &v) == 0 && v) h.hypervisor += u' ' + version(v);
    if (virConnectGetLibVersion(worker_->conn, &v) == 0) h.libvirt = version(v);
    return h;
}

std::optional<LibvirtVms::Usage> LibvirtVms::usage() const
{
    if (!connected()) return std::nullopt;
    Usage u;
    int n = 0;
    if (virNodeGetCPUStats(worker_->conn, VIR_NODE_CPU_STATS_ALL_CPUS, nullptr, &n, 0) == 0 && n > 0) {
        std::vector<virNodeCPUStats> stats(static_cast<size_t>(n));
        if (virNodeGetCPUStats(worker_->conn, VIR_NODE_CPU_STATS_ALL_CPUS, stats.data(), &n, 0) == 0)
            for (int i = 0; i < n; ++i) {
                const QLatin1String field(stats[size_t(i)].field);
                u.total += stats[size_t(i)].value;
                if (field != QLatin1String(VIR_NODE_CPU_STATS_IDLE) && field != QLatin1String(VIR_NODE_CPU_STATS_IOWAIT)) u.busy += stats[size_t(i)].value;
            }
    }
    n = 0;
    if (virNodeGetMemoryStats(worker_->conn, VIR_NODE_MEMORY_STATS_ALL_CELLS, nullptr, &n, 0) == 0 && n > 0) {
        std::vector<virNodeMemoryStats> stats(static_cast<size_t>(n));
        if (virNodeGetMemoryStats(worker_->conn, VIR_NODE_MEMORY_STATS_ALL_CELLS, stats.data(), &n, 0) == 0) {
            long long free = 0;
            for (int i = 0; i < n; ++i) {
                const QLatin1String field(stats[size_t(i)].field);
                if (field == QLatin1String(VIR_NODE_MEMORY_STATS_TOTAL)) u.memoryKiB = (long long)stats[size_t(i)].value;
                else free += (long long)stats[size_t(i)].value; // free, buffers, cached
            }
            if (u.memoryKiB > 0) u.usedKiB = std::max(0LL, u.memoryKiB - free);
        }
    }
    if (u.total == 0 && u.memoryKiB == 0) return std::nullopt;
    return u;
}

std::vector<LibvirtVms::Interface> LibvirtVms::interfaceList() const
{
    std::vector<Interface> out;
    virInterfacePtr* list = nullptr;
    const int n = connected() ? virConnectListAllInterfaces(worker_->conn, &list, 0) : -1;
    for (int i = 0; i < n; ++i) {
        Interface in;
        in.name = QString::fromUtf8(virInterfaceGetName(list[i]));
        in.active = virInterfaceIsActive(list[i]) == 1;
        if (const char* mac = virInterfaceGetMACString(list[i])) in.mac = QString::fromUtf8(mac);
        QDomDocument doc;
        const QDomElement root = parsed(doc, taken(virInterfaceGetXMLDesc(list[i], 0)));
        in.type = root.attribute(u"type"_s);
        QStringList addresses, members;
        for (QDomElement p = root.firstChildElement(u"protocol"_s); !p.isNull(); p = p.nextSiblingElement(u"protocol"_s)) {
            if (!p.firstChildElement(u"dhcp"_s).isNull()) addresses << u"DHCP"_s;
            for (QDomElement ip = p.firstChildElement(u"ip"_s); !ip.isNull(); ip = ip.nextSiblingElement(u"ip"_s))
                addresses << ip.attribute(u"address"_s) + (ip.hasAttribute(u"prefix"_s) ? u'/' + ip.attribute(u"prefix"_s) : QString());
        }
        for (const QString& kind : {u"bridge"_s, u"bond"_s})
            for (QDomElement m = root.firstChildElement(kind).firstChildElement(u"interface"_s); !m.isNull(); m = m.nextSiblingElement(u"interface"_s))
                members << m.attribute(u"name"_s);
        if (const QDomElement vlan = root.firstChildElement(u"vlan"_s); !vlan.isNull())
            members << vlan.firstChildElement(u"interface"_s).attribute(u"name"_s);
        addresses.removeDuplicates();
        in.addresses = addresses.join(u", "_s);
        in.members = members.join(u", "_s);
        out.push_back(std::move(in));
        virInterfaceFree(list[i]);
    }
    std::free(list);
    std::sort(out.begin(), out.end(), [](const Interface& a, const Interface& b) { return a.name.compare(b.name, Qt::CaseInsensitive) < 0; });
    return out;
}

std::vector<LibvirtVms::Network> LibvirtVms::networkList() const
{
    std::vector<Network> out;
    virNetworkPtr* list = nullptr;
    const int n = connected() ? virConnectListAllNetworks(worker_->conn, &list, 0) : -1;
    for (int i = 0; i < n; ++i) {
        Network net;
        net.name = QString::fromUtf8(virNetworkGetName(list[i]));
        net.active = virNetworkIsActive(list[i]) == 1;
        net.persistent = virNetworkIsPersistent(list[i]) == 1;
        int autostart = 0;
        virNetworkGetAutostart(list[i], &autostart);
        net.autostart = autostart;
        QDomDocument doc;
        const QDomElement root = parsed(doc, taken(virNetworkGetXMLDesc(list[i], 0)));
        const QDomElement forward = root.firstChildElement(u"forward"_s);
        net.mode = forward.isNull() ? QString() : forward.attribute(u"mode"_s, u"nat"_s);
        net.device = forward.attribute(u"dev"_s);
        net.bridge = root.firstChildElement(u"bridge"_s).attribute(u"name"_s);
        net.domain = root.firstChildElement(u"domain"_s).attribute(u"name"_s);
        QStringList ips, ranges;
        for (QDomElement ip = root.firstChildElement(u"ip"_s); !ip.isNull(); ip = ip.nextSiblingElement(u"ip"_s)) {
            QString prefix = ip.attribute(u"prefix"_s);
            if (prefix.isEmpty() && ip.hasAttribute(u"netmask"_s)) {
                const quint32 mask = QHostAddress(ip.attribute(u"netmask"_s)).toIPv4Address();
                prefix = QString::number(std::popcount(mask));
            }
            ips << (prefix.isEmpty() ? ip.attribute(u"address"_s) : ip.attribute(u"address"_s) + u'/' + prefix);
            for (QDomElement r = ip.firstChildElement(u"dhcp"_s).firstChildElement(u"range"_s); !r.isNull(); r = r.nextSiblingElement(u"range"_s))
                ranges << u"%1 – %2"_s.arg(r.attribute(u"start"_s), r.attribute(u"end"_s));
        }
        net.ip = ips.join(u", "_s);
        net.dhcp = ranges.join(u", "_s);
        out.push_back(std::move(net));
        virNetworkFree(list[i]);
    }
    std::free(list);
    std::sort(out.begin(), out.end(), [](const Network& a, const Network& b) { return a.name.compare(b.name, Qt::CaseInsensitive) < 0; });
    return out;
}

QString LibvirtVms::network(const QString& name, ObjectOp op)
{
    virNetworkPtr net = connected() ? virNetworkLookupByName(worker_->conn, name.toUtf8().constData()) : nullptr;
    if (!net) return connected() ? libvirtError() : gone();
    int rc = 0;
    switch (op) {
    case ObjectOp::Start: rc = virNetworkCreate(net); break;
    case ObjectOp::Stop: rc = virNetworkDestroy(net); break;
    case ObjectOp::Delete:
    case ObjectOp::DeleteWithStorage:
        if (virNetworkIsActive(net) == 1) rc = virNetworkDestroy(net);
        if (rc == 0 && virNetworkIsPersistent(net) == 1) rc = virNetworkUndefine(net);
        break;
    case ObjectOp::Autostart:
    case ObjectOp::NoAutostart: rc = virNetworkSetAutostart(net, op == ObjectOp::Autostart); break;
    }
    const QString error = rc < 0 ? libvirtError() : QString();
    virNetworkFree(net);
    return error;
}

QString LibvirtVms::pool(const QString& name, ObjectOp op)
{
    virStoragePoolPtr p = connected() ? virStoragePoolLookupByName(worker_->conn, name.toUtf8().constData()) : nullptr;
    if (!p) return connected() ? libvirtError() : gone();
    int rc = 0;
    switch (op) {
    case ObjectOp::Start: rc = virStoragePoolCreate(p, 0); break;
    case ObjectOp::Stop: rc = virStoragePoolDestroy(p); break;
    case ObjectOp::Delete:
    case ObjectOp::DeleteWithStorage:
        if (virStoragePoolIsActive(p) == 1) rc = virStoragePoolDestroy(p);
        if (rc == 0 && op == ObjectOp::DeleteWithStorage) rc = virStoragePoolDelete(p, VIR_STORAGE_POOL_DELETE_NORMAL);
        if (rc == 0 && virStoragePoolIsPersistent(p) == 1) rc = virStoragePoolUndefine(p);
        break;
    case ObjectOp::Autostart:
    case ObjectOp::NoAutostart: rc = virStoragePoolSetAutostart(p, op == ObjectOp::Autostart); break;
    }
    const QString error = rc < 0 ? libvirtError() : QString();
    virStoragePoolFree(p);
    return error;
}

QString LibvirtVms::networkXml(const QString& name, QString& error) const
{
    virNetworkPtr net = connected() ? virNetworkLookupByName(worker_->conn, name.toUtf8().constData()) : nullptr;
    if (!net) return error = connected() ? libvirtError() : gone(), QString();
    QString xml = taken(virNetworkGetXMLDesc(net, VIR_NETWORK_XML_INACTIVE));
    if (xml.isEmpty()) xml = taken(virNetworkGetXMLDesc(net, 0)); // a driver without the flag
    if (xml.isEmpty()) error = libvirtError();
    virNetworkFree(net);
    return xml;
}

QString LibvirtVms::poolXml(const QString& name, QString& error) const
{
    virStoragePoolPtr p = connected() ? virStoragePoolLookupByName(worker_->conn, name.toUtf8().constData()) : nullptr;
    if (!p) return error = connected() ? libvirtError() : gone(), QString();
    QString xml = taken(virStoragePoolGetXMLDesc(p, VIR_STORAGE_XML_INACTIVE));
    if (xml.isEmpty()) xml = taken(virStoragePoolGetXMLDesc(p, 0));
    if (xml.isEmpty()) error = libvirtError();
    virStoragePoolFree(p);
    return xml;
}

QString LibvirtVms::defineNetwork(const QString& xml, bool start)
{
    if (!connected()) return gone();
    virNetworkPtr net = virNetworkDefineXML(worker_->conn, xml.toUtf8().constData());
    if (!net) return libvirtError();
    QString error;
    if (start && virNetworkIsActive(net) != 1 && (virNetworkCreate(net) < 0 || virNetworkSetAutostart(net, 1) < 0)) error = libvirtError();
    virNetworkFree(net);
    return error;
}

QString LibvirtVms::definePool(const QString& xml, bool start)
{
    if (!connected()) return gone();
    virStoragePoolPtr p = virStoragePoolDefineXML(worker_->conn, xml.toUtf8().constData(), 0);
    if (!p) return libvirtError();
    QString error;
    if (start && virStoragePoolIsActive(p) != 1) {
        virStoragePoolBuild(p, 0); // fails on what is there already (an LVM group): Create says if it is really missing
        if (virStoragePoolCreate(p, 0) < 0 || virStoragePoolSetAutostart(p, 1) < 0) error = libvirtError();
    }
    virStoragePoolFree(p);
    return error;
}

std::vector<LibvirtVms::Pool> LibvirtVms::pools() const
{
    std::vector<Pool> out;
    virStoragePoolPtr* list = nullptr;
    const int n = connected() ? virConnectListAllStoragePools(worker_->conn, &list, 0) : -1;
    for (int i = 0; i < n; ++i) {
        Pool p;
        p.name = QString::fromUtf8(virStoragePoolGetName(list[i]));
        int autostart = 0;
        virStoragePoolGetAutostart(list[i], &autostart);
        p.autostart = autostart;
        p.active = virStoragePoolIsActive(list[i]) == 1;
        QDomDocument doc;
        const QDomElement root = parsed(doc, taken(virStoragePoolGetXMLDesc(list[i], 0)));
        p.type = root.attribute(QStringLiteral("type"));
        p.path = root.firstChildElement(QStringLiteral("target")).firstChildElement(QStringLiteral("path")).text();
        if (p.active) {
            virStoragePoolRefresh(list[i], 0); // files added since
            virStoragePoolInfo info{};
            if (virStoragePoolGetInfo(list[i], &info) == 0) {
                p.capacity = (long long)info.capacity;
                p.allocation = (long long)info.allocation;
                p.available = (long long)info.available;
            }
            virStorageVolPtr* volumes = nullptr;
            const int m = virStoragePoolListAllVolumes(list[i], &volumes, 0);
            for (int j = 0; j < m; ++j) {
                Volume v;
                v.name = QString::fromUtf8(virStorageVolGetName(volumes[j]));
                v.path = taken(virStorageVolGetPath(volumes[j]));
                virStorageVolInfo vi{};
                if (virStorageVolGetInfo(volumes[j], &vi) == 0) {
                    v.capacity = (long long)vi.capacity;
                    v.allocation = (long long)vi.allocation;
                }
                QDomDocument vdoc;
                v.format = parsed(vdoc, taken(virStorageVolGetXMLDesc(volumes[j], 0)))
                               .firstChildElement(QStringLiteral("target")).firstChildElement(QStringLiteral("format")).attribute(QStringLiteral("type"));
                p.volumes.push_back(std::move(v));
                virStorageVolFree(volumes[j]);
            }
            std::free(volumes);
            std::sort(p.volumes.begin(), p.volumes.end(), [](const Volume& a, const Volume& b) { return a.name.compare(b.name, Qt::CaseInsensitive) < 0; });
        }
        out.push_back(std::move(p));
        virStoragePoolFree(list[i]);
    }
    std::free(list);
    return out;
}

QString LibvirtVms::createVolume(const QString& pool, const QString& name, long long bytes, const QString& format, QString& path)
{
    virStoragePoolPtr p = connected() ? virStoragePoolLookupByName(worker_->conn, pool.toUtf8().constData()) : nullptr;
    if (!p) return connected() ? libvirtError() : gone();
    const QByteArray xml = QStringLiteral("<volume><name>%1</name><capacity unit='bytes'>%2</capacity><target><format type='%3'/></target></volume>")
                               .arg(name.toHtmlEscaped()).arg(bytes).arg(format.toHtmlEscaped()).toUtf8();
    virStorageVolPtr v = virStorageVolCreateXML(p, xml.constData(), 0);
    const QString error = v ? QString() : libvirtError();
    if (v) {
        path = taken(virStorageVolGetPath(v));
        virStorageVolFree(v);
    }
    virStoragePoolFree(p);
    return error;
}

QString LibvirtVms::undefine(const std::string& uuid)
{
    const Domain dom(this, uuid);
    if (!dom.p) return gone();
    if (dom.active() && virDomainDestroy(dom.p) < 0) return libvirtError();
    const unsigned all = VIR_DOMAIN_UNDEFINE_MANAGED_SAVE | VIR_DOMAIN_UNDEFINE_SNAPSHOTS_METADATA | VIR_DOMAIN_UNDEFINE_NVRAM |
                         VIR_DOMAIN_UNDEFINE_CHECKPOINTS_METADATA;
    if (virDomainUndefineFlags(dom.p, all) == 0) return {};
    return virDomainUndefine(dom.p) < 0 ? libvirtError() : QString(); // an older libvirt, or a hypervisor without those
}

void LibvirtVms::cloneVolumes(const std::vector<std::pair<QString, QString>>& sources, std::function<void(const QString&, const QStringList&)> done)
{
    if (!connected()) return done(gone(), {});
    virConnectPtr conn = worker_->conn;
    virConnectRef(conn);
    std::thread([conn, sources, done = std::move(done)] {
        QString error;
        QStringList paths;
        for (const auto& [from, name] : sources) {
            virStorageVolPtr src = virStorageVolLookupByPath(conn, from.toUtf8().constData());
            virStoragePoolPtr pool = src ? virStoragePoolLookupByVolume(src) : nullptr;
            virStorageVolInfo info{};
            QDomDocument doc;
            const QString format = src ? parsed(doc, taken(virStorageVolGetXMLDesc(src, 0))).firstChildElement(QStringLiteral("target"))
                                             .firstChildElement(QStringLiteral("format")).attribute(QStringLiteral("type"), QStringLiteral("raw"))
                                       : QString();
            virStorageVolPtr copy = nullptr;
            if (pool && virStorageVolGetInfo(src, &info) == 0) {
                const QByteArray xml = QStringLiteral("<volume><name>%1</name><capacity unit='bytes'>%2</capacity><target><format type='%3'/></target></volume>")
                                           .arg(name.toHtmlEscaped()).arg(info.capacity).arg(format.toHtmlEscaped()).toUtf8();
                copy = virStorageVolCreateXMLFrom(pool, xml.constData(), src, 0);
            }
            if (!copy) error = libvirtError();
            else paths << taken(virStorageVolGetPath(copy));
            if (copy) virStorageVolFree(copy);
            if (pool) virStoragePoolFree(pool);
            if (src) virStorageVolFree(src);
            if (!error.isEmpty()) break;
        }
        if (!error.isEmpty()) // none left half-made
            for (const QString& path : std::as_const(paths))
                if (virStorageVolPtr v = virStorageVolLookupByPath(conn, path.toUtf8().constData())) {
                    virStorageVolDelete(v, 0);
                    virStorageVolFree(v);
                }
        virConnectClose(conn);
        QMetaObject::invokeMethod(qApp, [done, error, paths] { done(error, error.isEmpty() ? paths : QStringList()); });
    }).detach();
}

QString LibvirtVms::hostArch() const
{
    QDomDocument doc;
    const QString arch = parsed(doc, capabilities()).firstChildElement(QStringLiteral("host")).firstChildElement(QStringLiteral("cpu"))
                             .firstChildElement(QStringLiteral("arch")).text();
    return arch.isEmpty() ? QStringLiteral("x86_64") : arch;
}

QString LibvirtVms::resizeVolume(const QString& path, long long bytes)
{
    virStorageVolPtr v = connected() ? virStorageVolLookupByPath(worker_->conn, path.toUtf8().constData()) : nullptr;
    if (!v) return connected() ? libvirtError() : gone();
    const QString error = virStorageVolResize(v, (unsigned long long)bytes, 0) < 0 ? libvirtError() : QString();
    virStorageVolFree(v);
    return error;
}

QString LibvirtVms::deleteVolume(const QString& path)
{
    virStorageVolPtr v = connected() ? virStorageVolLookupByPath(worker_->conn, path.toUtf8().constData()) : nullptr;
    if (!v) return connected() ? libvirtError() : gone();
    const QString error = virStorageVolDelete(v, 0) < 0 ? libvirtError() : QString();
    virStorageVolFree(v);
    return error;
}

QString LibvirtVms::resizeLiveDisk(const std::string& uuid, const QString& target, long long bytes)
{
    const Domain dom(this, uuid);
    if (!dom.p) return gone();
    return virDomainBlockResize(dom.p, target.toUtf8().constData(), (unsigned long long)bytes, VIR_DOMAIN_BLOCK_RESIZE_BYTES) < 0 ? libvirtError() : QString();
}

QStringList LibvirtVms::networks() const
{
    QStringList names;
    virNetworkPtr* list = nullptr;
    const int n = connected() ? virConnectListAllNetworks(worker_->conn, &list, 0) : -1;
    for (int i = 0; i < n; ++i) {
        names << QString::fromUtf8(virNetworkGetName(list[i]));
        virNetworkFree(list[i]);
    }
    std::free(list);
    names.sort(Qt::CaseInsensitive);
    return names;
}

QStringList LibvirtVms::bridges() const
{
    QStringList names;
    virInterfacePtr* list = nullptr;
    const int n = connected() ? virConnectListAllInterfaces(worker_->conn, &list, VIR_CONNECT_LIST_INTERFACES_ACTIVE) : -1;
    for (int i = 0; i < n; ++i) {
        QDomDocument doc;
        if (parsed(doc, taken(virInterfaceGetXMLDesc(list[i], 0))).attribute(QStringLiteral("type")) == QLatin1String("bridge"))
            names << QString::fromUtf8(virInterfaceGetName(list[i]));
        virInterfaceFree(list[i]);
    }
    std::free(list);
#ifdef Q_OS_LINUX
    if (n < 0 && !remote()) // no interface driver: this computer's own
        for (const QString& name : QDir(QStringLiteral("/sys/class/net")).entryList(QDir::Dirs | QDir::NoDotAndDotDot))
            if (QFileInfo::exists(QStringLiteral("/sys/class/net/%1/bridge").arg(name))) names << name;
#endif
    names.sort(Qt::CaseInsensitive);
    return names;
}

std::vector<LibvirtVms::HostDevice> LibvirtVms::hostDevices() const
{
    std::vector<HostDevice> out;
    virNodeDevicePtr* list = nullptr;
    const int n = connected() ? virConnectListAllNodeDevices(worker_->conn, &list, VIR_CONNECT_LIST_NODE_DEVICES_CAP_USB_DEV | VIR_CONNECT_LIST_NODE_DEVICES_CAP_PCI_DEV) : -1;
    for (int i = 0; i < n; ++i) {
        QDomDocument doc;
        const QDomElement cap = parsed(doc, taken(virNodeDeviceGetXMLDesc(list[i], 0))).firstChildElement(QStringLiteral("capability"));
        virNodeDeviceFree(list[i]);
        auto text = [&cap](const char* name) { return cap.firstChildElement(QLatin1String(name)).text(); };
        auto id = [&cap](const char* name) { return cap.firstChildElement(QLatin1String(name)).attribute(QStringLiteral("id")); };
        const QString product = text("product"), vendor = text("vendor");
        HostDevice d;
        d.type = cap.attribute(QStringLiteral("type")) == QLatin1String("pci") ? QStringLiteral("pci") : QStringLiteral("usb");
        if (d.type == QLatin1String("usb")) {
            if (text("device").toInt() == 1) continue; // a root hub
            d.key = QStringLiteral("%1:%2").arg(id("vendor").mid(2), id("product").mid(2));
            d.title = QStringLiteral("%1:%2 %3 %4").arg(text("bus").toInt(), 3, 10, QLatin1Char('0')).arg(text("device").toInt(), 3, 10, QLatin1Char('0'))
                          .arg(vendor, product).trimmed();
            d.xml = QStringLiteral("<hostdev mode='subsystem' type='usb' managed='yes'><source><vendor id='%1'/><product id='%2'/></source></hostdev>")
                        .arg(id("vendor"), id("product"));
        } else {
            const int domain = text("domain").toInt(), bus = text("bus").toInt(), slot = text("slot").toInt(), function = text("function").toInt();
            d.key = QStringLiteral("%1:%2:%3.%4").arg(domain, 4, 16, QLatin1Char('0')).arg(bus, 2, 16, QLatin1Char('0')).arg(slot, 2, 16, QLatin1Char('0')).arg(function);
            d.title = QStringLiteral("%1 %2 %3").arg(d.key, vendor, product).trimmed();
            d.xml = QStringLiteral("<hostdev mode='subsystem' type='pci' managed='yes'><source><address domain='0x%1' bus='0x%2' slot='0x%3' function='0x%4'/></source></hostdev>")
                        .arg(domain, 4, 16, QLatin1Char('0')).arg(bus, 2, 16, QLatin1Char('0')).arg(slot, 2, 16, QLatin1Char('0')).arg(function);
        }
        out.push_back(std::move(d));
    }
    std::free(list);
    std::sort(out.begin(), out.end(), [](const HostDevice& a, const HostDevice& b) { return a.title < b.title; });
    return out;
}

std::optional<LibvirtVms::Stats> LibvirtVms::stats(const std::string& uuid) const
{
    const Domain dom(this, uuid);
    virDomainInfo info{};
    if (!dom.p || virDomainGetInfo(dom.p, &info) < 0) return std::nullopt;
    Stats s;
    s.cpuTime = info.cpuTime;
    s.cpus = info.nrVirtCpu;
    s.memoryKiB = (long long)info.memory;
    s.maxMemoryKiB = (long long)info.maxMem;
    virDomainStatsRecordPtr* records = nullptr;
    virDomainPtr doms[] = {dom.p, nullptr};
    if (virDomainListGetStats(doms, VIR_DOMAIN_STATS_BALLOON | VIR_DOMAIN_STATS_BLOCK | VIR_DOMAIN_STATS_INTERFACE, &records, 0) > 0) {
        long long available = -1, unused = -1;
        for (int i = 0; i < records[0]->nparams; ++i) {
            const virTypedParameter& p = records[0]->params[i];
            const QByteArray field(p.field);
            const long long v = p.type == VIR_TYPED_PARAM_ULLONG ? (long long)p.value.ul : p.type == VIR_TYPED_PARAM_LLONG ? p.value.l : 0;
            if (field == "balloon.available") available = v;
            else if (field == "balloon.unused") unused = v;
            else if (field.startsWith("block.") && field.endsWith(".rd.bytes")) s.read += v;
            else if (field.startsWith("block.") && field.endsWith(".wr.bytes")) s.written += v;
            else if (field.startsWith("net.") && field.endsWith(".rx.bytes")) s.received += v;
            else if (field.startsWith("net.") && field.endsWith(".tx.bytes")) s.sent += v;
        }
        if (available >= 0 && unused >= 0) s.usedKiB = available - unused;
    }
    virDomainStatsRecordListFree(records);
    return s;
}

void LibvirtVms::guestInfo(const std::string& uuid, std::function<void(const GuestInfo&)> done) const
{
    Domain dom(this, uuid);
    if (!dom.p) return done(GuestInfo{.error = gone()});
    virDomainPtr d = std::exchange(dom.p, nullptr);
    std::thread([d, done = std::move(done)] {
        GuestInfo g;
        g.hostname = taken(virDomainGetHostname(d, VIR_DOMAIN_GET_HOSTNAME_AGENT));
        if (g.hostname.isEmpty()) g.error = libvirtError();
        virTypedParameterPtr params = nullptr;
        int n = 0;
        if (virDomainGetGuestInfo(d, VIR_DOMAIN_GUEST_INFO_OS | VIR_DOMAIN_GUEST_INFO_TIMEZONE, &params, &n, 0) == 0) {
            for (int i = 0; i < n; ++i) {
                if (params[i].type != VIR_TYPED_PARAM_STRING) continue;
                const QByteArray field(params[i].field);
                const QString value = QString::fromUtf8(params[i].value.s);
                if (field == "os.pretty-name") g.os = value;
                else if (field == "os.kernel-release") g.kernel = value;
                else if (field == "timezone.name") g.timezone = value;
            }
            virTypedParamsFree(params, n);
        }
        virDomainInterfacePtr* ifaces = nullptr;
        int count = virDomainInterfaceAddresses(d, &ifaces, VIR_DOMAIN_INTERFACE_ADDRESSES_SRC_AGENT, 0);
        if (count < 0) count = virDomainInterfaceAddresses(d, &ifaces, VIR_DOMAIN_INTERFACE_ADDRESSES_SRC_LEASE, 0);
        for (int i = 0; i < count; ++i) {
            proxmox::GuestNic nic{QString::fromUtf8(ifaces[i]->name), QString::fromUtf8(ifaces[i]->hwaddr ? ifaces[i]->hwaddr : ""), {}};
            for (unsigned j = 0; j < ifaces[i]->naddrs; ++j)
                nic.addresses << QStringLiteral("%1/%2").arg(QString::fromUtf8(ifaces[i]->addrs[j].addr)).arg(ifaces[i]->addrs[j].prefix);
            g.nics.push_back(std::move(nic));
            virDomainInterfaceFree(ifaces[i]);
        }
        std::free(ifaces);
        virDomainFree(d);
        QMetaObject::invokeMethod(qApp, [done, g] { done(g); });
    }).detach();
}

std::vector<VmSnapshot> LibvirtVms::snapshots(const std::string& uuid, QString& error) const
{
    const Domain dom(this, uuid);
    virDomainSnapshotPtr* list = nullptr;
    const int n = dom.p ? virDomainListAllSnapshots(dom.p, &list, 0) : -1;
    if (n < 0) error = dom.p ? libvirtError() : gone();
    std::vector<VmSnapshot> snapshots;
    for (int i = 0; i < n; ++i) {
        if (char* xml = virDomainSnapshotGetXMLDesc(list[i], 0)) {
            VmSnapshot s = snapshotFromXml(QString::fromUtf8(xml));
            s.current = virDomainSnapshotIsCurrent(list[i], 0) == 1;
            snapshots.push_back(std::move(s));
            std::free(xml);
        }
        virDomainSnapshotFree(list[i]);
    }
    std::free(list);
    std::sort(snapshots.begin(), snapshots.end(), [](const VmSnapshot& a, const VmSnapshot& b) { return a.created < b.created; });
    return snapshots;
}

void LibvirtVms::snapshot(const std::string& uuid, SnapshotOp op, const VmSnapshot& snapshot, std::function<void(const QString&)> done)
{
    Domain dom(this, uuid);
    if (!dom.p) return done(gone());
    virDomainPtr d = std::exchange(dom.p, nullptr);
    std::thread([d, op, snapshot, done = std::move(done)] {
        int rc = -1;
        const QByteArray name = snapshot.name.toUtf8();
        if (op == SnapshotOp::Take) {
            const QByteArray xml = QStringLiteral("<domainsnapshot><name>%1</name><description>%2</description></domainsnapshot>")
                                       .arg(snapshot.name.toHtmlEscaped(), snapshot.description.toHtmlEscaped()).toUtf8();
            virDomainSnapshotPtr s = virDomainSnapshotCreateXML(d, xml.constData(), 0); // libvirt's default: with its memory while it runs
            rc = s ? 0 : -1;
            if (s) virDomainSnapshotFree(s);
        } else if (virDomainSnapshotPtr s = virDomainSnapshotLookupByName(d, name.constData(), 0)) {
            if (op == SnapshotOp::Edit) { // its description: redefined, as virt-manager does
                QDomDocument doc;
                QDomElement root = parsed(doc, taken(virDomainSnapshotGetXMLDesc(s, VIR_DOMAIN_SNAPSHOT_XML_SECURE)));
                QDomElement description = root.firstChildElement(QStringLiteral("description"));
                if (description.isNull()) description = root.insertAfter(doc.createElement(QStringLiteral("description")), root.firstChildElement(QStringLiteral("name"))).toElement();
                while (description.hasChildNodes()) description.removeChild(description.firstChild());
                description.appendChild(doc.createTextNode(snapshot.description));
                const unsigned flags = VIR_DOMAIN_SNAPSHOT_CREATE_REDEFINE | (virDomainSnapshotIsCurrent(s, 0) == 1 ? VIR_DOMAIN_SNAPSHOT_CREATE_CURRENT : 0);
                virDomainSnapshotPtr r = virDomainSnapshotCreateXML(d, doc.toString().toUtf8().constData(), flags);
                rc = r ? 0 : -1;
                if (r) virDomainSnapshotFree(r);
            } else {
                rc = op == SnapshotOp::Revert ? virDomainRevertToSnapshot(s, 0) : virDomainSnapshotDelete(s, 0);
            }
            virDomainSnapshotFree(s);
        }
        const QString error = rc < 0 ? libvirtError() : QString();
        virDomainFree(d);
        QMetaObject::invokeMethod(qApp, [done, error] { done(error); });
    }).detach();
}

void LibvirtVms::control(const std::string& uuid, Action action)
{
    virDomainPtr dom = connected() ? virDomainLookupByUUIDString(worker_->conn, uuid.c_str()) : nullptr;
    if (!dom) {
        emit failed(QString::fromStdString(uuid), QString(), tr("The virtual machine is gone, or libvirt is not reachable."));
        return;
    }
    const QString name = QString::fromUtf8(virDomainGetName(dom));
    // off the UI thread (a save writes memory to disk); libvirt connections are thread-safe
    std::thread([dom, action, name, id = QString::fromStdString(uuid), self = QPointer<LibvirtVms>(this)] {
        int rc = -1;
        switch (action) {
        case Action::Start: rc = virDomainCreate(dom); break;
        case Action::Shutdown: rc = virDomainShutdown(dom); break;
        case Action::Reboot: rc = virDomainReboot(dom, 0); break;
        case Action::Reset: rc = virDomainReset(dom, 0); break;
        case Action::ForceOff: rc = virDomainDestroy(dom); break;
        case Action::Pause: rc = virDomainSuspend(dom); break;
        case Action::Resume: {
            int state = 0, reason = 0;
            virDomainGetState(dom, &state, &reason, 0);
            rc = state == VIR_DOMAIN_PMSUSPENDED ? virDomainPMWakeup(dom, 0) : virDomainResume(dom);
            break;
        }
        case Action::Save: rc = virDomainManagedSave(dom, 0); break;
        }
        const QString error = rc < 0 ? QString::fromUtf8(virGetLastErrorMessage()) : QString(); // this thread's error
        virDomainFree(dom);
        if (!error.isEmpty())
            QMetaObject::invokeMethod(qApp, [self, id, name, error] {
                if (self) emit self->failed(id, name, error);
            });
    }).detach(); // not joined on quit: libvirt finishes the operation without us
}
