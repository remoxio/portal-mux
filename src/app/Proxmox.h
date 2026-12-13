#pragma once

#include "app/VmSettings.h"
#include "core/Connection.h"

#include <QByteArray>
#include <QString>
#include <QUrlQuery>

#include <optional>
#include <string>
#include <vector>

// Proxmox VE API answers as plain data; no network (see ProxmoxClient).
namespace proxmox {

struct Server {
    std::string id, name, host;
    int port = 8006;
    std::string user;        // user@realm, or user@realm!tokenid
    std::string fingerprint; // pinned SHA-256, hex
};

bool isApiToken(const std::string& user);
bool parseAddress(const QString& text, std::string& host, int& port);

struct Node {
    std::string name;
    bool online = false;
    double cpu = 0; // 0..1
    int maxcpu = 0;
    long long mem = 0, maxmem = 0, uptime = 0;
};

struct Guest {
    std::string node, type; // type: "qemu" or "lxc"
    int vmid = 0;
    std::string name, status;
    double cpu = 0; // 0..1
    long long mem = 0, maxmem = 0;
    bool isTemplate = false;
    std::string key() const { return node + "/" + type + "/" + std::to_string(vmid); }
};

struct Resources {
    std::vector<Node> nodes;   // sorted by name
    std::vector<Guest> guests; // sorted by node, vmid
};

// GET /cluster/resources
std::optional<Resources> parseResources(const QByteArray& json, QString* error);
// POST …/spiceproxy; caFile: where spiceCa() was written.
std::optional<rdc::Connection> spiceConnection(const QByteArray& json, const std::string& name, const std::string& caFile,
                                               QString* error);
QByteArray spiceCa(const QByteArray& json); // the API escapes its newlines

// POST …/vncproxy websocket=1, or …/termproxy
struct VncTicket { int port = 0; std::string ticket, password, user; };
std::optional<VncTicket> parseVncProxy(const QByteArray& json, QString* error);
// termproxy over vncwebsocket, as Proxmox's xterm.js: "user:ticket\n" first, then these
QByteArray termInput(const QByteArray& bytes);
QByteArray termResize(int cols, int rows);
bool usesSpice(const QByteArray& statusJson); // GET …/status/current
QString errorText(const QByteArray& json);
QByteArray formBody(const QUrlQuery& query); // as Proxmox reads a form: "+" is a space there, ";" splits as "&"

// GET …/config (pending changes applied); node: its limits
std::optional<VmSettings> guestSettings(const QByteArray& configJson, bool container, const Node& node, QString* error);
// PUT …/config, from was to now; empty if nothing changed
QUrlQuery settingsChange(const QByteArray& configJson, const VmSettings& was, const VmSettings& now);
QStringList pendingKeys(const QByteArray& json);  // GET …/pending
QStringList storageNames(const QByteArray& json); // GET /nodes/{node}/storage
QStringList volumeIds(const QByteArray& json);    // GET …/storage/{storage}/content
std::vector<VmSnapshot> parseSnapshots(const QByteArray& json); // GET …/snapshot, oldest first
// GET /nodes/{node}/tasks/{upid}/status: false while it runs; error: why it failed
bool taskEnded(const QByteArray& json, QString* error);

// GET …/pending: each config key with what waits for the next start
struct ConfigRow {
    QString key, value, pending;
    bool hasValue = false, hasPending = false, deleting = false;
    QString shown() const { return hasPending ? pending : value; }
};
std::vector<ConfigRow> configRows(const QByteArray& json, QString* digest);
// the web UI's Hardware or Options rows, in its order; Options adds the usual ones not set
std::vector<ConfigRow> pageRows(const std::vector<ConfigRow>& rows, bool container, bool options);
bool isDisk(const ConfigRow& row);                                                      // a disk, not a CD/DVD drive
QString freeKey(const std::vector<ConfigRow>& rows, const QString& prefix, int count); // empty if all are taken
// a property string, "virtio=BC:24:11:0:0:1,bridge=vmbr0,firewall=1": in order, a bare item with an empty name
using Props = QList<std::pair<QString, QString>>;
Props splitProps(const QString& text);
QString joinProps(const Props& props);
QString prop(const Props& props, const QString& name);
void setProp(Props& props, const QString& name, const QString& value); // empty removes it
QStringList bridgeNames(const QByteArray& json);                       // GET /nodes/{node}/network?type=any_bridge
struct Storage {
    QString name, type;
    long long avail = 0;
};
std::vector<Storage> parseStorages(const QByteArray& json);                                        // GET /nodes/{node}/storage
QString newDisk(const Storage& storage, int gib, const QString& mountPath); // a VM's disk, or a container's mount point
struct HostDevice {
    QString id, text;
};
std::vector<HostDevice> usbDevices(const QByteArray& json); // GET /nodes/{node}/hardware/usb: vendor:product, no hubs
std::vector<HostDevice> pciDevices(const QByteArray& json); // GET /nodes/{node}/hardware/pci

} // namespace proxmox
