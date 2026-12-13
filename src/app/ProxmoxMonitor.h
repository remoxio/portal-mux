#pragma once

#include "app/Proxmox.h"

#include <QPointer>
#include <QWidget>

class ProxmoxClient;
class QLineEdit;
class QPlainTextEdit;

// A VM's Monitor page, as the web UI's: QEMU monitor commands and their answers; Up and Down go through the ones sent.
class ProxmoxMonitor : public QWidget {
    Q_OBJECT
public:
    ProxmoxMonitor(ProxmoxClient* client, proxmox::Guest guest, QWidget* parent = nullptr);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void send();

    QPointer<ProxmoxClient> client_;
    proxmox::Guest guest_;
    QPlainTextEdit* output_;
    QLineEdit* input_;
    QStringList history_;
    qsizetype at_ = 0; // in history_; its size: a new line
};
