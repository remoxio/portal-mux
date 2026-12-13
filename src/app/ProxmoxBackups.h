#pragma once

#include "app/Proxmox.h"

#include <QPointer>
#include <QWidget>

class ProxmoxClient;
class QComboBox;
class QLabel;
class QPushButton;
class QTreeWidget;

// A guest's Backup page, as the web UI's: its backups on a storage, Backup now, Restore and the rest.
class ProxmoxBackups : public QWidget {
    Q_OBJECT
public:
    ProxmoxBackups(ProxmoxClient* client, proxmox::Guest guest, QWidget* parent = nullptr);

protected:
    void showEvent(QShowEvent* event) override;

private:
    void load();
    void updateButtons();
    void backupNow();
    void restore();
    void showConfig();
    void editNotes();
    void toggleProtection();
    void remove();
    // a change; a task's answer is waited for; then the list again
    void run(const QByteArray& method, const QString& path, const QUrlQuery& form, const QString& doing);
    void setBusy(const QString& text);
    const proxmox::Backup* selected() const;
    QString contentPath(const proxmox::Backup& b) const; // "/nodes/<node>/storage/<storage>/content/<volid>"
    bool pbs() const;

    QPointer<ProxmoxClient> client_;
    proxmox::Guest guest_;
    bool container_, loaded_ = false, working_ = false;
    std::vector<proxmox::Storage> storages_, targets_; // with backups; for a restore's disks
    std::vector<proxmox::Backup> backups_;
    QComboBox* storage_;
    QTreeWidget* list_;
    QLabel* note_;
    QPushButton *backup_, *restore_, *config_, *notes_, *protect_, *remove_;
};
