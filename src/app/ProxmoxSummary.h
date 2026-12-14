#pragma once

#include "app/Proxmox.h"

#include <QPointer>
#include <QTimer>
#include <QWidget>

class ProxmoxClient;
class QComboBox;
class QGridLayout;
class QGroupBox;
class QLabel;
class QPushButton;
class UsageBar;
class AddressLines;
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
    void resizeEvent(QResizeEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    struct Row {
        QLabel* value = nullptr;
        UsageBar* bar = nullptr;
    };
    void refresh();
    void loadGraphs();
    void showStatus(const QByteArray& json);
    void arrange(); // two columns as the web UI's when both fit, else one

    QPointer<ProxmoxClient> client_;
    proxmox::Guest guest_;
    bool container_;
    QTimer timer_;
    int ticks_ = 0;
    QGroupBox* statusBox_;
    Row status_, ha_, node_, unprivileged_, cpu_, memory_, host_, swap_, disk_, ips_;
    AddressLines* addresses_;
    QTextBrowser* notes_;
    QComboBox* timeframe_;
    std::vector<RrdChart*> charts_;
    QWidget* top_;
    QGridLayout* grid_;
    int columns_ = 0;
};
