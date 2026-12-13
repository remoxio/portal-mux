#pragma once

#include "app/Proxmox.h"

#include <QPointer>
#include <QWidget>

class ProxmoxClient;
class QLabel;
class QPushButton;
class QTimer;
class QTreeWidget;

// A guest's Task History page, as the web UI's: its tasks on its node, newest first; View shows one's log and status.
class ProxmoxTasks : public QWidget {
    Q_OBJECT
public:
    ProxmoxTasks(ProxmoxClient* client, proxmox::Guest guest, QWidget* parent = nullptr);
    static QString describe(const QString& type, const QString& id, bool container); // "VM 100 - Start"

protected:
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private:
    void load();
    void view();

    QPointer<ProxmoxClient> client_;
    proxmox::Guest guest_;
    QTreeWidget* list_;
    QLabel* note_;
    QPushButton* view_;
    QTimer* timer_;
};

// The web UI's task viewer: Output (followed while it runs), Status, Stop.
void showTask(ProxmoxClient* client, const QString& node, const QString& upid, const QString& title, QWidget* parent);
