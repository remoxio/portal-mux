#pragma once

#include "app/Proxmox.h"

#include <QJsonObject>
#include <QPointer>
#include <QWidget>

#include <optional>

class ProxmoxClient;
class QLabel;
class QPushButton;
class QTreeWidget;

// A guest's Replication page, as the web UI's: its jobs to other nodes with their state; Add, Edit, Remove, Log, Schedule now.
class ProxmoxReplication : public QWidget {
    Q_OBJECT
public:
    ProxmoxReplication(ProxmoxClient* client, proxmox::Guest guest, QWidget* parent = nullptr);

protected:
    void showEvent(QShowEvent* event) override;

private:
    void load();
    void updateButtons();
    void edit(bool create);
    void remove();
    void showLog();
    void scheduleNow();
    void send(const QByteArray& method, const QString& path, const QUrlQuery& form);
    std::optional<QJsonObject> selected() const;
    QStringList targets() const; // the other online nodes

    QPointer<ProxmoxClient> client_;
    proxmox::Guest guest_;
    std::vector<QJsonObject> jobs_;
    QTreeWidget* list_;
    QLabel* note_;
    QPushButton *add_, *edit_, *remove_, *log_, *now_;
};
