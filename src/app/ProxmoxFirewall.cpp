#include "app/ProxmoxFirewall.h"
#include "app/Prompts.h"
#include "app/ProxmoxClient.h"
#include "app/ProxmoxForm.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSplitter>
#include <QTabWidget>
#include <QTimer>
#include <QTreeWidget>
#include <QUrlQuery>
#include <QVBoxLayout>

#include <algorithm>
#include <span>

using namespace proxmox::form;

namespace {
QString text(const QJsonObject& o, const char* key)
{
    const QJsonValue v = o.value(QLatin1String(key));
    return v.isDouble() ? QString::number(v.toInteger()) : v.toString();
}

QTreeWidget* table(const QStringList& headers)
{
    auto* list = new QTreeWidget;
    list->setHeaderLabels(headers);
    list->setRootIsDecorated(false);
    list->setUniformRowHeights(true);
    list->setAllColumnsShowFocus(true);
    return list;
}

QWidget* page(QHBoxLayout* bar, QWidget* body)
{
    auto* w = new QWidget;
    auto* layout = new QVBoxLayout(w);
    layout->addLayout(bar);
    layout->addWidget(body, 1);
    return w;
}

int row(const QTreeWidget* list) { return list->indexOfTopLevelItem(list->currentItem()); }
int row(const QTreeWidget* list, const QJsonArray& shown) // -1 unless it's one of them
{
    const int i = row(list);
    return i < shown.size() ? i : -1;
}

void showError(QTreeWidget* list, const QString& error) // in place of the rows: no rights to see them, say
{
    list->clear();
    auto* item = new QTreeWidgetItem(list, {error});
    item->setFlags(Qt::NoItemFlags);
    item->setFirstColumnSpanned(true);
}

const char* const logLevels[] = {"nolog", "emerg", "alert", "crit", "err", "warning", "notice", "info", "debug"};

Items logItems()
{
    Items out;
    for (const char* l : logLevels) out << std::pair(QString::fromLatin1(l), QString::fromLatin1(l));
    return out;
}

// the VM options as the web UI lists them: key, name, default
struct Option {
    const char* key;
    const char* name;
    const char* fallback;
};
const Option guestOptions[] = {
    {"enable", QT_TRANSLATE_NOOP("ProxmoxFirewall", "Firewall"), "0"},
    {"dhcp", "DHCP", "1"},
    {"ndp", "NDP", "1"},
    {"radv", QT_TRANSLATE_NOOP("ProxmoxFirewall", "Router Advertisement"), "0"},
    {"macfilter", QT_TRANSLATE_NOOP("ProxmoxFirewall", "MAC filter"), "1"},
    {"ipfilter", QT_TRANSLATE_NOOP("ProxmoxFirewall", "IP filter"), "0"},
    {"log_level_in", "log_level_in", "nolog"},
    {"log_level_out", "log_level_out", "nolog"},
    {"policy_in", QT_TRANSLATE_NOOP("ProxmoxFirewall", "Input Policy"), "DROP"},
    {"policy_out", QT_TRANSLATE_NOOP("ProxmoxFirewall", "Output Policy"), "ACCEPT"},
};
const Option nodeOptions[] = {
    {"enable", QT_TRANSLATE_NOOP("ProxmoxFirewall", "Firewall"), "1"},
    {"nosmurfs", QT_TRANSLATE_NOOP("ProxmoxFirewall", "SMURFS filter"), "1"},
    {"tcpflags", QT_TRANSLATE_NOOP("ProxmoxFirewall", "TCP flags filter"), "0"},
    {"ndp", "NDP", "1"},
    {"log_level_in", "log_level_in", "nolog"},
    {"log_level_out", "log_level_out", "nolog"},
    {"smurf_log_level", "smurf_log_level", "nolog"},
    {"tcp_flags_log_level", "tcp_flags_log_level", "nolog"},
};
const Option datacenterOptions[] = {
    {"enable", QT_TRANSLATE_NOOP("ProxmoxFirewall", "Firewall"), "0"},
    {"ebtables", "ebtables", "1"},
    {"policy_in", QT_TRANSLATE_NOOP("ProxmoxFirewall", "Input Policy"), "DROP"},
    {"policy_out", QT_TRANSLATE_NOOP("ProxmoxFirewall", "Output Policy"), "ACCEPT"},
};
std::span<const Option> optionsOf(const proxmox::Guest& g)
{
    if (g.node.empty()) return datacenterOptions;
    if (g.type.empty()) return nodeOptions;
    return guestOptions;
}
bool isLog(const QString& key) { return key.startsWith(QLatin1String("log_")) || key.endsWith(QLatin1String("_log_level")); }
bool isBoolean(const QString& key) { return !isLog(key) && !key.startsWith(QLatin1String("policy_")); }
} // namespace

ProxmoxFirewall::ProxmoxFirewall(ProxmoxClient* client, proxmox::Guest guest, QWidget* parent)
    : QWidget(parent), client_(client), guest_(std::move(guest))
{
    auto button = [this](QHBoxLayout* bar, const QString& label, std::function<void()> run) {
        auto* b = new QPushButton(label);
        b->setAutoDefault(false);
        connect(b, &QPushButton::clicked, this, run);
        bar->addWidget(b);
        return b;
    };

    auto* rulesBar = new QHBoxLayout;
    auto* groupBar = new QHBoxLayout;
    if (guest_.node.empty()) { // the datacenter's rules, or a security group's
        groupPick_ = new QComboBox;
        groupPick_->addItem(tr("Datacenter"));
        connect(groupPick_, &QComboBox::currentIndexChanged, this, [this](int i) {
            rulesPath_ = i > 0 ? QStringLiteral("groups/") + groupPick_->itemText(i) : QStringLiteral("rules");
            updateButtons();
            loadRules();
        });
        groupBar->addWidget(new QLabel(tr("Rules of:")));
        groupBar->addWidget(groupPick_);
        button(groupBar, tr("Add &Group…"), [this] { addGroup(); });
        removeGroup_ = button(groupBar, tr("Remove G&roup"), [this] { removeGroup(); });
        groupBar->addStretch();
    }
    button(rulesBar, tr("&Add"), [this] { editRule(true); });
    copyRule_ = button(rulesBar, tr("&Copy"), [this] { editRule(true, true); });
    insertGroup_ = button(rulesBar, tr("&Insert: Security Group"), [this] { editGroupRule(true); });
    removeRule_ = button(rulesBar, tr("&Remove"), [this] { removeRule(); });
    editRule_ = button(rulesBar, tr("&Edit"), [this] { editRule(false); });
    upRule_ = button(rulesBar, tr("Move &Up"), [this] { moveRule(-1); });
    downRule_ = button(rulesBar, tr("Move &Down"), [this] { moveRule(1); });
    rulesBar->addStretch();
    rulesList_ = table({tr("#"), tr("On"), tr("Type"), tr("Action"), tr("Macro"), tr("Interface"), tr("Protocol"), tr("Source"), tr("S.Port"),
                        tr("Destination"), tr("D.Port"), tr("Log level"), tr("Comment")});
    connect(rulesList_, &QTreeWidget::itemChanged, this, &ProxmoxFirewall::toggleRule);
    connect(rulesList_, &QTreeWidget::itemActivated, this, [this] { editRule(false); });

    auto* optionsBar = new QHBoxLayout;
    editOption_ = button(optionsBar, tr("&Edit"), [this] { editOption(); });
    optionsBar->addStretch();
    optionsList_ = table({tr("Option"), tr("Value")});
    connect(optionsList_, &QTreeWidget::itemActivated, this, &ProxmoxFirewall::editOption);

    auto* aliasBar = new QHBoxLayout;
    button(aliasBar, tr("&Add"), [this] { editAlias(true); });
    removeAlias_ = button(aliasBar, tr("&Remove"), [this] { removeAlias(); });
    editAlias_ = button(aliasBar, tr("&Edit"), [this] { editAlias(false); });
    aliasBar->addStretch();
    aliasesList_ = table({tr("Name"), tr("IP/CIDR"), tr("Comment")});
    connect(aliasesList_, &QTreeWidget::itemActivated, this, [this] { editAlias(false); });

    auto* setsBar = new QHBoxLayout;
    button(setsBar, tr("&Create"), [this] { editSet(true); });
    removeSet_ = button(setsBar, tr("&Remove"), [this] { removeSet(); });
    editSet_ = button(setsBar, tr("&Edit"), [this] { editSet(false); });
    setsBar->addStretch();
    setsList_ = table({tr("IPSet"), tr("Comment")});
    connect(setsList_, &QTreeWidget::currentItemChanged, this, &ProxmoxFirewall::loadEntries);
    connect(setsList_, &QTreeWidget::itemActivated, this, [this] { editSet(false); });
    auto* entriesBar = new QHBoxLayout;
    addEntry_ = button(entriesBar, tr("A&dd"), [this] { editEntry(true); });
    removeEntry_ = button(entriesBar, tr("Remo&ve"), [this] { removeEntry(); });
    editEntry_ = button(entriesBar, tr("Ed&it"), [this] { editEntry(false); });
    entriesBar->addStretch();
    entriesList_ = table({tr("IP/CIDR"), tr("Comment")});
    connect(entriesList_, &QTreeWidget::itemActivated, this, [this] { editEntry(false); });
    auto* split = new QSplitter;
    split->addWidget(page(setsBar, setsList_));
    split->addWidget(page(entriesBar, entriesList_));

    auto* logBar = new QHBoxLayout;
    button(logBar, tr("&Reload"), [this] { loadLog(); });
    logBar->addStretch();
    log_ = new QPlainTextEdit;
    log_->setReadOnly(true);
    log_->setLineWrapMode(QPlainTextEdit::NoWrap);
    log_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    logTimer_ = new QTimer(this);
    logTimer_->setInterval(5000);
    connect(logTimer_, &QTimer::timeout, this, [this] { loadLog(); });

    tabs_ = new QTabWidget;
    QWidget* rulesPage = page(rulesBar, rulesList_);
    static_cast<QVBoxLayout*>(rulesPage->layout())->insertLayout(0, groupBar);
    tabs_->addTab(rulesPage, tr("Rules"));
    tabs_->addTab(page(optionsBar, optionsList_), tr("Options"));
    tabs_->addTab(page(aliasBar, aliasesList_), tr("Alias"));
    tabs_->addTab(split, tr("IPSet"));
    tabs_->addTab(page(logBar, log_), tr("Log"));
    connect(tabs_, &QTabWidget::currentChanged, this, [this](int i) {
        if (i == 4 && isVisible()) {
            loadLog();
            logTimer_->start();
        } else {
            logTimer_->stop();
        }
    });
    for (QTreeWidget* list : {rulesList_, optionsList_, aliasesList_, setsList_, entriesList_})
        connect(list, &QTreeWidget::currentItemChanged, this, &ProxmoxFirewall::updateButtons);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(tabs_);
    if (guest_.type.empty() && !guest_.node.empty()) { // a node has no aliases or IP sets of its own
        tabs_->setTabVisible(2, false);
        tabs_->setTabVisible(3, false);
    }
    if (guest_.node.empty()) tabs_->setTabVisible(4, false); // nor the datacenter a log
    updateButtons();
}

void ProxmoxFirewall::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    if (tabs_->currentIndex() == 4) logTimer_->start();
    if (loaded_) return;
    loaded_ = true;
    loadAll();
}

void ProxmoxFirewall::hideEvent(QHideEvent* event)
{
    QWidget::hideEvent(event);
    logTimer_->stop();
}

QString ProxmoxFirewall::path(const QString& rest) const
{
    if (guest_.node.empty()) return QStringLiteral("/cluster/firewall/") + rest;
    return ProxmoxClient::guestPath(guest_, QStringLiteral("firewall/") + rest);
}

void ProxmoxFirewall::get(const QString& rest, std::function<void(const QJsonArray&)> done, QTreeWidget* list)
{
    if (!client_) return;
    const QPointer<ProxmoxFirewall> self = this;
    const QPointer<QTreeWidget> shown = list;
    client_->call("GET", rest.startsWith(QLatin1Char('/')) ? rest : path(rest), {}, [self, done](const QByteArray& body) {
        if (self) done(QJsonDocument::fromJson(body).object().value(QLatin1String("data")).toArray());
    }, [self, shown](const QString& error) {
        if (self && shown) showError(shown, error);
    });
}

void ProxmoxFirewall::send(const QByteArray& method, const QString& rest, const QUrlQuery& form, std::function<void()> after, std::function<void()> failed)
{
    if (!client_) return;
    const QPointer<ProxmoxFirewall> self = this;
    client_->call(method, path(rest), proxmox::formBody(form), [self, after](const QByteArray&) {
        if (self) after();
    }, [self, after, failed](const QString& error) {
        if (!self) return;
        QMessageBox::warning(self, self->window()->windowTitle(), error);
        failed ? failed() : after();
    });
}

void ProxmoxFirewall::loadAll()
{
    loadRules();
    loadOptions();
    if (guest_.type.empty() && !guest_.node.empty()) {
        loadRefs();
    } else {
        loadAliases();
        loadSets();
    }
    get(QStringLiteral("/cluster/firewall/macros"), [this](const QJsonArray& macros) {
        macros_.clear();
        for (const QJsonValue& v : macros) macros_.push_back({text(v.toObject(), "macro"), {text(v.toObject(), "macro"), text(v.toObject(), "descr")}});
        std::sort(macros_.begin(), macros_.end(), [](const proxmox::GridRow& a, const proxmox::GridRow& b) { return a.value < b.value; });
    });
    get(QStringLiteral("/cluster/firewall/groups"), [this](const QJsonArray& groups) {
        groups_.clear();
        for (const QJsonValue& v : groups) groups_.push_back({text(v.toObject(), "group"), {text(v.toObject(), "group"), text(v.toObject(), "comment")}});
        if (!groupPick_) return;
        const QString pick = groupPick_->property("pick").toString(); // one just created
        const QString was = pick.isEmpty() ? groupPick_->currentText() : pick;
        groupPick_->setProperty("pick", {});
        const QSignalBlocker quiet(groupPick_);
        while (groupPick_->count() > 1) groupPick_->removeItem(1);
        for (const proxmox::GridRow& g : groups_) groupPick_->addItem(g.value);
        groupPick_->setCurrentIndex(std::max(groupPick_->findText(was), 0));
        const QString path = groupPick_->currentIndex() > 0 ? QStringLiteral("groups/") + groupPick_->currentText() : QStringLiteral("rules");
        if (path != rulesPath_) {
            rulesPath_ = path;
            loadRules();
        }
        updateButtons();
    });
}

void ProxmoxFirewall::updateButtons()
{
    const std::optional<QJsonObject> r = rule();
    for (QPushButton* b : {editRule_, copyRule_, removeRule_}) b->setEnabled(r.has_value());
    copyRule_->setEnabled(r && text(*r, "type") != QLatin1String("group"));
    upRule_->setEnabled(r && row(rulesList_) > 0);
    downRule_->setEnabled(r && row(rulesList_) < rulesList_->topLevelItemCount() - 1);
    insertGroup_->setEnabled(rulesPath_ == QLatin1String("rules")); // groups don't nest
    if (removeGroup_) removeGroup_->setEnabled(groupPick_->currentIndex() > 0);
    editOption_->setEnabled(optionsList_->currentItem());
    for (QPushButton* b : {editAlias_, removeAlias_}) b->setEnabled(aliasesList_->currentItem());
    for (QPushButton* b : {editSet_, removeSet_, addEntry_}) b->setEnabled(setsList_->currentItem());
    for (QPushButton* b : {editEntry_, removeEntry_}) b->setEnabled(entriesList_->currentItem());
}

void ProxmoxFirewall::loadRefs()
{
    get(guest_.type.empty() && !guest_.node.empty() ? QStringLiteral("/cluster/firewall/refs") : QStringLiteral("refs"), [this](const QJsonArray& refs) {
        refs_.clear();
        for (const QJsonValue& v : refs) {
            const QJsonObject r = v.toObject();
            refs_.push_back({text(r, "ref"), {text(r, "ref"), text(r, "type"), text(r, "comment")}});
        }
    });
}

// Rules

std::optional<QJsonObject> ProxmoxFirewall::rule() const
{
    const int i = row(rulesList_);
    if (i < 0 || i >= rules_.size()) return std::nullopt;
    return rules_[i].toObject();
}

void ProxmoxFirewall::loadRules()
{
    get(rulesPath_, [this](const QJsonArray& rules) {
        const int was = row(rulesList_);
        rules_ = rules;
        const QSignalBlocker quiet(rulesList_);
        rulesList_->clear();
        for (const QJsonValue& v : rules_) {
            const QJsonObject r = v.toObject();
            const bool group = text(r, "type") == QLatin1String("group");
            auto* item = new QTreeWidgetItem(rulesList_, {text(r, "pos"), {}, text(r, "type"), text(r, "action"), text(r, "macro"), text(r, "iface"),
                                                          text(r, "proto"), text(r, "source"), text(r, "sport"), text(r, "dest"), text(r, "dport"),
                                                          group ? QString() : (text(r, "log").isEmpty() ? QStringLiteral("nolog") : text(r, "log")),
                                                          text(r, "comment")});
            item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
            item->setCheckState(1, text(r, "enable") == QLatin1String("1") ? Qt::Checked : Qt::Unchecked);
            if (r.contains(QLatin1String("errors"))) item->setToolTip(0, QString::fromUtf8(QJsonDocument(r.value(QLatin1String("errors")).toObject()).toJson()));
        }
        if (was >= 0 && was < rulesList_->topLevelItemCount()) rulesList_->setCurrentItem(rulesList_->topLevelItem(was));
        for (int c = 0; c < rulesList_->columnCount(); ++c) rulesList_->resizeColumnToContents(c);
        updateButtons();
    }, rulesList_);
}

void ProxmoxFirewall::toggleRule(QTreeWidgetItem* item)
{
    const int i = rulesList_->indexOfTopLevelItem(item);
    if (i < 0 || i >= rules_.size()) return;
    const QJsonObject r = rules_[i].toObject();
    QUrlQuery form;
    form.addQueryItem(QStringLiteral("enable"), item->checkState(1) == Qt::Checked ? QStringLiteral("1") : QStringLiteral("0"));
    form.addQueryItem(QStringLiteral("digest"), text(r, "digest"));
    send("PUT", rulesPath_ + QLatin1Char('/') + text(r, "pos"), form, [this] { loadRules(); });
}

void ProxmoxFirewall::moveRule(int by)
{
    const std::optional<QJsonObject> r = rule();
    if (!r) return;
    const int to = row(rulesList_) + by;
    QUrlQuery form;
    form.addQueryItem(QStringLiteral("moveto"), QString::number(by > 0 ? to + 1 : to)); // Proxmox puts it before moveto
    form.addQueryItem(QStringLiteral("digest"), text(*r, "digest"));
    const QString pos = text(*r, "pos");
    send("PUT", rulesPath_ + QLatin1Char('/') + pos, form, [this, to] {
        rulesList_->setCurrentItem(rulesList_->topLevelItem(to));
        loadRules();
    });
}

void ProxmoxFirewall::removeRule()
{
    const std::optional<QJsonObject> r = rule();
    if (!r) return;
    if (!prompts::confirm(this, tr("Remove"), tr("Remove rule %1?").arg(text(*r, "pos")), tr("&Remove"), QStyle::SP_MessageBoxWarning)) return;
    send("DELETE", rulesPath_ + QStringLiteral("/%1?digest=%2").arg(text(*r, "pos"), text(*r, "digest")), {}, [this] { loadRules(); });
}

// Proxmox refuses "iface=", so an emptied interface is deleted, as the web UI does
static void clearIface(QUrlQuery& form)
{
    if (!form.hasQueryItem(QStringLiteral("iface")) || !form.queryItemValue(QStringLiteral("iface")).isEmpty()) return;
    form.removeQueryItem(QStringLiteral("iface"));
    form.addQueryItem(QStringLiteral("delete"), QStringLiteral("iface"));
}

void ProxmoxFirewall::editRule(bool create, bool copy, const QJsonObject& draft)
{
    const std::optional<QJsonObject> current = create && !copy ? std::nullopt : rule();
    if (!create && !current) return;
    if (draft.isEmpty() && current && text(*current, "type") == QLatin1String("group")) return editGroupRule(false);
    const QJsonObject r = draft.isEmpty() ? current.value_or(QJsonObject{}) : draft;
    auto value = [&r](const char* key, const char* fallback = "") {
        const QString v = text(r, key);
        return v.isEmpty() ? QString::fromLatin1(fallback) : v;
    };
    Window w(this, create ? tr("Add: Rule") : tr("Edit: Rule"));
    QComboBox* type = choice(named({QStringLiteral("in"), QStringLiteral("out")}), value("type", "in"));
    QComboBox* action = choice(named({QStringLiteral("ACCEPT"), QStringLiteral("REJECT"), QStringLiteral("DROP")}), value("action", "ACCEPT"));
    QLineEdit* iface = line(value("iface"), QStringLiteral("net0"));
    QComboBox* source = grid({tr("Name"), tr("Type"), tr("Comment")}, refs_, value("source"), true);
    QComboBox* dest = grid({tr("Name"), tr("Type"), tr("Comment")}, refs_, value("dest"), true);
    QCheckBox* enable = check({}, value("enable") == QLatin1String("1"));
    QComboBox* macro = grid({tr("Name"), tr("Description")}, macros_, value("macro"), true);
    QComboBox* proto = choice(named({QStringLiteral("tcp"), QStringLiteral("udp"), QStringLiteral("icmp"), QStringLiteral("icmpv6"), QStringLiteral("igmp"),
                                     QStringLiteral("gre"), QStringLiteral("esp"), QStringLiteral("ah"), QStringLiteral("sctp"), QStringLiteral("udplite"),
                                     QStringLiteral("ospf"), QStringLiteral("vrrp")}),
                              value("proto"), true);
    QLineEdit* sport = line(value("sport"));
    QLineEdit* dport = line(value("dport"));
    QComboBox* icmp = choice(named({QStringLiteral("any"), QStringLiteral("echo-reply"), QStringLiteral("destination-unreachable"),
                                    QStringLiteral("echo-request"), QStringLiteral("time-exceeded"), QStringLiteral("parameter-problem"),
                                    QStringLiteral("router-advertisement"), QStringLiteral("router-solicitation"), QStringLiteral("neighbor-solicitation"),
                                    QStringLiteral("neighbor-advertisement")}),
                             value("icmp-type"), true);
    QComboBox* log = choice(logItems(), value("log", "nolog"));
    QLineEdit* comment = line(value("comment"));
    w.add(Window::Left, tr("Direction:"), type);
    w.add(Window::Left, tr("Action:"), action);
    w.add(Window::Left, tr("Interface:"), iface, tr("The guest's network device, as net0; empty: all"));
    w.add(Window::Left, tr("Source:"), source, tr("An address, a network, a range, an alias or an IP set"));
    w.add(Window::Left, tr("Destination:"), dest, tr("An address, a network, a range, an alias or an IP set"));
    w.add(Window::Right, tr("Enable:"), enable);
    w.add(Window::Right, tr("Macro:"), macro, tr("A ready-made rule for a service, as SSH or HTTP; it sets the protocol and ports"));
    w.add(Window::Right, tr("Protocol:"), proto);
    w.add(Window::Right, tr("Source port:"), sport, tr("A port, a range as 1000:2000, or several with commas"));
    w.add(Window::Right, tr("Dest. port:"), dport, tr("A port, a range as 1000:2000, or several with commas"));
    w.add(Window::Right, tr("ICMP type:"), icmp);
    w.add(Window::Wide, tr("Comment:"), comment);
    w.add(Window::Left, tr("Log level:"), log, {}, true);
    auto update = [=] {
        const bool byMacro = !picked(macro).isEmpty();
        const QString p = picked(proto);
        const bool icmpProto = p == QLatin1String("icmp") || p == QLatin1String("icmpv6") || p == QLatin1String("ipv6-icmp");
        if (byMacro) { // as the web UI: the macro brings its own
            proto->setCurrentText({});
            sport->clear();
            dport->clear();
        }
        proto->setEnabled(!byMacro);
        sport->setEnabled(!byMacro);
        dport->setEnabled(!byMacro && !icmpProto);
        icmp->setEnabled(!byMacro && icmpProto);
    };
    connect(macro, &QComboBox::currentTextChanged, &w, update);
    connect(proto, &QComboBox::currentTextChanged, &w, update);
    update();
    if (!w.run()) return;
    QUrlQuery form;
    auto add = [&form](const char* key, const QString& v) { proxmox::addItem(form, QString::fromLatin1(key), v); };
    add("type", picked(type));
    add("action", picked(action));
    add("enable", enable->isChecked() ? QStringLiteral("1") : QStringLiteral("0"));
    // empty clears it, as the web UI sends
    add("iface", iface->text().trimmed());
    add("source", picked(source).trimmed());
    add("dest", picked(dest).trimmed());
    add("macro", picked(macro).trimmed());
    add("proto", proto->isEnabled() ? picked(proto).trimmed() : QString());
    add("sport", sport->isEnabled() ? sport->text().trimmed() : QString());
    add("dport", dport->isEnabled() ? dport->text().trimmed() : QString());
    add("icmp-type", icmp->isEnabled() ? picked(icmp).trimmed() : QString());
    add("log", picked(log) == QLatin1String("nolog") ? QString() : picked(log));
    add("comment", comment->text());
    QJsonObject typed = r;
    for (const auto& [key, v] : form.queryItems(QUrl::FullyDecoded)) typed[key] = v;
    auto again = [this, create, copy, typed] { editRule(create, copy, typed); };
    if (create) {
        if (copy && current) add("pos", text(*current, "pos"));
        for (const char* key : {"iface", "source", "dest", "macro", "proto", "sport", "dport", "icmp-type", "log", "comment"})
            if (form.queryItemValue(QString::fromLatin1(key)).isEmpty()) form.removeQueryItem(QString::fromLatin1(key));
        return send("POST", rulesPath_, form, [this] { loadRules(); }, again);
    }
    clearIface(form);
    add("digest", text(r, "digest"));
    send("PUT", rulesPath_ + QLatin1Char('/') + text(r, "pos"), form, [this] { loadRules(); }, again);
}

void ProxmoxFirewall::editGroupRule(bool create)
{
    const std::optional<QJsonObject> current = create ? std::nullopt : rule();
    const QJsonObject r = current.value_or(QJsonObject{});
    Window w(this, create ? tr("Add: Security Group") : tr("Edit: Security Group"));
    QComboBox* group = grid({tr("Group"), tr("Comment")}, groups_, groups_.empty() || current ? text(r, "action") : groups_.front().value);
    QLineEdit* iface = line(text(r, "iface"), QStringLiteral("net0"));
    QCheckBox* enable = check({}, text(r, "enable") == QLatin1String("1"));
    QLineEdit* comment = line(text(r, "comment"));
    w.add(Window::Left, tr("Security Group:"), group, tr("Rules kept in the datacenter's firewall, for many guests"));
    w.add(Window::Left, tr("Interface:"), iface);
    w.add(Window::Right, tr("Enable:"), enable);
    w.add(Window::Wide, tr("Comment:"), comment);
    if (!w.run()) return;
    if (picked(group).isEmpty()) return (void)QMessageBox::information(this, tr("Security Group"), tr("There are no security groups. They are made in the datacenter's firewall."));
    QUrlQuery form;
    form.addQueryItem(QStringLiteral("type"), QStringLiteral("group"));
    form.addQueryItem(QStringLiteral("action"), picked(group));
    form.addQueryItem(QStringLiteral("enable"), enable->isChecked() ? QStringLiteral("1") : QStringLiteral("0"));
    if (!create || !iface->text().trimmed().isEmpty()) form.addQueryItem(QStringLiteral("iface"), iface->text().trimmed());
    if (!create || !comment->text().isEmpty()) proxmox::addItem(form, QStringLiteral("comment"), comment->text());
    if (create) return send("POST", rulesPath_, form, [this] { loadRules(); });
    clearIface(form);
    form.addQueryItem(QStringLiteral("digest"), text(r, "digest"));
    send("PUT", rulesPath_ + QLatin1Char('/') + text(r, "pos"), form, [this] { loadRules(); });
}

// Options

void ProxmoxFirewall::loadOptions()
{
    if (!client_) return;
    const QPointer<ProxmoxFirewall> self = this;
    client_->call("GET", path(QStringLiteral("options")), {}, [self](const QByteArray& body) {
        if (!self) return;
        self->options_ = QJsonDocument::fromJson(body).object().value(QLatin1String("data")).toObject();
        const QString was = self->optionsList_->currentItem() ? self->optionsList_->currentItem()->data(0, Qt::UserRole).toString() : QString();
        self->optionsList_->clear();
        for (const Option& o : optionsOf(self->guest_)) {
            const QString key = QString::fromLatin1(o.key);
            QString v = text(self->options_, o.key);
            const bool set = !v.isEmpty();
            if (!set) v = QString::fromLatin1(o.fallback);
            if (isBoolean(key)) v = v == QLatin1String("1") ? tr("Yes") : tr("No");
            if (!set) v = tr("Default (%1)").arg(v);
            auto* item = new QTreeWidgetItem(self->optionsList_, {tr(o.name), v});
            item->setData(0, Qt::UserRole, key);
            if (!set) item->setForeground(1, self->palette().color(QPalette::Disabled, QPalette::Text));
            if (key == was) self->optionsList_->setCurrentItem(item);
        }
        self->optionsList_->resizeColumnToContents(0);
        self->updateButtons();
    }, [self](const QString& error) {
        if (self) showError(self->optionsList_, error);
    });
}

void ProxmoxFirewall::editOption()
{
    const QTreeWidgetItem* item = optionsList_->currentItem();
    if (!item) return;
    const QString key = item->data(0, Qt::UserRole).toString();
    const std::span<const Option> all = optionsOf(guest_);
    const Option* o = &*std::find_if(all.begin(), all.end(), [&key](const Option& x) { return key == QLatin1String(x.key); });
    const QString was = text(options_, o->key);
    const QString current = was.isEmpty() ? QString::fromLatin1(o->fallback) : was;
    Window w(this, tr("Edit: %1").arg(tr(o->name)));
    QCheckBox* box = nullptr;
    QComboBox* list = nullptr;
    if (isBoolean(key)) {
        box = check({}, current == QLatin1String("1"));
        w.add(Window::Left, tr(o->name) + QLatin1Char(':'), box);
    } else {
        list = isLog(key) ? choice(logItems(), current)
                                                     : choice(named({QStringLiteral("ACCEPT"), QStringLiteral("REJECT"), QStringLiteral("DROP")}), current);
        w.add(Window::Left, tr(o->name) + QLatin1Char(':'), list);
    }
    if (!w.run()) return;
    const QString value = box ? (box->isChecked() ? QStringLiteral("1") : QStringLiteral("0")) : picked(list);
    if (value == current) return;
    QUrlQuery form;
    form.addQueryItem(key, value);
    form.addQueryItem(QStringLiteral("digest"), text(options_, "digest"));
    send("PUT", QStringLiteral("options"), form, [this] { loadOptions(); });
}

// Alias

void ProxmoxFirewall::loadAliases()
{
    loadRefs();
    get(QStringLiteral("aliases"), [this](const QJsonArray& aliases) {
        const int was = row(aliasesList_);
        aliases_ = aliases;
        aliasesList_->clear();
        for (const QJsonValue& v : aliases_)
            new QTreeWidgetItem(aliasesList_, {text(v.toObject(), "name"), text(v.toObject(), "cidr"), text(v.toObject(), "comment")});
        if (was >= 0 && was < aliasesList_->topLevelItemCount()) aliasesList_->setCurrentItem(aliasesList_->topLevelItem(was));
        for (int c = 0; c < 2; ++c) aliasesList_->resizeColumnToContents(c);
        updateButtons();
    }, aliasesList_);
}

void ProxmoxFirewall::editAlias(bool create)
{
    const int i = row(aliasesList_, aliases_);
    if (!create && i < 0) return;
    const QJsonObject a = create ? QJsonObject{} : aliases_[i].toObject();
    Window w(this, create ? tr("Add: Alias") : tr("Edit: Alias"));
    QLineEdit* name = line(text(a, "name"));
    QLineEdit* cidr = line(text(a, "cidr"), QStringLiteral("192.168.1.0/24"));
    QLineEdit* comment = line(text(a, "comment"));
    w.add(Window::Left, tr("Name:"), name);
    w.add(Window::Left, tr("IP/CIDR:"), cidr);
    w.add(Window::Wide, tr("Comment:"), comment);
    if (!w.run()) return;
    QUrlQuery form;
    form.addQueryItem(QStringLiteral("cidr"), cidr->text().trimmed());
    proxmox::addItem(form, QStringLiteral("comment"), comment->text());
    if (create) {
        form.addQueryItem(QStringLiteral("name"), name->text().trimmed());
        return send("POST", QStringLiteral("aliases"), form, [this] { loadAliases(); });
    }
    if (name->text().trimmed() != text(a, "name")) form.addQueryItem(QStringLiteral("rename"), name->text().trimmed());
    form.addQueryItem(QStringLiteral("digest"), text(a, "digest"));
    send("PUT", QStringLiteral("aliases/") + text(a, "name"), form, [this] { loadAliases(); });
}

void ProxmoxFirewall::removeAlias()
{
    const int i = row(aliasesList_, aliases_);
    if (i < 0) return;
    const QJsonObject a = aliases_[i].toObject();
    if (!prompts::confirm(this, tr("Remove"), tr("Remove alias %1?").arg(text(a, "name")), tr("&Remove"), QStyle::SP_MessageBoxWarning)) return;
    send("DELETE", QStringLiteral("aliases/%1?digest=%2").arg(text(a, "name"), text(a, "digest")), {}, [this] { loadAliases(); });
}

// IPSet

void ProxmoxFirewall::loadSets()
{
    loadRefs();
    get(QStringLiteral("ipset"), [this](const QJsonArray& sets) {
        const QString was = setsList_->currentItem() ? setsList_->currentItem()->text(0) : QString();
        sets_ = sets;
        const QSignalBlocker quiet(setsList_);
        setsList_->clear();
        for (const QJsonValue& v : sets_) {
            auto* item = new QTreeWidgetItem(setsList_, {text(v.toObject(), "name"), text(v.toObject(), "comment")});
            if (item->text(0) == was) setsList_->setCurrentItem(item);
        }
        setsList_->resizeColumnToContents(0);
        loadEntries();
    }, setsList_);
}

void ProxmoxFirewall::loadEntries()
{
    const QTreeWidgetItem* set = setsList_->currentItem();
    if (!set) {
        entries_ = {};
        entriesList_->clear();
        return updateButtons();
    }
    const QString name = set->text(0);
    get(QStringLiteral("ipset/") + name, [this, name](const QJsonArray& entries) {
        if (!setsList_->currentItem() || setsList_->currentItem()->text(0) != name) return;
        const int was = row(entriesList_);
        entries_ = entries;
        entriesList_->clear();
        for (const QJsonValue& v : entries_) {
            const QJsonObject e = v.toObject();
            const bool nomatch = text(e, "nomatch") == QLatin1String("1");
            auto* item = new QTreeWidgetItem(entriesList_, {(nomatch ? QStringLiteral("! ") : QString()) + text(e, "cidr"), text(e, "comment")});
            if (nomatch) item->setToolTip(0, tr("nomatch: left out of the set"));
        }
        if (was >= 0 && was < entriesList_->topLevelItemCount()) entriesList_->setCurrentItem(entriesList_->topLevelItem(was));
        entriesList_->resizeColumnToContents(0);
        updateButtons();
    }, entriesList_);
}

void ProxmoxFirewall::editSet(bool create)
{
    const int i = row(setsList_, sets_);
    if (!create && i < 0) return;
    const QJsonObject s = create ? QJsonObject{} : sets_[i].toObject();
    Window w(this, create ? tr("Create: IPSet") : tr("Edit: IPSet"));
    QLineEdit* name = line(text(s, "name"));
    QLineEdit* comment = line(text(s, "comment"));
    w.add(Window::Left, tr("Name:"), name);
    w.add(Window::Wide, tr("Comment:"), comment);
    if (!w.run()) return;
    QUrlQuery form;
    form.addQueryItem(QStringLiteral("name"), name->text().trimmed());
    proxmox::addItem(form, QStringLiteral("comment"), comment->text());
    if (!create) {
        form.addQueryItem(QStringLiteral("rename"), text(s, "name"));
        form.addQueryItem(QStringLiteral("digest"), text(s, "digest"));
    }
    send("POST", QStringLiteral("ipset"), form, [this] { loadSets(); });
}

void ProxmoxFirewall::removeSet()
{
    const int i = row(setsList_, sets_);
    if (i < 0) return;
    const QString name = text(sets_[i].toObject(), "name");
    if (!prompts::confirm(this, tr("Remove"), tr("Remove IP set %1?").arg(name), tr("&Remove"), QStyle::SP_MessageBoxWarning)) return;
    send("DELETE", QStringLiteral("ipset/") + name, {}, [this] { loadSets(); });
}

void ProxmoxFirewall::editEntry(bool create)
{
    const QTreeWidgetItem* set = setsList_->currentItem();
    const int i = row(entriesList_, entries_);
    if (!set || (!create && i < 0)) return;
    const QJsonObject e = create ? QJsonObject{} : entries_[i].toObject();
    Window w(this, create ? tr("Add: IP/CIDR") : tr("Edit: IP/CIDR"));
    std::vector<proxmox::GridRow> aliases;
    for (const proxmox::GridRow& r : refs_)
        if (r.columns.value(1) == QLatin1String("alias")) aliases.push_back(r);
    QComboBox* cidr = grid({tr("Name"), tr("Type"), tr("Comment")}, aliases, text(e, "cidr"), true);
    cidr->setEnabled(create);
    QCheckBox* nomatch = check({}, text(e, "nomatch") == QLatin1String("1"));
    QLineEdit* comment = line(text(e, "comment"));
    w.add(Window::Left, tr("IP/CIDR:"), cidr, tr("An address, a network or an alias"));
    w.add(Window::Right, QStringLiteral("nomatch:"), nomatch, tr("Left out of the set, as an exception to a wider network"));
    w.add(Window::Wide, tr("Comment:"), comment);
    if (!w.run()) return;
    QUrlQuery form;
    proxmox::addItem(form, QStringLiteral("comment"), comment->text());
    form.addQueryItem(QStringLiteral("nomatch"), nomatch->isChecked() ? QStringLiteral("1") : QStringLiteral("0"));
    if (create) {
        form.addQueryItem(QStringLiteral("cidr"), picked(cidr).trimmed());
        return send("POST", QStringLiteral("ipset/") + set->text(0), form, [this] { loadEntries(); });
    }
    form.addQueryItem(QStringLiteral("digest"), text(e, "digest"));
    send("PUT", QStringLiteral("ipset/%1/%2").arg(set->text(0), text(e, "cidr")), form, [this] { loadEntries(); });
}

void ProxmoxFirewall::removeEntry()
{
    const QTreeWidgetItem* set = setsList_->currentItem();
    const int i = row(entriesList_, entries_);
    if (!set || i < 0) return;
    const QJsonObject e = entries_[i].toObject();
    if (!prompts::confirm(this, tr("Remove"), tr("Remove %1 from %2?").arg(text(e, "cidr"), set->text(0)), tr("&Remove"), QStyle::SP_MessageBoxWarning)) return;
    send("DELETE", QStringLiteral("ipset/%1/%2?digest=%3").arg(set->text(0), text(e, "cidr"), text(e, "digest")), {}, [this] { loadEntries(); });
}

// Log

void ProxmoxFirewall::loadLog(int start)
{
    if (!client_) return;
    const QPointer<ProxmoxFirewall> self = this;
    const int limit = 500;
    client_->call("GET", path(QStringLiteral("log?start=%1&limit=%2").arg(std::max(start, 0)).arg(limit)), {}, [self, start, limit](const QByteArray& body) {
        if (!self) return;
        const QJsonObject answer = QJsonDocument::fromJson(body).object();
        const int total = answer.value(QLatin1String("total")).toInt();
        if (start < 0 && total > limit) return self->loadLog(total - limit); // the newest, as the web UI's view
        QStringList out;
        for (const QJsonValue& v : answer.value(QLatin1String("data")).toArray()) out << text(v.toObject(), "t");
        QScrollBar* bar = self->log_->verticalScrollBar();
        const bool atEnd = bar->value() == bar->maximum();
        const int at = bar->value();
        self->log_->setPlainText(out.isEmpty() || out == QStringList{QStringLiteral("no content")}
                                     ? tr("No entries. Rules log only with a log level other than nolog.")
                                     : out.join(QLatin1Char('\n')));
        bar->setValue(atEnd ? bar->maximum() : at);
    }, [self](const QString& error) {
        if (self) self->log_->setPlainText(error);
    });
}

// Security groups, the datacenter's

void ProxmoxFirewall::addGroup()
{
    Window w(this, tr("Create: Security Group"));
    QLineEdit* name = line({});
    QLineEdit* comment = line({});
    w.add(Window::Left, tr("Name:"), name);
    w.add(Window::Wide, tr("Comment:"), comment);
    if (!w.run() || name->text().trimmed().isEmpty()) return;
    QUrlQuery form;
    form.addQueryItem(QStringLiteral("group"), name->text().trimmed());
    proxmox::addItem(form, QStringLiteral("comment"), comment->text());
    send("POST", QStringLiteral("groups"), form, [this, n = name->text().trimmed()] {
        loadAll();
        groupPick_->setProperty("pick", n);
    });
}

void ProxmoxFirewall::removeGroup()
{
    if (!groupPick_ || groupPick_->currentIndex() <= 0) return;
    const QString name = groupPick_->currentText();
    if (!prompts::confirm(this, tr("Remove"), tr("Remove security group %1? Proxmox refuses while it has rules or is used.").arg(name), tr("&Remove"),
                          QStyle::SP_MessageBoxWarning))
        return;
    send("DELETE", QStringLiteral("groups/") + name, {}, [this] { loadAll(); });
}
