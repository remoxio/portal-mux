#pragma once

#include "app/Proxmox.h"

#include <QDomElement>
#include <QPointer>
#include <QTimer>
#include <QWidget>

#include <deque>
#include <optional>

class AddressLines;
class LibvirtVms;
class QGroupBox;
class QLabel;
class QTextBrowser;
class RrdChart;
class UsageBar;

// A libvirt VM's Overview: its status and definition as virt-manager's Overview and OS information,
// its guest agent's addresses, and graphs of CPU, memory, disk and network use since the tab opened.
class KvmOverview : public QWidget {
    Q_OBJECT
public:
    KvmOverview(LibvirtVms* host, std::string uuid, QWidget* parent = nullptr);
    void setDefinition(const QDomElement& domain, bool autostart);

signals:
    void editDescription();

protected:
    void showEvent(QShowEvent* event) override;

private:
    void sample(); // every 2 s while the tab is open
    void askAgent();

    QPointer<LibvirtVms> host_;
    std::string uuid_;
    QGroupBox* box_;
    QLabel *status_, *uuidLabel_, *hypervisor_, *arch_, *emulator_, *chipset_, *firmware_, *autostart_, *cpu_, *memory_, *hostname_, *os_;
    UsageBar *cpuBar_, *memoryBar_;
    AddressLines* addresses_;
    QTextBrowser* description_;
    std::vector<RrdChart*> charts_;
    QTimer timer_;
    int ticks_ = 0;
    bool asking_ = false;
    struct Last {
        qint64 at = 0; // ms
        unsigned long long cpuTime = 0;
        long long read = 0, written = 0, received = 0, sent = 0;
    };
    std::optional<Last> last_;
    proxmox::Rrd rrd_; // its samples, 30 minutes of them
};
