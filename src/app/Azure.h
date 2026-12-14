#pragma once

#include "app/Proxmox.h"

#include <QByteArray>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QUrl>

#include <optional>
#include <string>
#include <vector>

// Azure Resource Manager answers and the sign-in's pieces as plain data; no network (see AzureClient).
namespace azure {

inline constexpr char cliClientId[] = "04b07795-8ddb-461a-bbee-02f9e1bf7b46"; // Azure CLI's public client, accepted by every tenant

struct Account {
    std::string id, name;
    std::string tenant = "organizations"; // or a directory's ID or domain
    std::string clientId;                 // empty: cliClientId
    std::string user, tenantId;           // who signed in, and where: from the ID token
    std::string client() const { return clientId.empty() ? cliClientId : clientId; }
};

struct Subscription {
    std::string id, name, state;
};

struct Vm {
    std::string id; // the resource ID
    std::string name, subscription, resourceGroup, location, size;
    std::string os;    // "Windows" or "Linux"
    std::string admin; // its administrator account
    std::string power; // running, deallocated, stopped, starting, stopping, deallocating; empty: not known
    bool bootDiagnostics = false; // the serial console needs them
    std::vector<std::string> nics;
    std::string privateIp, publicIp;
    std::string subnet; // its primary address's
    QJsonObject model;  // as Resource Manager sent it: tags, image, disks…
    std::string key() const; // the ID in lower case: Azure doesn't keep its case
};
QString powerText(const Vm& vm); // "Running", "Stopped (allocated)"…

QString loginUrl(); // https://login.microsoftonline.com; tests: PORTAL_MUX_AZURE_LOGIN
QString armUrl();   // https://management.azure.com; tests: PORTAL_MUX_AZURE_ARM

struct Page {
    QJsonArray value;
    QString next;
};
std::optional<Page> parsePage(const QByteArray& json, QString* error);
std::vector<Subscription> subscriptions(const QJsonArray& value);
std::vector<Vm> vms(const QJsonArray& value);                 // sorted by name
void applyPower(std::vector<Vm>& vms, const QJsonArray& statusOnly); // the list with statusOnly=true
void applyAddresses(std::vector<Vm>& vms, const QJsonArray& nics, const QJsonArray& publicIps);
QString errorText(const QByteArray& json); // Resource Manager's or the sign-in's
QString idPart(const QString& id, const QString& after); // "/subscriptions/<id>/resourceGroups/<name>/…": the part after `after`

// A VM's tab
struct Disk {
    QString id, name, sku, caching, state;
    QString source; // the snapshot it was made from
    int lun = -1; // -1: its OS disk
    long long sizeGb = 0;
    QString location;
    QStringList zones;
};
std::vector<Disk> disks(const QJsonObject& vmModel, const QJsonArray& diskList); // the OS disk first; sizes and SKUs from the list
struct Snapshot {
    QString id, name, source; // source: its disk's ID
    QString disk;             // the attached disk it is of: its source, or one made from another of its snapshots
    QDateTime created;
    long long sizeGb = 0;
};
std::vector<Snapshot> snapshots(const QJsonArray& value, const std::vector<Disk>& of); // of these disks or those they were restored from, the newest first
struct Size {
    QString name;
    int cores = 0, memoryMb = 0, dataDisks = 0;
    long long resourceDiskMb = 0;
};
std::vector<Size> sizes(const QJsonArray& value); // by name
// Azure Monitor's metrics as charts' samples: cpu (0…1), mem (available bytes), netin/netout and diskread/diskwrite (bytes/s)
proxmox::Rrd metrics(const QByteArray& json, int intervalSeconds);
struct Event {
    QDateTime time;
    QString operation, status, caller, level, message;
    QJsonObject raw;
};
std::vector<Event> events(const QJsonArray& value); // the newest first
QString runOutput(const QByteArray& json, bool* failed = nullptr); // Run Command's standard output, then its errors
struct Bastion {
    QString id, name, dns, sku;
    bool tunneling = false; // "Native client support"
    QString vnet;           // its virtual network's ID, lower case
};
std::vector<Bastion> bastions(const QJsonArray& value);
QString vnetOf(const QString& subnetId); // lower case

// Sign-in: OAuth 2.0 authorization code with PKCE, in the system browser, back to a local port
QByteArray newVerifier();
QByteArray challenge(const QByteArray& verifier);
QUrl tokenUrl(const Account& account);
QUrl authorizeUrl(const Account& account, const QString& redirect, const QByteArray& challenge, const QString& state);
QByteArray codeForm(const Account& account, const QString& code, const QString& redirect, const QByteArray& verifier);
QByteArray refreshForm(const Account& account, const QString& refreshToken);
struct Redirect {
    QString code, state, error; // error: the sign-in's description
};
std::optional<Redirect> parseRedirect(const QByteArray& request); // the browser's "GET /?code=… HTTP/1.1"; nullopt: not the answer
struct Tokens {
    QString access, refresh;
    qint64 expiresIn = 0;
    std::string user, tenantId; // from the ID token, when sent
};
std::optional<Tokens> parseTokens(const QByteArray& json, QString* error);

} // namespace azure
