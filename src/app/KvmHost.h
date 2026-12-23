#pragma once

#include "app/GuestTab.h"
#include "app/Proxmox.h"

#include <QPointer>
#include <QTimer>

#include <map>
#include <optional>

class LibvirtVms;
class QLabel;
class QPushButton;
class QTreeWidget;
class RrdChart;
class UsageBar;

// A libvirt host's tab, as virt-manager's connection details: Summary, Virtual Networks, Storage.
class KvmHost : public GuestTab {
    Q_OBJECT
public:
    explicit KvmHost(LibvirtVms* host, QWidget* parent = nullptr);
    QString name() const;

protected:
    void shown() override { load(); } // what changed elsewhere

private:
    QWidget* summaryPage();
    QWidget* networksPage();
    QWidget* storagePage();
    QTreeWidget* interfaces_ = nullptr;
    void sample(); // every 2 s
    void load();   // networks, pools, volumes
    void fillVolumes();
    void updateButtons();
    QString selectedNetwork() const;
    QString selectedPool() const;
    QString selectedVolume() const; // its path
    void warn(const QString& text);
    void run(const QString& error); // reloads; a dialog for an error
    void addNetwork();
    void addPool();
    void addVolume();
    void resizeVolume();
    void deleteVolume();
    void deletePool();
    void editXml(bool network);

    QPointer<LibvirtVms> host_;
    QLabel *hostname_, *uri_, *hypervisor_, *libvirt_, *model_, *cpus_, *memory_, *cpu_, *used_;
    UsageBar *cpuBar_, *usedBar_;
    std::vector<RrdChart*> charts_;
    QTimer timer_;
    struct Last {
        unsigned long long busy = 0, total = 0;
    };
    std::optional<Last> last_;
    proxmox::Rrd rrd_;
    std::map<QString, QStringList> users_; // a volume's path: the VMs whose definitions use it

    QTreeWidget *networks_, *pools_, *volumes_;
    QPushButton *netStart_, *netStop_, *netDelete_, *netAutostart_, *netXml_;
    QPushButton *poolStart_, *poolStop_, *poolDelete_, *poolAutostart_, *poolXml_, *poolRefresh_;
    QPushButton *volAdd_, *volResize_, *volDelete_;
};
