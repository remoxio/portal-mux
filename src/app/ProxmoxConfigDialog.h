#pragma once

#include "app/Proxmox.h"

#include <QDialog>
#include <QPointer>

class ProxmoxClient;
class QComboBox;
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
    void editMemory();
    void editProcessors();
    void editDisk(const proxmox::ConfigRow& row);
    void editCd(const proxmox::ConfigRow& row);
    void editMount(const proxmox::ConfigRow& row);
    void editUsb(const proxmox::ConfigRow* row);
    void editPci(const proxmox::ConfigRow* row);
    void editSerial(const proxmox::ConfigRow* row);
    void editAudio();
    void editRng();
    void editDisplay();
    void editMachine();
    void editStartup();
    void editBoot();
    void editHotplug();
    void editAgent();
    void editSpice();
    void editFeatures();
    void editNumber(const proxmox::ConfigRow& row, int min, int max, int fallback);
    void editChoice(const proxmox::ConfigRow& row, const QList<std::pair<QString, QString>>& items); // the first is the default
    QList<std::pair<QString, QString>> choices(const QString& key) const;
    void addStateDisk(bool tpm); // the EFI disk or the TPM state
    void attach(const proxmox::ConfigRow& row);
    void addDisk();
    void addCd();
    void resizeDisk();
    void remove();
    void revert();
    QString valueOf(const QString& key) const;                 // with what waits for the next start; empty if not set
    void save(const QList<std::pair<QString, QString>>& keys); // those changed; an empty value: its default
    QComboBox* storageBox() const;
    proxmox::Node host() const;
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
    QStringList isos_;
    std::vector<proxmox::HostDevice> usb_, pci_;
    bool listsLoaded_ = false, working_ = false;
    QTreeWidget* table_;
    QLabel* note_;
    QPushButton *add_ = nullptr, *edit_, *resize_ = nullptr, *remove_ = nullptr, *revert_;
};
