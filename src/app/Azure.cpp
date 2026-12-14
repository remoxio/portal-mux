#include "app/Azure.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QUrlQuery>

#include <algorithm>
#include <limits>
#include <map>

namespace azure {

static QString tr(const char* text) { return QCoreApplication::translate("Azure", text); }

// Resource Manager by its old name, as the Azure CLI asks for it: the serial console trusts no other ("Connection not trusted")
static QString scopeOf(const Account& account)
{
    return QStringLiteral("https://management.core.windows.net//%1 offline_access openid profile")
        .arg(account.client() == cliClientId ? QStringLiteral(".default") : QStringLiteral("user_impersonation")); // one's own app: no setup
}

std::string Vm::key() const { return QString::fromStdString(id).toLower().toStdString(); }

QString powerText(const Vm& vm)
{
    if (vm.power == "running") return tr("Running");
    if (vm.power == "deallocated") return tr("Deallocated");
    if (vm.power == "stopped") return tr("Stopped (allocated)");
    if (vm.power == "starting") return tr("Starting");
    if (vm.power == "stopping") return tr("Stopping");
    if (vm.power == "deallocating") return tr("Deallocating");
    return vm.power.empty() ? tr("State unknown") : QString::fromStdString(vm.power);
}

QString loginUrl() { return qEnvironmentVariable("PORTAL_MUX_AZURE_LOGIN", QStringLiteral("https://login.microsoftonline.com")); }

QString armUrl() { return qEnvironmentVariable("PORTAL_MUX_AZURE_ARM", QStringLiteral("https://management.azure.com")); }

static QString lower(const QString& id) { return id.toLower(); }

std::optional<Page> parsePage(const QByteArray& json, QString* error)
{
    const QJsonObject o = QJsonDocument::fromJson(json).object();
    if (!o.value(QLatin1String("value")).isArray()) {
        if (error) *error = tr("Azure sent no list.");
        return std::nullopt;
    }
    return Page{o.value(QLatin1String("value")).toArray(), o.value(QLatin1String("nextLink")).toString()};
}

std::vector<Subscription> subscriptions(const QJsonArray& value)
{
    std::vector<Subscription> r;
    for (const QJsonValue& v : value) {
        const QJsonObject o = v.toObject();
        r.push_back({o.value(QLatin1String("subscriptionId")).toString().toStdString(), o.value(QLatin1String("displayName")).toString().toStdString(),
                     o.value(QLatin1String("state")).toString().toStdString()});
    }
    std::sort(r.begin(), r.end(), [](const Subscription& a, const Subscription& b) { return a.name < b.name; });
    return r;
}

QString idPart(const QString& id, const QString& after)
{
    const QStringList parts = id.split(QLatin1Char('/'));
    for (qsizetype i = 0; i + 1 < parts.size(); ++i)
        if (parts[i].compare(after, Qt::CaseInsensitive) == 0) return parts[i + 1];
    return {};
}

std::vector<Vm> vms(const QJsonArray& value)
{
    std::vector<Vm> r;
    for (const QJsonValue& v : value) {
        const QJsonObject o = v.toObject();
        const QJsonObject p = o.value(QLatin1String("properties")).toObject();
        Vm vm;
        const QString id = o.value(QLatin1String("id")).toString();
        vm.id = id.toStdString();
        vm.name = o.value(QLatin1String("name")).toString().toStdString();
        vm.subscription = idPart(id, QStringLiteral("subscriptions")).toStdString();
        vm.resourceGroup = idPart(id, QStringLiteral("resourceGroups")).toStdString();
        vm.location = o.value(QLatin1String("location")).toString().toStdString();
        vm.size = p.value(QLatin1String("hardwareProfile")).toObject().value(QLatin1String("vmSize")).toString().toStdString();
        vm.os = p.value(QLatin1String("storageProfile")).toObject().value(QLatin1String("osDisk")).toObject().value(QLatin1String("osType")).toString().toStdString();
        vm.admin = p.value(QLatin1String("osProfile")).toObject().value(QLatin1String("adminUsername")).toString().toStdString();
        vm.bootDiagnostics =
            p.value(QLatin1String("diagnosticsProfile")).toObject().value(QLatin1String("bootDiagnostics")).toObject().value(QLatin1String("enabled")).toBool();
        for (const QJsonValue& nic : p.value(QLatin1String("networkProfile")).toObject().value(QLatin1String("networkInterfaces")).toArray()) {
            const QJsonObject n = nic.toObject();
            const std::string nicId = n.value(QLatin1String("id")).toString().toStdString();
            if (n.value(QLatin1String("properties")).toObject().value(QLatin1String("primary")).toBool()) vm.nics.insert(vm.nics.begin(), nicId);
            else vm.nics.push_back(nicId);
        }
        vm.model = o;
        if (!vm.id.empty()) r.push_back(std::move(vm));
    }
    std::sort(r.begin(), r.end(), [](const Vm& a, const Vm& b) {
        return QString::fromStdString(a.name).compare(QString::fromStdString(b.name), Qt::CaseInsensitive) < 0;
    });
    return r;
}

void applyPower(std::vector<Vm>& vms, const QJsonArray& statusOnly)
{
    std::map<QString, std::string> power;
    for (const QJsonValue& v : statusOnly) {
        const QJsonObject o = v.toObject();
        const QJsonObject p = o.value(QLatin1String("properties")).toObject();
        const QJsonObject view = (p.contains(QLatin1String("instanceView")) ? p : o).value(QLatin1String("instanceView")).toObject();
        for (const QJsonValue& s : view.value(QLatin1String("statuses")).toArray()) {
            const QString code = s.toObject().value(QLatin1String("code")).toString();
            if (code.startsWith(QLatin1String("PowerState/"))) power[lower(o.value(QLatin1String("id")).toString())] = code.mid(11).toStdString();
        }
    }
    for (Vm& vm : vms)
        if (const auto it = power.find(QString::fromStdString(vm.key())); it != power.end()) vm.power = it->second;
}

void applyAddresses(std::vector<Vm>& vms, const QJsonArray& nics, const QJsonArray& publicIps)
{
    std::map<QString, QString> ips; // public IP resource → address
    for (const QJsonValue& v : publicIps) {
        const QJsonObject o = v.toObject();
        ips[lower(o.value(QLatin1String("id")).toString())] = o.value(QLatin1String("properties")).toObject().value(QLatin1String("ipAddress")).toString();
    }
    struct Found {
        QString privateIp, publicIp, subnet;
    };
    std::map<QString, Found> addresses; // NIC → its primary address
    for (const QJsonValue& v : nics) {
        const QJsonObject o = v.toObject();
        Found found;
        for (const QJsonValue& c : o.value(QLatin1String("properties")).toObject().value(QLatin1String("ipConfigurations")).toArray()) {
            const QJsonObject p = c.toObject().value(QLatin1String("properties")).toObject();
            const Found here{p.value(QLatin1String("privateIPAddress")).toString(),
                             ips[lower(p.value(QLatin1String("publicIPAddress")).toObject().value(QLatin1String("id")).toString())],
                             p.value(QLatin1String("subnet")).toObject().value(QLatin1String("id")).toString()};
            if (found.privateIp.isEmpty() || p.value(QLatin1String("primary")).toBool()) found = here;
        }
        addresses[lower(o.value(QLatin1String("id")).toString())] = found;
    }
    for (Vm& vm : vms) {
        vm.privateIp.clear();
        vm.publicIp.clear();
        vm.subnet.clear();
        for (const std::string& nic : vm.nics)
            if (const auto it = addresses.find(lower(QString::fromStdString(nic))); it != addresses.end()) {
                vm.privateIp = it->second.privateIp.toStdString();
                vm.publicIp = it->second.publicIp.toStdString();
                vm.subnet = it->second.subnet.toStdString();
                break;
            }
    }
}

QString errorText(const QByteArray& json)
{
    const QJsonObject o = QJsonDocument::fromJson(json).object();
    const QJsonValue error = o.value(QLatin1String("error"));
    QString text = error.isObject() ? error.toObject().value(QLatin1String("message")).toString()
                                    : o.value(QLatin1String("error_description")).toString();
    if (text.isEmpty()) text = error.toString();
    return text.section(QLatin1String("\r\n"), 0, 0).section(QLatin1Char('\n'), 0, 0).trimmed(); // sign-in errors: trace IDs after it
}

static QByteArray base64url(const QByteArray& bytes) { return bytes.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals); }

QByteArray newVerifier()
{
    QByteArray bytes(32, Qt::Uninitialized);
    QRandomGenerator::system()->generate(bytes.begin(), bytes.end());
    return base64url(bytes);
}

QByteArray challenge(const QByteArray& verifier) { return base64url(QCryptographicHash::hash(verifier, QCryptographicHash::Sha256)); }

static QString endpoint(const Account& account, const char* what)
{
    return loginUrl() + QLatin1Char('/') + QString::fromLatin1(QUrl::toPercentEncoding(QString::fromStdString(account.tenant))) +
           QStringLiteral("/oauth2/v2.0/") + QLatin1String(what);
}

QUrl tokenUrl(const Account& account) { return QUrl(endpoint(account, "token")); }

QUrl authorizeUrl(const Account& account, const QString& redirect, const QByteArray& challenge, const QString& state)
{
    QUrlQuery query;
    for (const auto& [key, value] : std::initializer_list<std::pair<const char*, QString>>{
             {"client_id", QString::fromStdString(account.client())}, {"response_type", QStringLiteral("code")}, {"redirect_uri", redirect},
             {"response_mode", QStringLiteral("query")}, {"scope", scopeOf(account)}, {"state", state}, {"code_challenge", QString::fromLatin1(challenge)},
             {"code_challenge_method", QStringLiteral("S256")}, {"prompt", QStringLiteral("select_account")}})
        query.addQueryItem(QLatin1String(key), QString::fromLatin1(QUrl::toPercentEncoding(value)));
    QUrl url(endpoint(account, "authorize"));
    url.setQuery(query.query(QUrl::FullyEncoded), QUrl::StrictMode);
    return url;
}

static QByteArray form(std::initializer_list<std::pair<const char*, QString>> fields)
{
    QByteArray body;
    for (const auto& [key, value] : fields) body += (body.isEmpty() ? "" : "&") + QByteArray(key) + '=' + QUrl::toPercentEncoding(value);
    return body;
}

QByteArray codeForm(const Account& account, const QString& code, const QString& redirect, const QByteArray& verifier)
{
    return form({{"client_id", QString::fromStdString(account.client())}, {"grant_type", QStringLiteral("authorization_code")}, {"code", code},
                 {"redirect_uri", redirect}, {"code_verifier", QString::fromLatin1(verifier)}, {"scope", scopeOf(account)}});
}

QByteArray refreshForm(const Account& account, const QString& refreshToken)
{
    return form({{"client_id", QString::fromStdString(account.client())}, {"grant_type", QStringLiteral("refresh_token")},
                 {"refresh_token", refreshToken}, {"scope", scopeOf(account)}});
}

std::optional<Redirect> parseRedirect(const QByteArray& request)
{
    const QList<QByteArray> line = request.left(request.indexOf("\r\n")).split(' ');
    if (line.size() < 2 || line[0] != "GET") return std::nullopt;
    const qsizetype q = line[1].indexOf('?');
    if (q < 0) return std::nullopt;
    const QUrlQuery query(QString::fromLatin1(line[1].mid(q + 1).replace('+', "%20")));
    Redirect r{query.queryItemValue(QStringLiteral("code"), QUrl::FullyDecoded), query.queryItemValue(QStringLiteral("state"), QUrl::FullyDecoded),
               query.queryItemValue(QStringLiteral("error_description"), QUrl::FullyDecoded)};
    if (r.error.isEmpty()) r.error = query.queryItemValue(QStringLiteral("error"), QUrl::FullyDecoded);
    if (r.code.isEmpty() && r.error.isEmpty()) return std::nullopt;
    return r;
}

std::optional<Tokens> parseTokens(const QByteArray& json, QString* error)
{
    const QJsonObject o = QJsonDocument::fromJson(json).object();
    Tokens t;
    t.access = o.value(QLatin1String("access_token")).toString();
    t.refresh = o.value(QLatin1String("refresh_token")).toString();
    const QJsonValue expires = o.value(QLatin1String("expires_in")); // number, or a string
    t.expiresIn = expires.isString() ? expires.toString().toLongLong() : expires.toInteger();
    if (t.access.isEmpty()) {
        if (error) *error = errorText(json).isEmpty() ? tr("The sign-in sent no token.") : errorText(json);
        return std::nullopt;
    }
    // only shown, so not verified: it came straight from the sign-in over HTTPS
    const QByteArray payload = o.value(QLatin1String("id_token")).toString().toLatin1().split('.').value(1);
    const QJsonObject claims =
        QJsonDocument::fromJson(QByteArray::fromBase64(payload, QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals)).object();
    for (const char* claim : {"preferred_username", "upn", "email", "name"})
        if (t.user.empty()) t.user = claims.value(QLatin1String(claim)).toString().toStdString();
    t.tenantId = claims.value(QLatin1String("tid")).toString().toStdString();
    return t;
}


static QJsonObject obj(const QJsonObject& o, const char* key) { return o.value(QLatin1String(key)).toObject(); }
static QString str(const QJsonObject& o, const char* key) { return o.value(QLatin1String(key)).toString(); }

std::vector<Disk> disks(const QJsonObject& vmModel, const QJsonArray& diskList)
{
    std::map<QString, QJsonObject> known;
    for (const QJsonValue& v : diskList) known[lower(str(v.toObject(), "id"))] = v.toObject();
    const QJsonObject storage = obj(obj(vmModel, "properties"), "storageProfile");
    auto disk = [&](const QJsonObject& d, int lun) {
        const QJsonObject managed = obj(d, "managedDisk");
        Disk r;
        r.id = str(managed, "id");
        r.name = str(d, "name");
        r.sku = str(managed, "storageAccountType");
        r.caching = str(d, "caching");
        r.lun = lun;
        r.sizeGb = d.value(QLatin1String("diskSizeGB")).toInteger();
        if (const auto it = known.find(lower(r.id)); it != known.end()) {
            const QJsonObject p = obj(it->second, "properties");
            if (const qint64 size = p.value(QLatin1String("diskSizeGB")).toInteger()) r.sizeGb = size;
            if (const QString sku = str(obj(it->second, "sku"), "name"); !sku.isEmpty()) r.sku = sku;
            r.state = str(p, "diskState");
            r.source = str(obj(p, "creationData"), "sourceResourceId");
            r.location = str(it->second, "location");
            for (const QJsonValue& z : it->second.value(QLatin1String("zones")).toArray()) r.zones << z.toString();
        }
        return r;
    };
    std::vector<Disk> r;
    if (storage.contains(QLatin1String("osDisk"))) r.push_back(disk(obj(storage, "osDisk"), -1));
    for (const QJsonValue& d : storage.value(QLatin1String("dataDisks")).toArray()) r.push_back(disk(d.toObject(), d.toObject().value(QLatin1String("lun")).toInt()));
    std::sort(r.begin() + (r.empty() ? 0 : 1), r.end(), [](const Disk& a, const Disk& b) { return a.lun < b.lun; });
    return r;
}

std::vector<Snapshot> snapshots(const QJsonArray& value, const std::vector<Disk>& of)
{
    std::vector<Snapshot> all;
    for (const QJsonValue& v : value) {
        const QJsonObject o = v.toObject(), p = obj(o, "properties");
        all.push_back({str(o, "id"), str(o, "name"), str(obj(p, "creationData"), "sourceResourceId"), {},
                       QDateTime::fromString(str(p, "timeCreated"), Qt::ISODateWithMs), p.value(QLatin1String("diskSizeGB")).toInteger()});
    }
    std::map<QString, QString> stands; // a disk's ID → the attached disk that stands for it
    for (const Disk& d : of)
        if (!d.id.isEmpty()) stands[lower(d.id)] = d.id;
    for (const Disk& d : of) // one restored from a snapshot stands for that snapshot's disk too
        for (const Snapshot& s : all)
            if (!d.source.isEmpty() && lower(s.id) == lower(d.source)) stands.emplace(lower(s.source), d.id);
    std::vector<Snapshot> r;
    for (Snapshot& s : all)
        if (const auto it = stands.find(lower(s.source)); it != stands.end()) {
            s.disk = it->second;
            r.push_back(std::move(s));
        }
    std::sort(r.begin(), r.end(), [](const Snapshot& a, const Snapshot& b) { return a.created > b.created; });
    return r;
}

std::vector<Size> sizes(const QJsonArray& value)
{
    std::vector<Size> r;
    for (const QJsonValue& v : value) {
        const QJsonObject o = v.toObject();
        r.push_back({str(o, "name"), o.value(QLatin1String("numberOfCores")).toInt(), o.value(QLatin1String("memoryInMB")).toInt(),
                     o.value(QLatin1String("maxDataDiskCount")).toInt(), o.value(QLatin1String("resourceDiskSizeInMB")).toInteger()});
    }
    std::sort(r.begin(), r.end(), [](const Size& a, const Size& b) { return a.name.compare(b.name, Qt::CaseInsensitive) < 0; });
    return r;
}

proxmox::Rrd metrics(const QByteArray& json, int intervalSeconds)
{
    struct Metric {
        const char *name, *key, *aggregation;
        double scale; // per sample
    };
    const double rate = 1.0 / std::max(1, intervalSeconds);
    const Metric known[] = {{"Percentage CPU", "cpu", "average", 0.01},       {"Available Memory Bytes", "mem", "average", 1},
                            {"Network In Total", "netin", "total", rate},     {"Network Out Total", "netout", "total", rate},
                            {"Disk Read Bytes", "diskread", "total", rate},   {"Disk Write Bytes", "diskwrite", "total", rate}};
    std::map<qint64, std::map<QString, double>> at; // time → key → value
    for (const QJsonValue& v : QJsonDocument::fromJson(json).object().value(QLatin1String("value")).toArray()) {
        const QJsonObject m = v.toObject();
        const QString name = str(obj(m, "name"), "value");
        const auto k = std::find_if(std::begin(known), std::end(known), [&](const Metric& x) { return name == QLatin1String(x.name); });
        if (k == std::end(known)) continue;
        for (const QJsonValue& series : m.value(QLatin1String("timeseries")).toArray())
            for (const QJsonValue& point : series.toObject().value(QLatin1String("data")).toArray()) {
                const QJsonObject d = point.toObject();
                const qint64 t = QDateTime::fromString(str(d, "timeStamp"), Qt::ISODate).toSecsSinceEpoch();
                auto& row = at[t];
                if (d.contains(QLatin1String(k->aggregation))) row[QLatin1String(k->key)] = d.value(QLatin1String(k->aggregation)).toDouble() * k->scale;
            }
    }
    proxmox::Rrd r;
    for (const auto& [t, row] : at) {
        r.times.push_back(t);
        for (const Metric& k : known) {
            const auto v = row.find(QLatin1String(k.key));
            r.values[QLatin1String(k.key)].push_back(v == row.end() ? std::numeric_limits<double>::quiet_NaN() : v->second);
        }
    }
    return r;
}

std::vector<Event> events(const QJsonArray& value)
{
    std::vector<Event> r;
    for (const QJsonValue& v : value) {
        const QJsonObject o = v.toObject();
        Event e;
        e.time = QDateTime::fromString(str(o, "eventTimestamp"), Qt::ISODateWithMs);
        e.operation = str(obj(o, "operationName"), "localizedValue");
        if (e.operation.isEmpty()) e.operation = str(obj(o, "operationName"), "value");
        e.status = str(obj(o, "status"), "localizedValue");
        if (e.status.isEmpty()) e.status = str(obj(o, "status"), "value");
        e.caller = str(o, "caller");
        e.level = str(o, "level");
        e.message = str(obj(o, "properties"), "statusMessage");
        if (const QString text = errorText(e.message.toUtf8()); !text.isEmpty()) e.message = text; // often an error as JSON
        e.raw = o;
        r.push_back(std::move(e));
    }
    std::sort(r.begin(), r.end(), [](const Event& a, const Event& b) { return a.time > b.time; });
    return r;
}

QString runOutput(const QByteArray& json, bool* failed)
{
    const QJsonObject o = QJsonDocument::fromJson(json).object();
    const QJsonArray value = o.contains(QLatin1String("value")) ? o.value(QLatin1String("value")).toArray()
                                                                 : obj(obj(o, "properties"), "output").value(QLatin1String("value")).toArray();
    QStringList out, err;
    bool bad = false;
    for (const QJsonValue& v : value) {
        const QString code = str(v.toObject(), "code"), message = str(v.toObject(), "message");
        bad = bad || code.endsWith(QLatin1String("/failed"), Qt::CaseInsensitive);
        if (message.isEmpty()) continue;
        (code.contains(QLatin1String("StdErr")) ? err : out) << message;
    }
    if (failed) *failed = bad;
    return (out + err).join(QLatin1Char('\n'));
}

QString vnetOf(const QString& subnetId)
{
    const qsizetype at = subnetId.indexOf(QLatin1String("/subnets/"), 0, Qt::CaseInsensitive);
    return lower(at < 0 ? subnetId : subnetId.left(at));
}

std::vector<Bastion> bastions(const QJsonArray& value)
{
    std::vector<Bastion> r;
    for (const QJsonValue& v : value) {
        const QJsonObject o = v.toObject(), p = obj(o, "properties");
        Bastion b{str(o, "id"), str(o, "name"), str(p, "dnsName"), str(obj(o, "sku"), "name"), p.value(QLatin1String("enableTunneling")).toBool(), {}};
        for (const QJsonValue& c : p.value(QLatin1String("ipConfigurations")).toArray())
            if (const QString subnet = str(obj(obj(c.toObject(), "properties"), "subnet"), "id"); !subnet.isEmpty()) b.vnet = vnetOf(subnet);
        r.push_back(std::move(b));
    }
    return r;
}

} // namespace azure
