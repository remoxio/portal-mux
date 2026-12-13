#pragma once

#include "app/Proxmox.h"

#include <QPointer>
#include <QWidget>

class ProxmoxClient;
class QLabel;
class QPushButton;
class QTreeWidget;

// A guest's Permissions page, as the web UI's: the roles given on /vms/<id>; Add a group's, user's or API token's, Remove.
class ProxmoxPermissions : public QWidget {
    Q_OBJECT
public:
    ProxmoxPermissions(ProxmoxClient* client, proxmox::Guest guest, QWidget* parent = nullptr);

protected:
    void showEvent(QShowEvent* event) override;

private:
    enum class Kind { Group, User, Token };
    void load();
    void add(Kind kind);
    void remove();
    void change(const QUrlQuery& form);
    QString path() const { return QStringLiteral("/vms/%1").arg(guest_.vmid); }

    QPointer<ProxmoxClient> client_;
    proxmox::Guest guest_;
    QTreeWidget* list_;
    QLabel* note_;
    QPushButton* remove_;
};
