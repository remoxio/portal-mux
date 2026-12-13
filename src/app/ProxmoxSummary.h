#pragma once

#include "app/Proxmox.h"

#include <QPointer>
#include <QTimer>
#include <QWidget>

class ProxmoxClient;
class QComboBox;
class QGroupBox;
class QLabel;
class QPushButton;
class UsageBar;
class QTextBrowser;
class RrdChart;

// A guest's Summary page, as the web UI's: status, notes and the graphs over a chosen time.
class ProxmoxSummary : public QWidget {
    Q_OBJECT
public:
    ProxmoxSummary(ProxmoxClient* client, proxmox::Guest guest, QWidget* parent = nullptr);
    void setConfig(const QString& notes, bool unprivileged); // from its config: notes are Markdown

signals:
    void editNotes();

protected:
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private:
    struct Row {
        QLabel* value = nullptr;
        UsageBar* bar = nullptr;
    };
    void refresh();
    void loadGraphs();
    void showStatus(const QByteArray& json);
    void showAddresses(const std::vector<proxmox::GuestNic>& nics, const QString& none); // none: the text without addresses
    void showNics(); // the web UI's Network Information

    QPointer<ProxmoxClient> client_;
    proxmox::Guest guest_;
    bool container_;
    QTimer timer_;
    int ticks_ = 0;
    QGroupBox* statusBox_;
    QWidget* graphs_;
    Row status_, ha_, node_, unprivileged_, cpu_, memory_, host_, swap_, disk_, ips_;
    QWidget* ipLines_; // a line with a copy button per address
    QPushButton* moreIps_;
    std::vector<proxmox::GuestNic> nics_;
    QStringList shownIps_;
    QTextBrowser* notes_;
    QComboBox* timeframe_;
    std::vector<RrdChart*> charts_;
};
