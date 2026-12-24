#include "app/ProxmoxNode.h"
#include "app/GuestCharts.h"
#include "app/Icons.h"
#include "app/ProxmoxClient.h"
#include "app/ProxmoxFirewall.h"
#include "app/ProxmoxTasks.h"

#include <QComboBox>
#include <QFontDatabase>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <memory>

namespace {
QJsonValue dataOf(const QByteArray& body) { return QJsonDocument::fromJson(body).object().value(QLatin1String("data")); }

QString text(const QJsonObject& o, const char* key)
{
    const QJsonValue v = o.value(QLatin1String(key));
    return v.isDouble() ? QString::number(v.toDouble()) : v.toString();
}

QString yes(const QJsonObject& o, const char* key) { return o.value(QLatin1String(key)).toVariant().toBool() ? ProxmoxNode::tr("Yes") : ProxmoxNode::tr("No"); }

QString sizeOf(const QJsonObject& o, const char* key)
{
    const double v = o.value(QLatin1String(key)).toDouble();
    return v > 0 ? proxmox::humanSize((long long)v) : QString();
}

// a read-only list of one GET, loaded when shown; Reload, and what a page adds to its bar
class ListPage : public QWidget {
public:
    using Fill = std::function<void(QTreeWidget*, const QJsonArray&)>;
    ListPage(ProxmoxClient* client, QString path, const QStringList& headers, Fill fill)
        : client_(client), path_(std::move(path)), fill_(std::move(fill))
    {
        bar = new QHBoxLayout;
        auto* reload = new QPushButton(icons::lucide("refresh-cw"), ProxmoxNode::tr("&Reload"));
        reload->setAutoDefault(false);
        connect(reload, &QPushButton::clicked, this, &ListPage::load);
        bar->addWidget(reload);
        bar->addStretch();
        list = new QTreeWidget;
        list->setHeaderLabels(headers);
        list->setRootIsDecorated(false);
        list->setUniformRowHeights(true);
        list->setAllColumnsShowFocus(true);
        note_ = new QLabel;
        note_->setWordWrap(true);
        note_->hide();
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->addLayout(bar);
        layout->addWidget(list, 1);
        layout->addWidget(note_);
    }
    void load()
    {
        if (!client_) return;
        const QPointer<ListPage> self = this;
        client_->call("GET", path_, {}, [self](const QByteArray& body) {
            if (!self) return;
            self->list->clear();
            self->fill_(self->list, dataOf(body).toArray());
            for (int c = 0; c + 1 < self->list->columnCount(); ++c) self->list->resizeColumnToContents(c);
            self->note_->setText(self->list->topLevelItemCount() ? QString() : ProxmoxNode::tr("None."));
            self->note_->setVisible(!self->list->topLevelItemCount());
        }, [self](const QString& error) {
            if (!self) return;
            self->list->clear();
            self->note_->setText(error);
            self->note_->show();
        });
    }

    QHBoxLayout* bar;
    QTreeWidget* list;

protected:
    void showEvent(QShowEvent* event) override
    {
        QWidget::showEvent(event);
        load();
    }

private:
    QPointer<ProxmoxClient> client_;
    QString path_;
    Fill fill_;
    QLabel* note_;
};

// the node's journal, its last lines, followed while shown
class LogPage : public QPlainTextEdit {
public:
    LogPage(ProxmoxClient* client, QString path) : client_(client), path_(std::move(path))
    {
        setReadOnly(true);
        setLineWrapMode(QPlainTextEdit::NoWrap);
        setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        timer_.setInterval(5000);
        connect(&timer_, &QTimer::timeout, this, &LogPage::load);
    }

protected:
    void showEvent(QShowEvent* event) override
    {
        QPlainTextEdit::showEvent(event);
        load();
        timer_.start();
    }
    void hideEvent(QHideEvent* event) override
    {
        QPlainTextEdit::hideEvent(event);
        timer_.stop();
    }

private:
    void load()
    {
        if (!client_) return;
        const QPointer<LogPage> self = this;
        client_->call("GET", path_, {}, [self](const QByteArray& body) {
            if (!self) return;
            QStringList lines;
            for (const QJsonValue& v : dataOf(body).toArray())
                if (!v.toString().startsWith(QLatin1String("-- cursor:"))) lines << v.toString();
            const QString all = lines.join(QLatin1Char('\n'));
            if (all == self->toPlainText()) return;
            QScrollBar* bar = self->verticalScrollBar();
            const bool atEnd = bar->value() == bar->maximum();
            self->setPlainText(all);
            if (atEnd) bar->setValue(bar->maximum()); // following, unless scrolled up
        }, [self](const QString& error) {
            if (self) self->setPlainText(error);
        });
    }

    QPointer<ProxmoxClient> client_;
    QString path_;
    QTimer timer_;
};
} // namespace

ProxmoxNode::ProxmoxNode(ProxmoxClient* client, const QString& node, QWidget* parent) : GuestTab({}, parent), client_(client), node_(node)
{
    proxmox::Guest scope; // the firewall and task pages take a node as a guest without type, the datacenter as one without node
    scope.node = node.toStdString();
    scope.name = scope.node;
    if (node.isEmpty()) {
        addWidgetPage(tr("Summary"), "info", datacenterSummary());
        addWidgetPage(tr("Storage"), "database", new ListPage(client, QStringLiteral("/storage"),
            {tr("ID"), tr("Type"), tr("Content"), tr("Path/Target"), tr("Shared"), tr("Enabled"), tr("Nodes")},
            [](QTreeWidget* list, const QJsonArray& rows) {
                for (const QJsonValue& v : rows) {
                    const QJsonObject s = v.toObject();
                    const QString target = text(s, "path").isEmpty() ? text(s, "server") + (text(s, "export").isEmpty() ? QString() : QLatin1Char(':') + text(s, "export"))
                                                                     : text(s, "path");
                    new QTreeWidgetItem(list, {text(s, "storage"), text(s, "type"), text(s, "content"), target, yes(s, "shared"),
                                               s.value(QLatin1String("disable")).toVariant().toBool() ? tr("No") : tr("Yes"),
                                               text(s, "nodes").isEmpty() ? tr("All") : text(s, "nodes")});
                }
            }));
    } else {
        const QString at = QStringLiteral("/nodes/") + node;
        addWidgetPage(tr("Summary"), "info", nodeSummary());
        addWidgetPage(tr("Network"), "network", new ListPage(client, at + QStringLiteral("/network"),
            {tr("Name"), tr("Type"), tr("Active"), tr("Autostart"), tr("VLAN aware"), tr("Ports/Slaves"), tr("Bond Mode"), tr("CIDR"), tr("Gateway"), tr("Comment")},
            [](QTreeWidget* list, const QJsonArray& rows) {
                std::vector<QJsonObject> sorted;
                for (const QJsonValue& v : rows) sorted.push_back(v.toObject());
                std::sort(sorted.begin(), sorted.end(), [](const QJsonObject& a, const QJsonObject& b) { return text(a, "iface") < text(b, "iface"); });
                for (const QJsonObject& n : sorted) {
                    QStringList cidr{text(n, "cidr"), text(n, "cidr6")};
                    cidr.removeAll(QString());
                    new QTreeWidgetItem(list, {text(n, "iface"), text(n, "type"), yes(n, "active"), yes(n, "autostart"), yes(n, "bridge_vlan_aware"),
                                               text(n, "bridge_ports") + text(n, "slaves"), text(n, "bond_mode"), cidr.join(QStringLiteral(", ")),
                                               text(n, "gateway"), text(n, "comments").trimmed()});
                }
            }));
        addWidgetPage(tr("Storage"), "database", new ListPage(client, at + QStringLiteral("/storage"),
            {tr("Name"), tr("Type"), tr("Content"), tr("Active"), tr("Shared"), tr("Usage")},
            [](QTreeWidget* list, const QJsonArray& rows) {
                for (const QJsonValue& v : rows) {
                    const QJsonObject s = v.toObject();
                    const double used = s.value(QLatin1String("used")).toDouble(), total = s.value(QLatin1String("total")).toDouble();
                    new QTreeWidgetItem(list, {text(s, "storage"), text(s, "type"), text(s, "content"), yes(s, "active"), yes(s, "shared"),
                                               total > 0 ? usageText(used, total) : QString()});
                }
            }));
        addWidgetPage(tr("Disks"), "hard-drive", new ListPage(client, at + QStringLiteral("/disks/list"),
            {tr("Device"), tr("Type"), tr("Usage"), tr("Size"), tr("GPT"), tr("Model"), tr("Serial"), tr("S.M.A.R.T."), tr("Wearout")},
            [](QTreeWidget* list, const QJsonArray& rows) {
                for (const QJsonValue& v : rows) {
                    const QJsonObject d = v.toObject();
                    const QString wear = text(d, "wearout");
                    auto* item = new QTreeWidgetItem(list, {text(d, "devpath"), text(d, "type"), text(d, "used").isEmpty() ? tr("No") : text(d, "used"),
                                                            sizeOf(d, "size"), yes(d, "gpt"), text(d, "model"), text(d, "serial"), text(d, "health"),
                                                            wear.isEmpty() || wear == QLatin1String("N/A") ? tr("N/A") : QStringLiteral("%1%").arg(100 - wear.toDouble())});
                    if (const QString h = text(d, "health"); !h.isEmpty() && h != QLatin1String("PASSED") && h != QLatin1String("OK"))
                        item->setForeground(7, QColor(0xd9, 0x3f, 0x3f));
                }
            }));
        auto* updates = new ListPage(client, at + QStringLiteral("/apt/update"), {tr("Package"), tr("Version"), tr("Description")},
            [](QTreeWidget* list, const QJsonArray& rows) {
                for (const QJsonValue& v : rows) {
                    const QJsonObject p = v.toObject();
                    new QTreeWidgetItem(list, {text(p, "Package"), tr("%1 → %2").arg(text(p, "OldVersion"), text(p, "Version")), text(p, "Title")});
                }
            });
        auto* refresh = new QPushButton(icons::lucide("download"), tr("Re&fresh"));
        refresh->setToolTip(tr("Fetches the package lists again (apt update); the list shows what an upgrade would install"));
        refresh->setAutoDefault(false);
        connect(refresh, &QPushButton::clicked, updates, [this, updates, refresh, at] {
            if (!client_) return;
            refresh->setEnabled(false);
            const QPointer<ListPage> page = updates;
            client_->call("POST", at + QStringLiteral("/apt/update"), {}, [this, page, refresh](const QByteArray& body) {
                if (!client_) return;
                client_->waitTask(node_.toStdString(), body, [page, refresh](const QString& error) {
                    if (!page) return;
                    refresh->setEnabled(true);
                    if (!error.isEmpty()) QMessageBox::warning(page, tr("Updates"), error);
                    page->load();
                });
            }, [page, refresh](const QString& error) {
                if (!page) return;
                refresh->setEnabled(true);
                QMessageBox::warning(page, tr("Updates"), error);
            });
        });
        updates->bar->insertWidget(1, refresh);
        auto* upgrade = new QLabel(tr("To upgrade, run apt full-upgrade in the node's Shell."));
        upgrade->setEnabled(false);
        updates->bar->insertWidget(2, upgrade);
        addWidgetPage(tr("Updates"), "refresh-cw", updates);
        addWidgetPage(tr("System Log"), "scroll-text", new LogPage(client, at + QStringLiteral("/journal?lastentries=500")));
    }
    addWidgetPage(tr("Task History"), "list", new ProxmoxTasks(client, scope));
    addWidgetPage(tr("Firewall"), "shield", new ProxmoxFirewall(client, scope));
    rail_->setCurrentRow(0);
}

QString ProxmoxNode::name() const
{
    if (!node_.isEmpty()) return node_;
    return client_ ? tr("%1 · Datacenter").arg(QString::fromStdString(client_->server().name)) : tr("Datacenter");
}

QWidget* ProxmoxNode::nodeSummary()
{
    auto* box = new QGroupBox(node_);
    auto* rows = new QGridLayout(box);
    rows->setColumnStretch(2, 1);
    rows->setVerticalSpacing(6);
    int at = 0;
    auto row = [&](const char* icon, const QString& title, UsageBar** bar = nullptr) {
        auto* i = new QLabel;
        i->setPixmap(icons::lucide(icon).pixmap(16, 16));
        auto* value = new QLabel(QStringLiteral("…"));
        value->setTextInteractionFlags(Qt::TextSelectableByMouse);
        value->setWordWrap(true);
        rows->addWidget(i, at, 0);
        rows->addWidget(new QLabel(title), at, 1);
        rows->addWidget(value, at++, 2);
        if (bar) {
            *bar = new UsageBar;
            rows->addWidget(*bar, at++, 1, 1, 2);
        }
        return value;
    };
    UsageBar *cpuBar, *memBar, *swapBar, *diskBar;
    QLabel* cpu = row("cpu", tr("CPU usage"), &cpuBar);
    QLabel* load = row("activity", tr("Load average"));
    QLabel* mem = row("memory-stick", tr("RAM usage"), &memBar);
    QLabel* swap = row("refresh-cw", tr("SWAP usage"), &swapBar);
    QLabel* disk = row("hard-drive", tr("HD space (root)"), &diskBar);
    rows->setRowMinimumHeight(at++, 8);
    QLabel* model = row("cpu", tr("CPU(s)"));
    QLabel* kernel = row("square-terminal", tr("Kernel Version"));
    QLabel* boot = row("power", tr("Boot Mode"));
    QLabel* version = row("tag", tr("Manager Version"));
    rows->setRowStretch(at, 1);

    auto* timeframe = new QComboBox;
    for (const auto& [t, label] : {std::pair{"hour", tr("Hour (average)")}, {"day", tr("Day (average)")}, {"week", tr("Week (average)")},
                                   {"month", tr("Month (average)")}, {"year", tr("Year (average)")}})
        timeframe->addItem(label, QStringLiteral("timeframe=%1&cf=AVERAGE").arg(QLatin1String(t)));
    auto* picker = new QWidget;
    auto* pick = new QHBoxLayout(picker);
    pick->setContentsMargins(0, 0, 0, 0);
    pick->addStretch();
    pick->addWidget(new QLabel(tr("Timeframe:")));
    pick->addWidget(timeframe);
    const QColor blue(0x11, 0x5f, 0xa6), green(0x94, 0xae, 0x0a);
    std::vector<RrdChart*> charts{
        new RrdChart(tr("CPU Usage"), {{QStringLiteral("cpu"), tr("CPU usage"), blue}, {QStringLiteral("iowait"), tr("IO delay"), green}}, RrdChart::Percent),
        new RrdChart(tr("Memory Usage"), {{QStringLiteral("memtotal"), tr("Total"), green}, {QStringLiteral("memused"), tr("Used"), blue}}, RrdChart::Bytes),
        new RrdChart(tr("Network Traffic"), {{QStringLiteral("netin"), tr("Incoming"), blue}, {QStringLiteral("netout"), tr("Outgoing"), green}}, RrdChart::Rate)};
    std::vector<QWidget*> cells{box};
    cells.insert(cells.end(), charts.begin(), charts.end());
    auto* page = new ChartPage(picker, cells);

    const QString at_ = QStringLiteral("/nodes/") + node_;
    auto graphs = [this, charts, timeframe, at_, self = QPointer<QWidget>(page)] {
        if (!client_) return;
        client_->call("GET", at_ + QStringLiteral("/rrddata?") + timeframe->currentData().toString(), {}, [charts, self](const QByteArray& body) {
            if (!self) return;
            auto rrd = std::make_shared<const proxmox::Rrd>(proxmox::parseRrd(body));
            for (RrdChart* c : charts) c->setData(rrd);
        }, [](const QString&) {});
    };
    connect(timeframe, &QComboBox::currentIndexChanged, page, graphs);
    auto status = [=, this, self = QPointer<QWidget>(page)] {
        if (!client_) return;
        client_->call("GET", at_ + QStringLiteral("/status"), {}, [=](const QByteArray& body) {
            if (!self) return;
            const QJsonObject o = dataOf(body).toObject();
            auto part = [&o](const char* group, const char* key) { return o.value(QLatin1String(group)).toObject().value(QLatin1String(key)).toDouble(); };
            const QJsonObject info = o.value(QLatin1String("cpuinfo")).toObject();
            const double share = o.value(QLatin1String("cpu")).toDouble();
            cpu->setText(tr("%1% of %n CPU(s)", nullptr, info.value(QLatin1String("cpus")).toInt()).arg(share * 100, 0, 'f', 2));
            cpuBar->set(share, 1);
            QStringList loads;
            for (const QJsonValue& v : o.value(QLatin1String("loadavg")).toArray()) loads << v.toString();
            load->setText(loads.join(QStringLiteral(", ")));
            mem->setText(usageText(part("memory", "used"), part("memory", "total")));
            memBar->set(part("memory", "used"), part("memory", "total"));
            swap->setText(usageText(part("swap", "used"), part("swap", "total")));
            swapBar->set(part("swap", "used"), part("swap", "total"));
            disk->setText(usageText(part("rootfs", "used"), part("rootfs", "total")));
            diskBar->set(part("rootfs", "used"), part("rootfs", "total"));
            model->setText(tr("%n x %1 (%2 Socket(s))", nullptr, info.value(QLatin1String("cpus")).toInt())
                               .arg(text(info, "model"), text(info, "sockets")));
            kernel->setText(text(o, "kversion"));
            const QJsonObject bootInfo = o.value(QLatin1String("boot-info")).toObject();
            boot->setText(text(bootInfo, "mode") == QLatin1String("efi") ? (bootInfo.value(QLatin1String("secureboot")).toInt() ? tr("EFI (Secure Boot)") : tr("EFI"))
                          : text(bootInfo, "mode").isEmpty() ? QStringLiteral("—") : tr("Legacy BIOS"));
            version->setText(text(o, "pveversion"));
            const long long uptime = (long long)o.value(QLatin1String("uptime")).toDouble();
            box->setTitle(uptime > 0 ? tr("%1 (Uptime: %2)").arg(node_, uptimeText(uptime)) : node_);
        }, [=](const QString& error) {
            if (self) cpu->setText(error);
        });
    };
    auto* timer = new QTimer(page);
    timer->setInterval(5000);
    connect(timer, &QTimer::timeout, page, [page, status, graphs, ticks = std::make_shared<int>(0)] {
        if (!page->isVisible()) return; // another page or tab
        status();
        if (++*ticks % 6 == 0) graphs(); // every 30 s
    });
    timer->start();
    QTimer::singleShot(0, page, [status, graphs] {
        status();
        graphs();
    });
    return page;
}

QWidget* ProxmoxNode::datacenterSummary()
{
    auto* page = new QWidget;
    auto* totals = new QLabel;
    totals->setWordWrap(true);
    auto* list = new QTreeWidget;
    list->setHeaderLabels({tr("Node"), tr("Status"), tr("CPU usage"), tr("Memory usage"), tr("Uptime"), tr("Guests")});
    list->setRootIsDecorated(false);
    list->setUniformRowHeights(true);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(totals);
    layout->addWidget(list, 1);
    auto fill = [this, list, totals] {
        if (!client_) return;
        const proxmox::Resources& r = client_->resources();
        list->clear();
        int online = 0, running = 0, vms = 0, cts = 0;
        for (const proxmox::Node& n : r.nodes) {
            const QString name = QString::fromStdString(n.name);
            const int guests = int(std::count_if(r.guests.begin(), r.guests.end(), [&](const proxmox::Guest& g) { return g.node == n.name && !g.isTemplate; }));
            auto* item = new QTreeWidgetItem(list, {name, n.online ? tr("Online") : tr("Offline"),
                                                    n.online ? tr("%1% of %n CPU(s)", nullptr, n.maxcpu).arg(n.cpu * 100, 0, 'f', 1) : QString(),
                                                    n.online ? usageText(double(n.mem), double(n.maxmem)) : QString(),
                                                    n.online ? uptimeText(n.uptime) : QString(), QString::number(guests)});
            item->setIcon(0, icons::lucide("server"));
            if (!n.online) item->setForeground(1, QColor(0xd9, 0x3f, 0x3f));
            online += n.online;
        }
        for (const proxmox::Guest& g : r.guests) {
            if (g.isTemplate) continue;
            (g.type == "lxc" ? cts : vms)++;
            running += g.status == "running";
        }
        for (int c = 0; c + 1 < list->columnCount(); ++c) list->resizeColumnToContents(c);
        totals->setText(tr("%1 of %2 node(s) online · %3 VM(s) and %4 container(s), %5 running")
                            .arg(online).arg(r.nodes.size()).arg(vms).arg(cts).arg(running));
        totals->setContentsMargins(4, 4, 4, 4);
    };
    connect(client_, &ProxmoxClient::resourcesChanged, page, fill);
    fill();
    return page;
}
