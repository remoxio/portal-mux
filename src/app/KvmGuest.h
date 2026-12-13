#pragma once

#include "app/DomainXml.h"
#include "app/GuestTab.h"
#include "app/LibvirtVms.h"

#include <QDomDocument>
#include <QPointer>

#include <functional>

class KvmOverview;
class QPlainTextEdit;
class QPushButton;
class QTreeWidget;
namespace proxmox::form {
class Window;
}

// A libvirt VM's tab, its pages as virt-manager's details: Overview, Console, Serial Console, Hardware, Options, Snapshots, XML.
// Changes go to its persistent definition, and while it runs to the running VM where libvirt can: the rest waits for its next start, in orange.
class KvmGuest : public GuestTab {
    Q_OBJECT
public:
    // MakeConsole's which: "" its display, "serial" its serial console
    KvmGuest(LibvirtVms* host, std::string uuid, MakeConsole makeConsole, QWidget* parent = nullptr);
    QString name() const;
    const std::string& uuid() const { return uuid_; }

protected:
    void shown() override;

private:
    struct Page {
        QString id; // "hardware", "options"
        QWidget* widget = nullptr;
        QTreeWidget* table = nullptr;
        QPushButton *add = nullptr, *remove = nullptr, *edit = nullptr, *xml = nullptr, *disk = nullptr;
        std::vector<domxml::Row> rows; // gone: index -1, removed at its next start
    };
    void addPage(const QString& id, const QString& title, const char* icon);
    Page& page();
    const domxml::Row* selected(const Page& p) const;
    void load(); // both definitions, then the tables
    void fill();
    void updateButtons();
    bool active() const; // running, paused…: a live definition apart from the persistent one
    QDomElement root() const { return doc_.documentElement(); }
    QDomElement element(const QString& id) const; // in the persistent definition
    void warn(const QString& text);

    // persistent: `change` on a fresh copy; then `live` while it runs, its failure leaving the change for the next start
    using Change = std::function<void(QDomElement domain)>;
    bool save(const Change& change, const std::function<QString()>& live = {});
    bool saveDevice(const QString& id, const QDomElement& device, bool hotplug = true); // id empty: added
    void edit();
    void remove();
    void editXml(); // the selected device's
    void resizeDisk();

    // Hardware (KvmHardware.cpp)
    void editProcessors();
    void editMemory();
    void editDisk(const QString& id); // empty: a new one
    void editNet(const QString& id);
    void editInput(const QString& id);
    void editGraphics(const QString& id);
    void editSound(const QString& id);
    void editChar(const QString& id, const QString& tag); // serial, parallel, console, channel
    void addHostDevice(const QString& type);              // usb, pci
    void editHostDevice(const QString& id);
    void addRedirect();
    void editVideo(const QString& id);
    void editWatchdog(const QString& id);
    void editController(const QString& id);
    void editFilesystem(const QString& id);
    void editSmartcard(const QString& id);
    void editTpm(const QString& id);
    void editRng(const QString& id);
    void editPanic(const QString& id);
    void editVsock(const QString& id);
    std::vector<proxmox::GridRow> volumes(bool isos) const; // the host pools' ISO images, or their other volumes

    // Options
    void editName();
    void editText(const QString& id); // title, description
    void editAutostart();
    void editBoot();
    void editBootMenu();
    void editFirmware();
    void editMachine();
    void editOs();
    void editFeatures();
    void editClock();
    void editLifecycle(const QString& id);
    void editKernel();

    QPointer<LibvirtVms> host_;
    std::string uuid_;
    QDomDocument doc_, live_; // live: empty while it is off
    bool autostart_ = false;
    std::vector<Page> pages_;
    KvmOverview* overview_;
    QPlainTextEdit* xml_; // the XML page
    QPushButton *applyXml_, *resetXml_;
    QString shownXml_;
    QString liveNote_; // why the last change waits for its next start
};
