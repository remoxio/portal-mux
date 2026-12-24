#pragma once

#include "app/GuestTab.h"

#include <QPointer>

class ProxmoxClient;

// A node's tab, as the web UI's node pages: Summary, Network, Storage, Disks, Updates, System Log, Task History, Firewall.
// With no node, the datacenter's: Summary, Storage, Task History, Firewall.
class ProxmoxNode : public GuestTab {
    Q_OBJECT
public:
    ProxmoxNode(ProxmoxClient* client, const QString& node, QWidget* parent = nullptr);
    QString name() const;

private:
    QWidget* nodeSummary();
    QWidget* datacenterSummary();

    QPointer<ProxmoxClient> client_;
    QString node_;
};
