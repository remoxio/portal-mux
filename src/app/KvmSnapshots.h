#pragma once

#include "app/VmSettings.h"

#include <QPointer>
#include <QWidget>

class LibvirtVms;
class QLabel;
class QPushButton;
class QTreeWidget;

// A libvirt VM's Snapshots page, as Proxmox's: Take Snapshot, Rollback, Edit, Remove.
class KvmSnapshots : public QWidget {
    Q_OBJECT
public:
    KvmSnapshots(LibvirtVms* host, std::string uuid, QWidget* parent = nullptr);

protected:
    void showEvent(QShowEvent* event) override;

private:
    void load();
    void updateButtons();
    void take();
    void rollback();
    void edit();
    void remove();
    void run(SnapshotOp op, const VmSnapshot& snapshot, const QString& doing);
    bool running() const;
    const VmSnapshot* selected() const;

    QPointer<LibvirtVms> host_;
    std::string uuid_;
    bool working_ = false;
    std::vector<VmSnapshot> snapshots_;
    QTreeWidget* list_;
    QLabel* note_;
    QPushButton *take_, *rollback_, *edit_, *remove_;
};
