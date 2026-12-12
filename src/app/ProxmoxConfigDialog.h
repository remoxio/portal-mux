#pragma once

#include "app/Proxmox.h"

#include <QDialog>
#include <QPointer>

class ProxmoxClient;
class QLabel;
class QPushButton;
class QTreeWidget;

// A guest's Hardware or Options, as Proxmox's web UI lists them; what waits for its next start in orange
class ProxmoxConfigDialog : public QDialog {
    Q_OBJECT
public:
    ProxmoxConfigDialog(ProxmoxClient* client, proxmox::Guest guest, bool options, QWidget* parent);

private:
    void load();
    void fill();
    const proxmox::ConfigRow* selected() const;
    void updateButtons();
    void edit();
    void editText(const proxmox::ConfigRow& row);
    void editNet(const proxmox::ConfigRow* row); // null: a new one
    void attach(const proxmox::ConfigRow& row);
    void addDisk();
    void addCd();
    void resizeDisk();
    void remove();
    void revert();
    void change(QUrlQuery form); // a VM's as a task, a container's at once
    void call(const QByteArray& method, const QString& rest, QUrlQuery form, bool task);
    void busy(const QString& text);
    void warn(const QString& text);
    QString title(const proxmox::ConfigRow& row) const;
    QString shown(const proxmox::ConfigRow& row) const;

    QPointer<ProxmoxClient> client_;
    proxmox::Guest guest_;
    bool options_, container_;
    std::vector<proxmox::ConfigRow> all_, rows_;
    QString digest_;
    QStringList bridges_;
    std::vector<proxmox::Storage> storages_;
    bool listsLoaded_ = false, working_ = false;
    QTreeWidget* table_;
    QLabel* note_;
    QPushButton *add_ = nullptr, *edit_, *resize_ = nullptr, *remove_ = nullptr, *revert_;
};
