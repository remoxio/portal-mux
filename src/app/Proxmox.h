#pragma once

#include "app/VmSettings.h"
#include "core/Connection.h"

#include <QByteArray>
#include <QHash>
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
    std::string lock; // "suspended": hibernated, Start resumes it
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
void addItem(QUrlQuery& query, const QString& key, const QString& value); // as typed: QUrlQuery reads "%41" as an escape
QByteArray formBody(const QUrlQuery& query); // as Proxmox reads a form: "+" is a space there, ";" splits as "&"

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
// The Settings window's pages, as the web UI's: a VM's "hardware", "cloudinit", "options"; a container's "resources", "network", "dns", "options"
QString pageOf(const QString& key, bool container); // empty: not shown
struct Item {
    QString id;       // its key, or a group's: "memory", "processors", a container's "cores"
    QStringList keys; // the config keys it shows
};
std::vector<Item> pageItems(const std::vector<ConfigRow>& rows, bool container, const QString& page); // in the web UI's order, the usual ones even when not set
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
    long long avail = 0, total = 0;
};
std::vector<Storage> parseStorages(const QByteArray& json);                                        // GET /nodes/{node}/storage
QString newDisk(const Storage& storage, int gib, const QString& mountPath); // a VM's disk, or a container's mount point
bool isFileStorage(const QString& type);                                     // images as files: qcow2 and vmdk there
QString humanSize(long long bytes); // "8.00 GiB"
// a choice with a table's columns
struct GridRow {
    QString value;
    QStringList columns;
};
std::vector<GridRow> usbDevices(const QByteArray& json, bool ports); // GET /nodes/{node}/hardware/usb: vendor:product or bus-port; no hubs
std::vector<GridRow> pciDevices(const QByteArray& json);             // GET /nodes/{node}/hardware/pci
std::vector<GridRow> cpuModels(const QByteArray& json);              // GET /nodes/{node}/capabilities/qemu/cpu: model, vendor
std::vector<GridRow> machineVersions(const QByteArray& json);        // …/capabilities/qemu/machines: version, type, changes
std::vector<GridRow> isoImages(const QByteArray& json);              // GET …/storage/{storage}/content?content=iso: name, size

// GET …/rrddata: each field's values, NaN where a sample has none
struct Rrd {
    std::vector<qint64> times;
    QHash<QString, std::vector<double>> values;
};
Rrd parseRrd(const QByteArray& json);
// GET …/qemu/{vmid}/agent/network-get-interfaces or …/lxc/{vmid}/interfaces
struct GuestNic {
    QString name, mac;
    QStringList addresses; // with their prefix: "192.168.1.100/24"
};
std::vector<GuestNic> guestNics(const QByteArray& json);
QStringList defaultAddresses(const std::vector<GuestNic>& nics); // as the web UI's summary: the first two of the cards with a MAC address
// GET …/storage/{storage}/content?content=backup
struct Backup {
    QString volid, notes, format, verified;
    qint64 ctime = 0, size = 0;
    bool isProtected = false, encrypted = false;
};
std::vector<Backup> parseBackups(const QByteArray& json); // newest first
// GET …/qemu/{vmid}/migrate?target=…: what stops a migration to target, and what only warns, as the web UI words them
struct MigrateCheck {
    QStringList errors, warnings;
    bool localDisks = false; // with-local-disks=1 needed
};
MigrateCheck migrateCheck(const QByteArray& json, int vmid, const QString& target);

} // namespace proxmox
