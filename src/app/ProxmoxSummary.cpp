#include "app/ProxmoxSummary.h"
#include "app/GuestCharts.h"
#include "app/Icons.h"
#include "app/Look.h"
#include "app/ProxmoxClient.h"

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLocale>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QTextBrowser>
#include <QToolButton>
#include <QToolTip>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <cmath>
#include <memory>

ProxmoxSummary::ProxmoxSummary(ProxmoxClient* client, proxmox::Guest guest, QWidget* parent)
    : QWidget(parent), client_(client), guest_(std::move(guest)), container_(guest_.type == "lxc")
{
    statusBox_ = new QGroupBox(QString::fromStdString(guest_.name));
    auto* rows = new QGridLayout(statusBox_);
    rows->setColumnStretch(2, 1);
    rows->setVerticalSpacing(6);
    int at = 0;
    auto row = [&](const char* icon, const QString& title, bool bar) {
        auto* i = new QLabel;
        i->setPixmap(icons::lucide(icon).pixmap(16, 16));
        Row r{new QLabel(QStringLiteral("…"))};
        r.value->setTextInteractionFlags(Qt::TextSelectableByMouse);
        r.value->setWordWrap(true);
        rows->addWidget(i, at, 0);
        rows->addWidget(new QLabel(title), at, 1);
        rows->addWidget(r.value, at++, 2);
        if (bar) {
            r.bar = new UsageBar;
            rows->addWidget(r.bar, at++, 1, 1, 2);
        }
        return r;
    };
    auto gap = [&] { rows->setRowMinimumHeight(at++, 8); };
    status_ = row("info", tr("Status"), false);
    ha_ = row("heart-pulse", tr("HA State"), false);
    node_ = row("building", tr("Node"), false);
    node_.value->setText(QString::fromStdString(guest_.node));
    if (container_) unprivileged_ = row("lock", tr("Unprivileged"), false);
    gap();
    cpu_ = row("cpu", tr("CPU usage"), true);
    memory_ = row("memory-stick", tr("Memory usage"), true);
    if (container_) swap_ = row("refresh-cw", tr("SWAP usage"), true);
    else host_ = row("memory-stick", tr("Host memory usage"), false);
    disk_ = row("hard-drive", tr("Bootdisk size"), true);
    gap();
    ips_ = row("network", tr("IPs"), false);
    addresses_ = new AddressLines;
    rows->removeWidget(ips_.value);
    delete ips_.value;
    rows->addWidget(addresses_, at - 1, 2);
    rows->setRowStretch(at, 1);

    auto* notesBox = new QGroupBox(tr("Notes"));
    notes_ = new QTextBrowser;
    notes_->setOpenExternalLinks(true);
    notes_->setFrameShape(QFrame::NoFrame);
    auto* edit = new QPushButton(icons::lucide("pencil"), tr("&Edit"));
    edit->setAutoDefault(false);
    connect(edit, &QPushButton::clicked, this, &ProxmoxSummary::editNotes);
    auto* notesLayout = new QVBoxLayout(notesBox);
    notesLayout->addWidget(notes_, 1);
    notesLayout->addWidget(edit, 0, Qt::AlignRight);

    auto* top = new QHBoxLayout;
    top->addWidget(statusBox_, 1);
    top->addWidget(notesBox, 1);

    timeframe_ = new QComboBox;
    for (const char* t : {"hour", "day", "week", "month", "year"})
        for (const char* cf : {"AVERAGE", "MAX"}) {
            static const QHash<QString, const char*> names = {{"hour", QT_TR_NOOP("Hour")}, {"day", QT_TR_NOOP("Day")}, {"week", QT_TR_NOOP("Week")},
                                                              {"month", QT_TR_NOOP("Month")}, {"year", QT_TR_NOOP("Year")}};
            const QString name = tr(names.value(QLatin1String(t)));
            timeframe_->addItem(QLatin1String(cf) == QLatin1String("MAX") ? tr("%1 (maximum)").arg(name) : tr("%1 (average)").arg(name),
                                QStringLiteral("timeframe=%1&cf=%2").arg(QLatin1String(t), QLatin1String(cf)));
        }
    connect(timeframe_, &QComboBox::currentIndexChanged, this, &ProxmoxSummary::loadGraphs);
    auto* pick = new QHBoxLayout;
    pick->addStretch();
    pick->addWidget(new QLabel(tr("Timeframe:")));
    pick->addWidget(timeframe_);

    const QColor blue(0x11, 0x5f, 0xa6), green(0x94, 0xae, 0x0a), yellow(0xff, 0xd1, 0x3e), red(0xa6, 0x11, 0x20);
    charts_ = {new RrdChart(tr("CPU Usage"), {{QStringLiteral("cpu"), tr("CPU usage"), blue}}, RrdChart::Percent),
               new RrdChart(tr("Memory Usage"), {{QStringLiteral("maxmem"), tr("Total"), green}, {QStringLiteral("mem"), tr("Used"), blue}}, RrdChart::Bytes),
               new RrdChart(tr("Network Traffic"), {{QStringLiteral("netin"), tr("Incoming"), blue}, {QStringLiteral("netout"), tr("Outgoing"), green}}, RrdChart::Rate),
               new RrdChart(tr("Disk IO"), {{QStringLiteral("diskread"), tr("Reads"), blue}, {QStringLiteral("diskwrite"), tr("Writes"), green}}, RrdChart::Rate),
               new RrdChart(tr("CPU Pressure Stall"), {{QStringLiteral("pressurecpusome"), tr("Some"), yellow}, {QStringLiteral("pressurecpufull"), tr("Full"), red}}, RrdChart::Percent),
               new RrdChart(tr("IO Pressure Stall"), {{QStringLiteral("pressureiosome"), tr("Some"), yellow}, {QStringLiteral("pressureiofull"), tr("Full"), red}}, RrdChart::Percent),
               new RrdChart(tr("Memory Pressure Stall"), {{QStringLiteral("pressurememorysome"), tr("Some"), yellow}, {QStringLiteral("pressurememoryfull"), tr("Full"), red}}, RrdChart::Percent)};

    graphs_ = new QWidget;
    auto* graphs = new QVBoxLayout(graphs_);
    graphs->setContentsMargins(0, 0, 0, 0);
    graphs->addLayout(pick);
    for (RrdChart* c : charts_) graphs->addWidget(c);
    graphs_->setVisible(!guest_.isTemplate);

    auto* content = new QWidget;
    auto* layout = new QVBoxLayout(content);
    layout->setContentsMargins(0, 0, 8, 0);
    layout->addLayout(top);
    layout->addWidget(graphs_);
    layout->addStretch();
    auto* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(content);
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->addWidget(scroll);

    timer_.setInterval(5000);
    connect(&timer_, &QTimer::timeout, this, &ProxmoxSummary::refresh);
}

void ProxmoxSummary::setConfig(const QString& notes, bool unprivileged)
{
    notes_->setMarkdown(notes);
    notes_->setPlaceholderText(tr("No notes"));
    if (unprivileged_.value) unprivileged_.value->setText(unprivileged ? tr("Yes") : tr("No"));
}

void ProxmoxSummary::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    ticks_ = 0;
    refresh();
    timer_.start();
}

void ProxmoxSummary::hideEvent(QHideEvent* event)
{
    QWidget::hideEvent(event);
    timer_.stop();
}

void ProxmoxSummary::refresh()
{
    if (!client_) return;
    const QPointer<ProxmoxSummary> self = this;
    client_->call("GET", ProxmoxClient::guestPath(guest_, QStringLiteral("status/current")), {}, [self](const QByteArray& body) {
        if (self) self->showStatus(body);
    }, [self](const QString& error) {
        if (self) self->status_.value->setText(error);
    });
    if (ticks_++ % 6 == 0 && !guest_.isTemplate) loadGraphs(); // every 30 s
}

void ProxmoxSummary::loadGraphs()
{
    if (!client_) return;
    const QPointer<ProxmoxSummary> self = this;
    client_->call("GET", ProxmoxClient::guestPath(guest_, QStringLiteral("rrddata?") + timeframe_->currentData().toString()), {},
                  [self](const QByteArray& body) {
                      if (!self) return;
                      auto rrd = std::make_shared<const proxmox::Rrd>(proxmox::parseRrd(body));
                      for (RrdChart* c : self->charts_) c->setData(rrd);
                  }, [](const QString&) {});
}

void ProxmoxSummary::showStatus(const QByteArray& json)
{
    const QJsonObject o = QJsonDocument::fromJson(json).object().value(QLatin1String("data")).toObject();
    auto n = [&o](const char* key) { return o.value(QLatin1String(key)).toDouble(); };
    const QString status = o.value(QLatin1String("status")).toString(), qmp = o.value(QLatin1String("qmpstatus")).toString();
    const long long uptime = (long long)n("uptime");
    statusBox_->setTitle(uptime > 0 ? tr("%1 (Uptime: %2)").arg(QString::fromStdString(guest_.name), uptimeText(uptime)) : QString::fromStdString(guest_.name));
    status_.value->setText(guest_.isTemplate ? tr("template") : !qmp.isEmpty() && qmp != status ? QStringLiteral("%1 (%2)").arg(status, qmp) : status);
    const QJsonObject ha = o.value(QLatin1String("ha")).toObject();
    ha_.value->setText(ha.value(QLatin1String("managed")).toInt() ? ha.value(QLatin1String("state")).toString() : tr("none"));
    cpu_.value->setText(tr("%1% of %n CPU(s)", nullptr, int(n("cpus"))).arg(n("cpu") * 100, 0, 'f', 2));
    cpu_.bar->set(n("cpu"), 1);
    memory_.value->setText(usageText(n("mem"), n("maxmem")));
    memory_.bar->set(n("mem"), n("maxmem"));
    if (host_.value) host_.value->setText(proxmox::humanSize((long long)n("memhost")));
    if (swap_.value) {
        swap_.value->setText(usageText(n("swap"), n("maxswap")));
        swap_.bar->set(n("swap"), n("maxswap"));
    }
    disk_.value->setText(n("disk") > 0 ? usageText(n("disk"), n("maxdisk")) : proxmox::humanSize((long long)n("maxdisk")));
    disk_.bar->set(n("disk"), n("disk") > 0 ? n("maxdisk") : 0); // a VM's use isn't reported: no bar, as the web UI's

    if (status != QLatin1String("running")) return addresses_->setNics({}, QStringLiteral("—"));
    if (!container_ && !o.value(QLatin1String("agent")).toVariant().toBool()) return addresses_->setNics({}, tr("Guest Agent not configured"));
    if (!client_ || ticks_ % 6 != 1) return; // every 30 s
    const QPointer<ProxmoxSummary> self = this;
    client_->call("GET", ProxmoxClient::guestPath(guest_, container_ ? QStringLiteral("interfaces") : QStringLiteral("agent/network-get-interfaces")), {},
                  [self](const QByteArray& body) {
                      if (!self) return;
                      self->addresses_->setNics(proxmox::guestNics(body), tr("No network information"));
                  }, [self, this](const QString&) {
                      if (self) addresses_->setNics({}, container_ ? tr("No network information") : tr("Guest Agent not running"));
                  });
}
