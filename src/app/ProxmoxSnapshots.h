#pragma once

#include "app/Proxmox.h"
#include "app/VmSettings.h"

#include <QPointer>
#include <QWidget>

class ProxmoxClient;
class QLabel;
class QPushButton;
class QTreeWidget;

// A guest's Snapshots page, as the web UI's: Take Snapshot, Rollback, Edit, Remove.
class ProxmoxSnapshots : public QWidget {
    Q_OBJECT
public:
    ProxmoxSnapshots(ProxmoxClient* client, proxmox::Guest guest, QWidget* parent = nullptr);

protected:
    void showEvent(QShowEvent* event) override;

private:
    void load();
    void updateButtons();
    void take();
    void rollback();
    void edit();
    void remove();
    void run(const QByteArray& method, const QString& path, const QUrlQuery& form, const QString& doing);
    bool running() const;
    const VmSnapshot* selected() const;
    QString path(const QString& tail = {}) const; // ".../snapshot[/tail]"

    QPointer<ProxmoxClient> client_;
    proxmox::Guest guest_;
    bool container_, loaded_ = false, working_ = false;
    std::vector<VmSnapshot> snapshots_;
    QTreeWidget* list_;
    QLabel* note_;
    QPushButton *take_, *rollback_, *edit_, *remove_;
};
