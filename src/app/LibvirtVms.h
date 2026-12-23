#pragma once

#include "app/Proxmox.h"
#include "app/VmSettings.h"
#include "core/Connection.h"
#include "core/Session.h"

#include <QObject>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// One libvirt host's VMs, kept current by its events; reconnects every 5 s
class LibvirtVms : public QObject {
    Q_OBJECT

public:
    enum class State { Running, Paused, ShuttingDown, ShutOff, Saved, Crashed, Suspended, Other };
    enum class Action { Start, Shutdown, Reboot, Reset, ForceOff, Pause, Resume, Save };
    struct Vm {
        std::string uuid, name;
        State state = State::Other;
        std::optional<rdc::Connection> display;
    };

    LibvirtVms(QString name, std::string uri, QObject* parent = nullptr);
    ~LibvirtVms() override;

    const std::vector<Vm>& vms() const { return vms_; }
    const Vm* vm(const std::string& uuid) const; // null if not listed; invalid after the next refresh
    std::vector<rdc::Connection> connections() const;
    bool connected() const;
    bool readOnly() const; // no permission to change anything: listed only
    bool connecting() const;
    QString uri() const;
    const QString& name() const { return name_; }
    bool remote() const;
    QString lastError() const; // why it isn't connected

    static bool allowed(Action action, State state);
    std::unique_ptr<rdc::TerminalSession> serialConsole(const std::string& uuid, rdc::TerminalListener& listener) const; // null: unreachable
    // Asynchronous; new state via changed(), errors via failed()
    void control(const std::string& uuid, Action action);
    // Its definition: as it runs (live) or as its next start uses it; with its display password
    QString domainXml(const std::string& uuid, bool live, QString& error) const;
    QString define(const QString& xml); // a persistent definition, a new VM's too; the error, empty if done
    enum class DeviceOp { Attach, Detach, Update };
    QString liveDevice(const std::string& uuid, DeviceOp op, const QString& xml); // the running VM's alone
    QString setLiveCpus(const std::string& uuid, int count);
    QString setLiveMemory(const std::string& uuid, long long kib);
    QString setMetadata(const std::string& uuid, bool description, const QString& text); // or its title; live too while it runs
    bool autostart(const std::string& uuid) const;
    QString setAutostart(const std::string& uuid, bool on);
    QString rename(const std::string& uuid, const QString& name);
    QString undefine(const std::string& uuid); // forced off first; with its snapshots' metadata, managed save and NVRAM
    // copies of pool volumes in their pools, each named as given; off the UI thread, `done` on it with the error and the new paths
    void cloneVolumes(const std::vector<std::pair<QString, QString>>& sources, std::function<void(const QString&, const QStringList&)> done);
    QString hostArch() const; // its CPU's, as libvirt's capabilities say
    QString capabilities() const;
    QString domainCapabilities(const QString& emulator, const QString& arch, const QString& machine, const QString& type) const;
    struct Host {
        int cpus = 0;
        long long memoryKiB = 0;
        QString hostname, model, hypervisor, libvirt; // hypervisor: "QEMU 10.1.0"
    };
    struct Usage {
        unsigned long long busy = 0, total = 0; // ns of all its CPUs
        long long memoryKiB = 0, usedKiB = -1;  // used: without buffers and cache
    };
    std::optional<Usage> usage() const;
    Host host() const;
    struct Volume {
        QString name, path, format;
        long long capacity = 0, allocation = 0;
    };
    struct Pool {
        QString name, type, path;
        bool active = false, autostart = false;
        long long capacity = 0, allocation = 0, available = 0;
        std::vector<Volume> volumes;
    };
    std::vector<Pool> pools() const; // refreshed, with their volumes
    QString createVolume(const QString& pool, const QString& name, long long bytes, const QString& format, QString& path);
    QString resizeVolume(const QString& path, long long bytes);
    QString deleteVolume(const QString& path);
    QString resizeLiveDisk(const std::string& uuid, const QString& target, long long bytes);
    QStringList networks() const; // its virtual networks
    struct Network {
        QString name, mode, device, bridge, ip, dhcp, domain; // mode: nat, route, open, bridge…, "" isolated
        bool active = false, autostart = false, persistent = true;
    };
    std::vector<Network> networkList() const;
    struct Interface {
        QString name, type, mac, addresses, members; // members: a bridge's or bond's interfaces
        bool active = false;
    };
    std::vector<Interface> interfaceList() const; // the host's own
    enum class ObjectOp { Start, Stop, Delete, DeleteWithStorage, Autostart, NoAutostart };
    QString network(const QString& name, ObjectOp op);
    QString pool(const QString& name, ObjectOp op); // DeleteWithStorage: its directory too, when empty
    QString networkXml(const QString& name, QString& error) const;
    QString poolXml(const QString& name, QString& error) const;
    QString defineNetwork(const QString& xml, bool start); // started and autostarted, as virt-manager does
    QString definePool(const QString& xml, bool start);    // built (its directory made) first
    QStringList bridges() const;  // the host's bridges; none if libvirt can't tell
    struct HostDevice {
        QString type;  // "usb", "pci"
        QString key;   // vendor:product, or a PCI address: as hostdevs name them
        QString title; // "001:004 Logitech, Inc. Unifying Receiver"
        QString xml;   // a <hostdev> of it
    };
    std::vector<HostDevice> hostDevices() const;
    struct Stats {
        unsigned long long cpuTime = 0; // ns
        int cpus = 0;
        long long memoryKiB = 0, maxMemoryKiB = 0, usedKiB = -1; // used: as the guest sees it, -1 unknown
        long long read = 0, written = 0, received = 0, sent = 0;   // bytes since it started
    };
    std::optional<Stats> stats(const std::string& uuid) const;
    struct GuestInfo {
        QString hostname, os, kernel, timezone, error; // error: no guest agent
        std::vector<proxmox::GuestNic> nics; // the agent's, else DHCP leases
    };
    void guestInfo(const std::string& uuid, std::function<void(const GuestInfo&)> done) const; // off the UI thread
    std::vector<VmSnapshot> snapshots(const std::string& uuid, QString& error) const; // oldest first
    // Off the UI thread; `done` on it with the error, empty if done
    void snapshot(const std::string& uuid, SnapshotOp op, const VmSnapshot& snapshot, std::function<void(const QString&)> done);

signals:
    void changed();
    void failed(const QString& uuid, const QString& name, const QString& message);

private:
    struct Worker;
    struct Domain;
    std::unique_ptr<Worker> worker_;
    QString name_;
    std::vector<Vm> vms_;
};
