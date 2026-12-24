#pragma once

#include "app/Proxmox.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <QWidget>

#include <functional>
#include <optional>

class ProxmoxClient;
class QComboBox;
class QPlainTextEdit;
class QPushButton;
class QTabWidget;
class QTimer;
class QTreeWidget;
class QTreeWidgetItem;
class QUrlQuery;

// A Firewall page, as the web UI's: a guest's Rules, Options, Alias, IPSet and Log; a node's (guest with no type) Rules, Options and Log;
// the datacenter's (no node) Rules with its security groups', Options, Alias and IPSet.
class ProxmoxFirewall : public QWidget {
    Q_OBJECT
public:
    ProxmoxFirewall(ProxmoxClient* client, proxmox::Guest guest, QWidget* parent = nullptr);

protected:
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private:
    QString path(const QString& rest = {}) const; // "/nodes/<node>/<type>/<vmid>/firewall/<rest>"
    // a change; errors in a box, then failed if given, else after
    void send(const QByteArray& method, const QString& rest, const QUrlQuery& form, std::function<void()> after, std::function<void()> failed = {});
    void get(const QString& rest, std::function<void(const QJsonArray&)> done, QTreeWidget* list = nullptr); // list: shows a failure
    void loadAll();
    void loadRefs(); // aliases and IP sets for Source and Destination
    void updateButtons();

    void loadRules();
    void editRule(bool create, bool copy = false, const QJsonObject& draft = {}); // draft: what was typed, after a refusal
    void editGroupRule(bool create);
    void removeRule();
    void moveRule(int by);
    void toggleRule(QTreeWidgetItem* item);
    std::optional<QJsonObject> rule() const;

    void loadOptions();
    void editOption();

    void loadAliases();
    void editAlias(bool create);
    void removeAlias();

    void loadSets();
    void loadEntries();
    void editSet(bool create);
    void removeSet();
    void editEntry(bool create);
    void removeEntry();

    void loadLog(int start = -1); // -1: the newest lines
    void addGroup();
    void removeGroup();

    QPointer<ProxmoxClient> client_;
    proxmox::Guest guest_;
    bool loaded_ = false;
    QJsonArray rules_, aliases_, sets_, entries_;
    QJsonObject options_;
    std::vector<proxmox::GridRow> refs_, macros_, groups_; // for Source and Destination, Macro, Security Group
    QTabWidget* tabs_;
    QTreeWidget *rulesList_, *optionsList_, *aliasesList_, *setsList_, *entriesList_;
    QPushButton *editRule_, *copyRule_, *removeRule_, *upRule_, *downRule_, *editOption_, *editAlias_, *removeAlias_;
    QPushButton *editSet_, *removeSet_, *addEntry_, *editEntry_, *removeEntry_;
    QPlainTextEdit* log_;
    QString rulesPath_ = QStringLiteral("rules"); // or a security group's, "groups/<name>"
    QComboBox* groupPick_ = nullptr;
    QPushButton *insertGroup_, *removeGroup_ = nullptr;
    QTimer* logTimer_;
};
