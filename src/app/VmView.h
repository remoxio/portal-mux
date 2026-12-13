#pragma once

#include "app/GuestTab.h"
#include "app/LibvirtVms.h"
#include "app/VmConsole.h"

#include <QWidget>

#include <functional>
#include <map>
#include <vector>

class Folding;
class KvmGuest;
class QAction;
class QLabel;
class QLineEdit;
class QSettings;
class QTreeWidget;

// KVM view: local libvirt VMs with state and CPU graph
class VmView : public QWidget {
    Q_OBJECT

public:
    explicit VmView(QSettings* settings, QWidget* parent = nullptr);

    QList<QAction*> titleActions() const;
    // its display's page, or with serial its serial console's
    VmConsole* console(LibvirtVms* host, const std::string& uuid, VmConsole::Open openDisplay, bool serial = false);
    KvmGuest* guestTab(LibvirtVms* host, const std::string& uuid, GuestTab::MakeConsole makeConsole); // with its power buttons

    static QString stateText(LibvirtVms::State state);
    void reloadServers(); // after Settings → SSH Servers changed

signals:
    void openRequested(LibvirtVms* host, const std::string& uuid);
    void hostRequested(LibvirtVms* host); // its tab: Summary, Virtual Networks, Storage
    void message(const QString& text);
    void vmsChanged();

private:
    void rebuild();
    void updateActions();
    LibvirtVms* selectedHost() const; // of the selected VM or host row
    const LibvirtVms::Vm* selected() const;
    using Target = std::function<std::pair<LibvirtVms*, const LibvirtVms::Vm*>()>;
    struct Actions {
        QAction *open, *start, *pause, *shutdown, *reboot, *save, *forceOff, *reset, *clone, *remove;
    };
    Actions makeActions(QObject* owner, const Target& target); // for the selected row, or one VM's tab
    void updateActions(const Actions& a, LibvirtVms* host, const LibvirtVms::Vm* vm) const;
    void act(LibvirtVms* host, const LibvirtVms::Vm& vm, LibvirtVms::Action action);
    LibvirtVms* addHost(const QString& name, const std::string& uri);
    void putHost(LibvirtVms* old, const QString& name, const std::string& uri, const QString& server); // old null: a new one
    void editHost(LibvirtVms* host); // null: a new one
    void removeHost(LibvirtVms* host, bool ask = true);
    void save() const;
    void openWhenListed(LibvirtVms* host, const std::string& uuid); // a new VM's tab, once its host lists it

    QSettings* settings_;
    std::vector<LibvirtVms*> hosts_; // this computer first, if local_
    std::map<const LibvirtVms*, QString> servers_; // hosts on a server of Settings → SSH Servers: its id
    bool local_ = true;
    QTreeWidget* tree_;
    QLabel* note_; // no hosts yet
    Folding* folding_;
    Actions actions_; // the selected row's
    QLineEdit* search_;
    QAction *addHost_, *editHost_, *removeHost_, *newVm_, *openHost_, *hideStopped_, *filter_, *more_;
};
