#pragma once

#include "app/Proxmox.h"

#include <QWidget>
#include <QPointer>

#include <functional>

class ProxmoxClient;
class ProxmoxSummary;
class QAction;
class QComboBox;
class QLabel;
class QListWidget;
class QPushButton;
class QSpinBox;
class QStackedWidget;
class QTreeWidget;
namespace proxmox::form {
class Window;
}

// A guest's tab, its pages as the web UI's: Summary, Console, a VM's Hardware, Cloud-Init and Options (a container's Resources,
// Network, DNS and Options), Backup, Snapshots, Firewall. What waits for the next start in orange.
class ProxmoxSettings : public QWidget {
    Q_OBJECT
public:
    // when a console page is first shown: serial "" its screen, "serial0" that port's terminal; null: none
    using MakeConsole = std::function<QWidget*(ProxmoxSettings* tab, const QString& serial)>;
    ProxmoxSettings(ProxmoxClient* client, proxmox::Guest guest, MakeConsole makeConsole, QWidget* parent = nullptr);
    QString name() const { return QString::fromStdString(guest_.name); }
    void showConsole();
    bool consoleShown() const;
    QWidget* shownConsole() const; // the console on the shown page, once made
    void setFullScreen(bool on); // its console alone

signals:
    void pageChanged();

private:
    struct Page {
        QString id;
        QWidget* widget = nullptr;
        QTreeWidget* table = nullptr;
        QPushButton *add = nullptr, *remove = nullptr, *edit = nullptr, *disk = nullptr, *revert = nullptr, *regenerate = nullptr;
        QAction *resize = nullptr, *reassign = nullptr;
        std::vector<proxmox::Item> items;
    };
    struct Slot { // a new drive's bus and number
        QWidget* widget;
        QComboBox* bus;
        QSpinBox* number;
        QString key() const;
    };
    void addPage(const QString& id, const QString& title, const char* icon);
    void addWidgetPage(const QString& title, const char* icon, QWidget* widget);
    Page& page();
    const proxmox::Item* itemOf(const Page& p) const;
    void load();
    void fill();
    void updateButtons();
    void edit();
    void remove();
    void revert();

    void editMemory();
    void editProcessors();
    void editDisk(const QString& key); // empty: a new one; unusedN: attach it
    void editCd(const QString& key);   // empty: a new drive
    void addCloudInit();
    void editNet(const QString& key); // empty: a new one
    void editIpConfig(const QString& key);
    void editUsb(const QString& key);
    void editPci(const QString& key);
    void editSerial(const QString& key);
    void editAudio();
    void editRng();
    void addStateDisk(bool tpm);        // the EFI disk or the TPM state
    void editMount(const QString& key); // a container's; empty: a new one
    void editDisplay();
    void editMachine();
    void editStartup();
    void editBoot();
    void editHotplug();
    void editAgent();
    void editSpice();
    void editFeatures();
    void editSmbios();
    void editDns();
    void editSshKeys();
    void editPassword();
    void editBool(const QString& key);
    void editNumber(const QString& key, int min, int max, int fallback);
    void editChoice(const QString& key);
    void editText(const QString& key);
    void resizeDisk();
    void moveDisk();
    void reassignDisk(); // to another guest on its node
    void regenerate();

    Slot slot(proxmox::form::Window& window, const QStringList& buses, const QString& bus);
    std::vector<proxmox::GridRow> isosOn(const QString& storage) const;
    QString cloudInitDrive() const; // its key
    QList<std::pair<QString, QString>> choices(const QString& key) const;
    const proxmox::ConfigRow* rowOf(const QString& key) const;
    QString valueOf(const QString& key) const;                 // with what waits for the next start; empty if not set
    void save(const QList<std::pair<QString, QString>>& keys); // those changed; an empty value: its default
    void change(QUrlQuery form);                               // a VM's as a task, a container's at once
    void call(const QByteArray& method, const QString& rest, QUrlQuery form, bool task, bool guarded = true); // guarded: refused if changed meanwhile
    void busy(const QString& text);
    void warn(const QString& text);
    QString title(const QString& key) const;
    QString shown(const proxmox::Item& item) const;
    proxmox::Node host() const;

    QPointer<ProxmoxClient> client_;
    proxmox::Guest guest_;
    bool container_;
    std::vector<proxmox::ConfigRow> all_;
    QString digest_;
    QStringList bridges_;
    std::vector<proxmox::Storage> storages_, isoStorages_;
    std::vector<proxmox::GridRow> isos_, usb_, usbPorts_, pci_, cpus_, machines_;
    bool working_ = false;
    std::vector<Page> pages_;
    ProxmoxSummary* summary_ = nullptr;
    QListWidget* rail_;
    QWidget* railBox_;
    QStackedWidget* stack_;
    QWidget* consolePage_ = nullptr;
    QWidget* serialPage_ = nullptr; // a VM's with a serial port
    QString serialPort_;
    void addSerialPage();
    MakeConsole makeConsole_;
    QLabel* note_;
};
