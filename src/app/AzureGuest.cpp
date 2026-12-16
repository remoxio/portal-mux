#include "app/AzureGuest.h"
#include "app/CodeEditor.h"
#include "app/GuestCharts.h"
#include "app/Icons.h"
#include "app/Prompts.h"

#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFontDatabase>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QSplitter>
#include <QStackedWidget>
#include <QTableWidget>
#include <QTimeEdit>
#include <QTimeZone>
#include <QTimer>
#include <QToolButton>
#include <QToolTip>
#include <QTreeWidget>
#include <QUuid>
#include <QVBoxLayout>

#include <memory>
#include <set>

using Qt::StringLiterals::operator""_s;
using azure::Vm;

static const QString computeApi = u"2024-07-01"_s, diskApi = u"2024-03-02"_s;

namespace {

QTreeWidget* table(const QStringList& headers)
{
    auto* t = new QTreeWidget;
    t->setHeaderLabels(headers);
    t->setRootIsDecorated(false);
    t->setUniformRowHeights(true);
    t->setAlternatingRowColors(true);
    t->header()->setSectionResizeMode(QHeaderView::ResizeToContents);
    return t;
}

QLabel* noteLabel()
{
    auto* l = new QLabel;
    l->setWordWrap(true);
    l->setForegroundRole(QPalette::PlaceholderText);
    l->setTextInteractionFlags(Qt::TextSelectableByMouse);
    return l;
}

QPushButton* button(const char* icon, const QString& text)
{
    auto* b = new QPushButton(icons::lucide(icon), text);
    b->setAutoDefault(false);
    return b;
}

QByteArray json(const QJsonObject& o) { return QJsonDocument(o).toJson(QJsonDocument::Compact); }
QJsonObject parsed(const QByteArray& body) { return QJsonDocument::fromJson(body).object(); }
QJsonObject sub(const QJsonObject& o, const char* key) { return o.value(QLatin1String(key)).toObject(); }
QString text(const QJsonObject& o, const char* key) { return o.value(QLatin1String(key)).toString(); }
QString memoryText(int mb) { return mb % 1024 ? AzureGuest::tr("%1 GiB").arg(mb / 1024.0, 0, 'f', 1) : AzureGuest::tr("%1 GiB").arg(mb / 1024); }
QString when(const QDateTime& t) { return t.isValid() ? QLocale().toString(t.toLocalTime(), QLocale::ShortFormat) : QString(); }

// a value, and a button that copies it
QWidget* copyable(QLabel* value)
{
    auto* line = new QWidget;
    auto* layout = new QHBoxLayout(line);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(2);
    auto* copy = new QToolButton;
    copy->setIcon(icons::lucide("copy"));
    copy->setIconSize(QSize(14, 14));
    copy->setAutoRaise(true);
    copy->setToolTip(AzureGuest::tr("Copy"));
    QObject::connect(copy, &QToolButton::clicked, copy, [copy, value] {
        QGuiApplication::clipboard()->setText(value->text());
        QToolTip::showText(copy->mapToGlobal(QPoint(0, copy->height())), AzureGuest::tr("Copied"), copy);
    });
    layout->addWidget(value);
    layout->addWidget(copy);
    layout->addStretch();
    return line;
}

} // namespace

template <class F>
auto AzureGuest::later(F f)
{
    return [self = QPointer<AzureGuest>(this), f](auto&&... a) {
        if (self) f(std::forward<decltype(a)>(a)...);
    };
}

AzureGuest::AzureGuest(AzureClient* client, std::string key, MakeConsole makeConsole, QWidget* parent)
    : GuestTab(std::move(makeConsole), parent), client_(client), key_(std::move(key))
{
    addWidgetPage(tr("Overview"), "info", overviewPage());
    addConsolePage(tr("Serial Console"), "terminal", {});
    addWidgetPage(tr("Activity Log"), "list", activityPage());
    addWidgetPage(tr("Metrics"), "chart-line", metricsPage());
    addWidgetPage(tr("Boot Diagnostics"), "image", bootPage());
    addWidgetPage(tr("Run Command"), "square-terminal", runPage());
    addWidgetPage(tr("Disks"), "hard-drive", disksPage());
    addWidgetPage(tr("Size"), "cpu", sizePage());
    addWidgetPage(tr("Auto-shutdown"), "clock", shutdownPage());
    addWidgetPage(tr("Reset Password"), "key-round", passwordPage());
    connect(client, &AzureClient::changed, this, [this] {
        for (const auto& f : follow_) f();
    });
    for (const auto& f : follow_) f();
    rail_->setCurrentRow(0);
}

QString AzureGuest::name() const
{
    const Vm* v = vm();
    return v ? QString::fromStdString(v->name) : QString::fromStdString(key_).section(QLatin1Char('/'), -1);
}

const Vm* AzureGuest::vm() const { return client_ ? client_->vm(key_) : nullptr; }

QString AzureGuest::path(const QString& tail) const
{
    const Vm* v = vm();
    return v ? QString::fromStdString(v->id) + tail : QString();
}

QString AzureGuest::subscriptionPath(const QString& tail) const
{
    const Vm* v = vm();
    return v ? u"/subscriptions/"_s + QString::fromStdString(v->subscription) + tail : QString();
}

QString AzureGuest::groupPath(const QString& tail) const
{
    const Vm* v = vm();
    return v ? subscriptionPath(u"/resourceGroups/"_s + QString::fromStdString(v->resourceGroup) + tail) : QString();
}

AzureClient::Fail AzureGuest::failure(QLabel* note)
{
    return later([note](const QString& message) {
        note->setForegroundRole(QPalette::WindowText);
        note->setText(message);
    });
}

void AzureGuest::warn(const QString& text) { QMessageBox::warning(this, name(), text); }

void AzureGuest::shown()
{
    if (const auto it = loaders_.find(stack_->currentWidget()); it != loaders_.end() && client_ && vm()) it->second();
}

// as `az vm update`: the model as it is now, changed, put back without what Azure keeps for itself
void AzureGuest::putVm(std::function<void(QJsonObject& vm)> change, std::function<void()> done, const AzureClient::Fail& onFail)
{
    if (!client_ || !vm()) return;
    const QString at = path(u"?api-version="_s + computeApi);
    client_->call("GET", at, {}, later([this, at, change, done, onFail](const QByteArray& body) {
        QJsonObject model = parsed(body);
        model.remove(u"resources"_s);
        QJsonObject p = sub(model, "properties");
        for (const char* key : {"instanceView", "provisioningState", "vmId", "timeCreated"}) p.remove(QLatin1String(key));
        model[u"properties"_s] = p;
        change(model);
        if (client_) client_->run("PUT", at, json(model), later([this, done](const QByteArray&) {
            if (client_) client_->refresh();
            done();
        }), onFail);
    }), onFail);
}

// Overview ------------------------------------------------------------------------------------------------------------------------

QWidget* AzureGuest::overviewPage()
{
    auto* box = new QGroupBox;
    auto* rows = new QGridLayout(box);
    rows->setColumnStretch(2, 1);
    rows->setVerticalSpacing(6);
    int at = 0;
    auto row = [&](const char* icon, const QString& title, bool copy = false) {
        auto* i = new QLabel;
        i->setPixmap(icons::lucide(icon).pixmap(16, 16));
        auto* value = new QLabel(QStringLiteral("…"));
        value->setTextInteractionFlags(Qt::TextSelectableByMouse);
        value->setWordWrap(!copy);
        rows->addWidget(i, at, 0);
        rows->addWidget(new QLabel(title), at, 1);
        rows->addWidget(copy ? copyable(value) : value, at++, 2);
        return value;
    };
    auto gap = [&] { rows->setRowMinimumHeight(at++, 8); };
    QLabel* status = row("info", tr("Status"));
    QLabel* size = row("cpu", tr("Size"));
    QLabel* os = row("app-window", tr("Operating system"));
    QLabel* image = row("disc", tr("Image"));
    QLabel* computer = row("tag", tr("Computer name"));
    QLabel* admin = row("user", tr("Administrator"));
    gap();
    QLabel* publicIp = row("globe", tr("Public IP address"), true);
    QLabel* privateIp = row("network", tr("Private IP address"), true);
    QLabel* vnet = row("network", tr("Virtual network"));
    gap();
    QLabel* location = row("map-pin", tr("Location"));
    QLabel* group = row("folder", tr("Resource group"));
    QLabel* subscription = row("key-round", tr("Subscription"));
    gap();
    QLabel* disks = row("hard-drive", tr("Disks"));
    QLabel* boot = row("image", tr("Boot diagnostics"));
    QLabel* agent = row("activity", tr("VM agent"));
    QLabel* created = row("calendar", tr("Created"));
    rows->setRowStretch(at, 1);

    auto* tagBox = new QGroupBox(tr("Tags"));
    auto* tags = table({tr("Name"), tr("Value")});
    tags->setAlternatingRowColors(false);
    (new QVBoxLayout(tagBox))->addWidget(tags);

    auto* page = new QWidget;
    auto* top = new QHBoxLayout(page);
    top->setContentsMargins(0, 0, 0, 0);
    top->addWidget(box, 3);
    top->addWidget(tagBox, 2);

    auto sizes = std::make_shared<std::vector<azure::Size>>();
    auto view = std::make_shared<QJsonObject>(); // its instance view: the OS and agent while it runs
    auto fill = [=, this] {
        const Vm* v = vm();
        if (!v) return;
        box->setTitle(QString::fromStdString(v->name));
        const QJsonObject p = sub(v->model, "properties"), storage = sub(p, "storageProfile"), ref = sub(storage, "imageReference");
        status->setText(azure::powerText(*v));
        QString sizeText = QString::fromStdString(v->size);
        for (const azure::Size& s : *sizes)
            if (s.name == sizeText) sizeText = tr("%1 (%n vCPU(s), %2 memory)", nullptr, s.cores).arg(sizeText, memoryText(s.memoryMb));
        size->setText(sizeText);
        const QString osName = text(*view, "osName"), osVersion = text(*view, "osVersion");
        os->setText(osName.isEmpty() ? QString::fromStdString(v->os) : osVersion.isEmpty() ? osName : tr("%1 (%2)").arg(osName, osVersion));
        image->setText(!text(ref, "offer").isEmpty() ? QStringList{text(ref, "publisher"), text(ref, "offer"), text(ref, "sku"),
                                                                   text(ref, "exactVersion").isEmpty() ? text(ref, "version") : text(ref, "exactVersion")}
                                                           .join(u" · "_s)
                       : !text(ref, "id").isEmpty() ? text(ref, "id").section(QLatin1Char('/'), -1)
                                                    : tr("—"));
        const QString name = text(sub(p, "osProfile"), "computerName");
        computer->setText(name.isEmpty() ? text(*view, "computerName").isEmpty() ? tr("—") : text(*view, "computerName") : name);
        admin->setText(v->admin.empty() ? tr("—") : QString::fromStdString(v->admin));
        publicIp->setText(v->publicIp.empty() ? tr("—") : QString::fromStdString(v->publicIp));
        privateIp->setText(v->privateIp.empty() ? tr("—") : QString::fromStdString(v->privateIp));
        const QString subnet = QString::fromStdString(v->subnet);
        vnet->setText(subnet.isEmpty() ? tr("—") : tr("%1 / %2").arg(azure::idPart(subnet, u"virtualNetworks"_s), azure::idPart(subnet, u"subnets"_s)));
        QStringList zones;
        for (const QJsonValue& z : v->model.value(u"zones"_s).toArray()) zones << z.toString();
        location->setText(zones.isEmpty() ? QString::fromStdString(v->location) : tr("%1 (zone %2)").arg(QString::fromStdString(v->location), zones.join(u", "_s)));
        group->setText(QString::fromStdString(v->resourceGroup));
        QString subName = QString::fromStdString(v->subscription);
        if (client_)
            for (const azure::Subscription& s : client_->subscriptions())
                if (QString::fromStdString(s.id).compare(subName, Qt::CaseInsensitive) == 0) subName = QString::fromStdString(s.name);
        subscription->setText(subName);
        const QJsonObject osDisk = sub(storage, "osDisk");
        disks->setText(tr("%1 and %n data disk(s)", nullptr, int(storage.value(u"dataDisks"_s).toArray().size())).arg(text(osDisk, "name")));
        boot->setText(!v->bootDiagnostics ? tr("Off")
                      : text(sub(sub(p, "diagnosticsProfile"), "bootDiagnostics"), "storageUri").isEmpty() ? tr("On, in managed storage")
                                                                                                            : tr("On, in its own storage account"));
        const QJsonObject vmAgent = sub(*view, "vmAgent");
        const QJsonArray agentStatus = vmAgent.value(u"statuses"_s).toArray();
        agent->setText(v->power != "running" ? tr("—")
                       : agentStatus.isEmpty() ? tr("Not reporting")
                                               : tr("%1 (version %2)").arg(text(agentStatus.first().toObject(), "displayStatus"), text(vmAgent, "vmAgentVersion")));
        created->setText(when(QDateTime::fromString(text(p, "timeCreated"), Qt::ISODateWithMs)));
        const QJsonObject tagMap = v->model.value(u"tags"_s).toObject();
        tags->clear();
        for (auto it = tagMap.begin(); it != tagMap.end(); ++it) new QTreeWidgetItem(tags, {it.key(), it.value().toString()});
        if (tagMap.isEmpty()) new QTreeWidgetItem(tags, {tr("No tags")});
    };
    follow_.push_back(fill);
    loaders_[page] = [=, this] {
        fill();
        client_->call("GET", path(u"/instanceView?api-version="_s + computeApi), {}, later([=](const QByteArray& body) {
            *view = parsed(body);
            fill();
        }), [](const QString&) {});
        if (sizes->empty())
            client_->list(path(u"/vmSizes?api-version="_s + computeApi), later([=](const QJsonArray& list) {
                *sizes = azure::sizes(list);
                fill();
            }), [](const QString&) {});
    };
    return page;
}

// Metrics -------------------------------------------------------------------------------------------------------------------------

QWidget* AzureGuest::metricsPage()
{
    auto* timeframe = new QComboBox;
    struct Span {
        const char* name;
        int seconds, interval; // the whole span, one sample
        const char* iso;       // the interval as Azure Monitor takes it
    };
    static const Span spans[] = {{QT_TR_NOOP("Hour"), 3600, 60, "PT1M"},
                                 {QT_TR_NOOP("Day"), 86400, 300, "PT5M"},
                                 {QT_TR_NOOP("Week"), 7 * 86400, 1800, "PT30M"},
                                 {QT_TR_NOOP("Month"), 30 * 86400, 21600, "PT6H"}};
    for (const Span& s : spans) timeframe->addItem(tr(s.name));
    const QColor blue(0x11, 0x5f, 0xa6), green(0x94, 0xae, 0x0a);
    const std::vector<RrdChart*> charts{new RrdChart(tr("CPU Usage"), {{u"cpu"_s, tr("CPU usage"), blue}}, RrdChart::Percent),
                                        new RrdChart(tr("Available Memory"), {{u"mem"_s, tr("Available"), blue}}, RrdChart::Bytes),
                                        new RrdChart(tr("Network Traffic"), {{u"netin"_s, tr("Incoming"), blue}, {u"netout"_s, tr("Outgoing"), green}}, RrdChart::Rate),
                                        new RrdChart(tr("Disk IO"), {{u"diskread"_s, tr("Reads"), blue}, {u"diskwrite"_s, tr("Writes"), green}}, RrdChart::Rate)};
    QLabel* note = noteLabel();
    auto* content = new QWidget;
    auto* layout = new QVBoxLayout(content);
    layout->setContentsMargins(0, 0, 8, 0);
    auto* bar = new QHBoxLayout;
    bar->addWidget(note, 1);
    bar->addWidget(timeframe);
    layout->addLayout(bar);
    for (RrdChart* c : charts) layout->addWidget(c);
    layout->addStretch();
    auto* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(content);

    auto load = [=, this] {
        if (!client_ || !vm()) return;
        const Span& s = spans[std::max(0, timeframe->currentIndex())];
        const QDateTime end = QDateTime::currentDateTimeUtc(), start = end.addSecs(-s.seconds);
        const QString names = u"Percentage CPU,Available Memory Bytes,Network In Total,Network Out Total,Disk Read Bytes,Disk Write Bytes"_s;
        const QString query = u"/providers/Microsoft.Insights/metrics?api-version=2018-01-01&metricnames=%1&timespan=%2/%3&interval=%4&aggregation=Average,Total"_s
                                  .arg(QString::fromLatin1(QUrl::toPercentEncoding(names, ",")), start.toString(Qt::ISODate), end.toString(Qt::ISODate),
                                       QLatin1String(s.iso));
        note->setForegroundRole(QPalette::PlaceholderText);
        note->setText(tr("From Azure Monitor, each point the average of %1:").arg(s.interval < 3600 ? tr("%n minute(s)", nullptr, s.interval / 60)
                                                                                                  : tr("%n hour(s)", nullptr, s.interval / 3600)));
        client_->call("GET", path(query), {}, later([=](const QByteArray& body) {
            auto rrd = std::make_shared<const proxmox::Rrd>(azure::metrics(body, s.interval));
            for (RrdChart* c : charts) c->setData(rrd);
        }), failure(note));
    };
    connect(timeframe, &QComboBox::currentIndexChanged, scroll, load);
    auto* timer = new QTimer(scroll);
    timer->setInterval(60000);
    connect(timer, &QTimer::timeout, scroll, [scroll, load] {
        if (scroll->isVisible()) load();
    });
    timer->start();
    loaders_[scroll] = load;
    return scroll;
}

// Activity Log --------------------------------------------------------------------------------------------------------------------

QWidget* AzureGuest::activityPage()
{
    auto* refresh = button("refresh-cw", tr("&Refresh"));
    QLabel* note = noteLabel();
    auto* list = table({tr("Operation"), tr("Status"), tr("Time"), tr("Initiated by")});
    auto* details = new QPlainTextEdit;
    details->setReadOnly(true);
    details->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    details->setPlaceholderText(tr("The selected event's details"));
    auto* split = new QSplitter(Qt::Vertical);
    split->addWidget(list);
    split->addWidget(details);
    split->setStretchFactor(0, 3);
    split->setStretchFactor(1, 1);
    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* bar = new QHBoxLayout;
    bar->addWidget(note, 1);
    bar->addWidget(refresh);
    layout->addLayout(bar);
    layout->addWidget(split, 1);
    auto events = std::make_shared<std::vector<azure::Event>>();
    connect(list, &QTreeWidget::currentItemChanged, details, [=](QTreeWidgetItem* item) {
        const int i = item ? item->data(0, Qt::UserRole).toInt() : -1;
        details->setPlainText(i >= 0 && i < int(events->size()) ? QString::fromUtf8(QJsonDocument((*events)[size_t(i)].raw).toJson()) : QString());
    });
    auto load = [=, this] {
        const Vm* v = vm();
        if (!client_ || !v) return;
        const QDateTime end = QDateTime::currentDateTimeUtc(), start = end.addDays(-30);
        const QString filter = u"eventTimestamp ge '%1' and eventTimestamp le '%2' and resourceUri eq '%3'"_s.arg(
            start.toString(Qt::ISODate), end.toString(Qt::ISODate), QString::fromStdString(v->id));
        note->setForegroundRole(QPalette::PlaceholderText);
        note->setText(tr("Loading…"));
        client_->list(subscriptionPath(u"/providers/Microsoft.Insights/eventtypes/management/values?api-version=2015-04-01&$filter="_s +
                                       QString::fromLatin1(QUrl::toPercentEncoding(filter))),
                      later([=](const QJsonArray& value) {
                          *events = azure::events(value);
                          list->clear();
                          for (size_t i = 0; i < events->size(); ++i) {
                              const azure::Event& e = (*events)[i];
                              auto* item = new QTreeWidgetItem(list, {e.operation, e.status, when(e.time), e.caller});
                              item->setData(0, Qt::UserRole, int(i));
                              item->setToolTip(0, e.message.isEmpty() ? e.operation : e.message);
                              if (e.status.contains(u"Fail"_s, Qt::CaseInsensitive) || e.level == u"Error"_s)
                                  item->setForeground(1, QColor(0xda, 0x44, 0x53));
                          }
                          note->setText(tr("Its last 30 days, the newest first: %n event(s)", nullptr, int(events->size())));
                      }),
                      failure(note));
    };
    connect(refresh, &QPushButton::clicked, page, load);
    loaders_[page] = load;
    return page;
}

// Boot Diagnostics ----------------------------------------------------------------------------------------------------------------

QWidget* AzureGuest::bootPage()
{
    QLabel* note = noteLabel();
    auto* refresh = button("refresh-cw", tr("&Refresh"));
    auto* enable = button("power", tr("&Enable"));
    enable->setToolTip(tr("Turns boot diagnostics on, in managed storage: its screenshot, serial log and serial console"));
    auto* shot = new QLabel;
    shot->setAlignment(Qt::AlignCenter);
    shot->setMinimumSize(200, 150);
    auto* log = new QPlainTextEdit;
    log->setReadOnly(true);
    log->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    log->setPlaceholderText(tr("No serial log"));
    auto* tabs = new QSplitter(Qt::Vertical);
    tabs->addWidget(shot);
    tabs->addWidget(log);
    tabs->setStretchFactor(0, 3);
    tabs->setStretchFactor(1, 2);
    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* bar = new QHBoxLayout;
    bar->addWidget(note, 1);
    bar->addWidget(enable);
    bar->addWidget(refresh);
    layout->addLayout(bar);
    layout->addWidget(tabs, 1);
    auto image = std::make_shared<QPixmap>();
    auto show = [shot, image] {
        if (image->isNull()) return;
        shot->setPixmap(image->scaled(shot->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation));
    };
    auto load = [=, this] {
        const Vm* v = vm();
        if (!client_ || !v) return;
        enable->setVisible(!v->bootDiagnostics);
        note->setForegroundRole(QPalette::PlaceholderText);
        if (!v->bootDiagnostics) {
            note->setText(tr("Boot diagnostics are off: no screenshot, serial log or serial console."));
            shot->clear();
            log->clear();
            return;
        }
        note->setText(tr("Loading…"));
        client_->call("POST", path(u"/retrieveBootDiagnosticsData?api-version=%1&sasUriExpirationTimeInMinutes=10"_s.arg(computeApi)), {},
                      later([=, this](const QByteArray& body) {
                          const QJsonObject o = parsed(body);
                          note->setText(tr("Its screen and serial log as Azure last kept them, %1").arg(QLocale().toString(QTime::currentTime(), QLocale::ShortFormat)));
                          const QUrl screenshot(text(o, "consoleScreenshotBlobUri")), serial(text(o, "serialConsoleLogBlobUri"));
                          if (!client_) return;
                          if (screenshot.isValid() && !screenshot.isEmpty())
                              client_->fetch(screenshot, later([=](const QByteArray& data) {
                                  *image = QPixmap::fromImage(QImage::fromData(data));
                                  if (image->isNull()) shot->setText(tr("No screenshot"));
                                  show();
                              }), later([shot](const QString& error) { shot->setText(tr("No screenshot: %1").arg(error)); }));
                          else shot->setText(tr("No screenshot"));
                          if (serial.isValid() && !serial.isEmpty())
                              client_->fetch(serial, later([log](const QByteArray& data) {
                                  log->setPlainText(QString::fromUtf8(data));
                                  log->moveCursor(QTextCursor::End);
                              }), later([log](const QString& error) { log->setPlainText(tr("No serial log: %1").arg(error)); }));
                          else log->clear();
                      }),
                      failure(note));
    };
    connect(refresh, &QPushButton::clicked, page, load);
    connect(enable, &QPushButton::clicked, page, [=, this] {
        if (!client_) return;
        enable->setEnabled(false);
        note->setText(tr("Turning boot diagnostics on…"));
        const AzureClient::Fail failed = failure(note);
        client_->run("PATCH", path(u"?api-version="_s + computeApi), R"({"properties":{"diagnosticsProfile":{"bootDiagnostics":{"enabled":true}}}})",
                     later([=, this](const QByteArray&) {
                         enable->setEnabled(true);
                         note->setText(tr("Boot diagnostics are on. The screenshot comes once it has started with them."));
                         if (client_) client_->refresh();
                     }),
                     later([failed, enable](const QString& e) {
                         enable->setEnabled(true);
                         failed(e);
                     }));
    });
    follow_.push_back([=, this] {
        const Vm* v = vm();
        if (v && enable->isVisible() && v->bootDiagnostics && page->isVisible()) load(); // turned on
    });
    loaders_[page] = load;
    return page;
}

// Run Command ---------------------------------------------------------------------------------------------------------------------

QWidget* AzureGuest::runPage()
{
    auto* command = new QComboBox;
    QLabel* about = noteLabel();
    auto* parameters = new QTableWidget(0, 2);
    parameters->setHorizontalHeaderLabels({tr("Parameter"), tr("Value")});
    parameters->horizontalHeader()->setStretchLastSection(true);
    parameters->verticalHeader()->hide();
    parameters->setMaximumHeight(120);
    parameters->hide();
    auto* script = new CodeEditor(syntax::Language::Shell);
    auto* run = button("play", tr("R&un"));
    QLabel* note = noteLabel();
    auto* output = new QPlainTextEdit;
    output->setReadOnly(true);
    output->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    output->setPlaceholderText(tr("Its output"));
    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* top = new QHBoxLayout;
    auto* label = new QLabel(tr("&Command:"));
    label->setBuddy(command);
    top->addWidget(label);
    top->addWidget(command, 1);
    layout->addLayout(top);
    layout->addWidget(about);
    layout->addWidget(parameters);
    auto* split = new QSplitter(Qt::Vertical);
    split->addWidget(script);
    auto* lower = new QWidget;
    auto* lowerLayout = new QVBoxLayout(lower);
    lowerLayout->setContentsMargins(0, 0, 0, 0);
    auto* bar = new QHBoxLayout;
    bar->addWidget(note, 1);
    bar->addWidget(run);
    lowerLayout->addLayout(bar);
    lowerLayout->addWidget(output, 1);
    split->addWidget(lower);
    layout->addWidget(split, 1);

    struct State {
        bool loaded = false, running = false;
        std::map<QString, QJsonObject> details; // a command's script and parameters
    };
    auto state = std::make_shared<State>();
    auto isScript = [](const QString& id) { return id == u"RunPowerShellScript"_s || id == u"RunShellScript"_s; };
    auto update = [=, this] {
        const Vm* v = vm();
        run->setEnabled(v && v->power == "running" && !state->running && command->count() > 0);
        run->setToolTip(v && v->power != "running" ? tr("It runs in the VM: start it first") : QString());
    };
    auto showCommand = [=, this] {
        const QString id = command->currentData().toString();
        const bool own = isScript(id), wasBuiltIn = script->isReadOnly();
        script->setReadOnly(!own);
        if (const Vm* v = vm()) script->setLanguage(v->os == "Windows" ? syntax::Language::PowerShell : syntax::Language::Shell);
        about->setText(command->currentData(Qt::ToolTipRole).toString());
        auto fill = [=](const QJsonObject& d) {
            if (!own) script->setPlainText(QVariant(d.value(u"script"_s).toVariant()).toStringList().join(QLatin1Char('\n')));
            parameters->setRowCount(0);
            for (const QJsonValue& p : d.value(u"parameters"_s).toArray()) {
                const QJsonObject o = p.toObject();
                const int r = parameters->rowCount();
                parameters->insertRow(r);
                auto* key = new QTableWidgetItem(text(o, "name"));
                key->setFlags(key->flags() & ~Qt::ItemIsEditable);
                key->setToolTip(o.value(u"required"_s).toBool() ? tr("Required") : tr("Optional"));
                parameters->setItem(r, 0, key);
                parameters->setItem(r, 1, new QTableWidgetItem(o.value(u"defaultValue"_s).toVariant().toString()));
            }
            parameters->setVisible(parameters->rowCount() > 0);
        };
        if (own) {
            parameters->setRowCount(0);
            parameters->hide();
            if (wasBuiltIn) script->clear(); // the user's own script stays
            return;
        }
        script->setPlainText(tr("Loading…"));
        if (const auto d = state->details.find(id); d != state->details.end()) return fill(d->second);
        const Vm* v = vm();
        if (!client_ || !v) return;
        client_->call("GET", subscriptionPath(u"/providers/Microsoft.Compute/locations/%1/runCommands/%2?api-version=%3"_s.arg(
                                 QString::fromStdString(v->location), id, computeApi)),
                      {}, later([=](const QByteArray& body) {
                          state->details[id] = parsed(body);
                          if (command->currentData().toString() == id) fill(state->details[id]);
                      }),
                      later([script](const QString& e) { script->setPlainText(e); }));
    };
    connect(command, &QComboBox::currentIndexChanged, page, showCommand);
    connect(run, &QPushButton::clicked, page, [=, this] {
        if (!client_ || !vm()) return;
        const QString id = command->currentData().toString();
        QJsonObject body{{u"commandId"_s, id}};
        if (isScript(id)) body[u"script"_s] = QJsonArray::fromStringList(script->toPlainText().split(QLatin1Char('\n')));
        QJsonArray values;
        for (int r = 0; r < parameters->rowCount(); ++r)
            if (const QString v = parameters->item(r, 1) ? parameters->item(r, 1)->text() : QString(); !v.isEmpty())
                values.append(QJsonObject{{u"name"_s, parameters->item(r, 0)->text()}, {u"value"_s, v}});
        if (!values.isEmpty()) body[u"parameters"_s] = values;
        state->running = true;
        update();
        note->setForegroundRole(QPalette::PlaceholderText);
        note->setText(tr("Running… Azure runs one command at a time in a VM, through its agent; it can take a minute or more."));
        output->clear();
        const QTime started = QTime::currentTime();
        client_->run("POST", path(u"/runCommand?api-version="_s + computeApi), json(body), later([=](const QByteArray& answer) {
            state->running = false;
            update();
            bool failed = false;
            output->setPlainText(azure::runOutput(answer, &failed));
            note->setForegroundRole(failed ? QPalette::WindowText : QPalette::PlaceholderText);
            note->setText((failed ? tr("Failed, after %n second(s)", nullptr, started.secsTo(QTime::currentTime()))
                                  : tr("Finished, after %n second(s)", nullptr, started.secsTo(QTime::currentTime()))));
        }), later([=](const QString& e) {
            state->running = false;
            update();
            note->setForegroundRole(QPalette::WindowText);
            note->setText(e);
        }));
    });
    follow_.push_back(update);
    loaders_[page] = [=, this] {
        update();
        const Vm* v = vm();
        if (state->loaded || !v) return;
        state->loaded = true;
        const QString os = QString::fromStdString(v->os);
        auto add = [=](const QString& id, const QString& label, const QString& description) {
            command->addItem(label.isEmpty() ? id : label, id);
            command->setItemData(command->count() - 1, description.isEmpty() ? label : description, Qt::ToolTipRole);
        };
        client_->list(subscriptionPath(u"/providers/Microsoft.Compute/locations/%1/runCommands?api-version=%2"_s.arg(QString::fromStdString(v->location), computeApi)),
                      later([=](const QJsonArray& value) {
                          const QSignalBlocker block(command);
                          command->clear();
                          std::vector<QJsonObject> found;
                          for (const QJsonValue& c : value)
                              if (text(c.toObject(), "osType").compare(os, Qt::CaseInsensitive) == 0) found.push_back(c.toObject());
                          std::stable_sort(found.begin(), found.end(), [&](const QJsonObject& a, const QJsonObject& b) {
                              return isScript(text(a, "id")) > isScript(text(b, "id")); // the script first
                          });
                          for (const QJsonObject& c : found) add(text(c, "id"), text(c, "label"), text(c, "description"));
                          if (command->count() == 0) add(os == u"Windows"_s ? u"RunPowerShellScript"_s : u"RunShellScript"_s, {}, {});
                          showCommand();
                          update();
                      }),
                      later([=](const QString& e) {
                          state->loaded = false;
                          const QSignalBlocker block(command);
                          command->clear();
                          add(os == u"Windows"_s ? u"RunPowerShellScript"_s : u"RunShellScript"_s, os == u"Windows"_s ? tr("PowerShell script") : tr("Shell script"), {});
                          showCommand();
                          update();
                          note->setText(e);
                      }));
    };
    return page;
}

// Disks ---------------------------------------------------------------------------------------------------------------------------

QWidget* AzureGuest::disksPage()
{
    auto* disks = table({tr("Name"), tr("LUN"), tr("Size"), tr("Storage type"), tr("Caching"), tr("State")});
    auto* snaps = table({tr("Snapshot"), tr("Of disk"), tr("Created"), tr("Size")});
    auto* take = button("camera", tr("&Take Snapshot…"));
    auto* restore = button("rotate-ccw", tr("&Restore…"));
    auto* remove = button("trash", tr("&Delete Snapshot"));
    auto* refresh = button("refresh-cw", tr("Re&fresh"));
    take->setToolTip(tr("Of the selected disk: also while it runs, as at a sudden power cut"));
    restore->setToolTip(tr("Makes a new disk from the selected snapshot and puts it in its disk's place; the VM must be stopped"));
    QLabel* note = noteLabel();
    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* bar = new QHBoxLayout;
    bar->addWidget(note, 1);
    bar->addWidget(refresh);
    layout->addLayout(bar);
    layout->addWidget(disks, 2);
    auto* snapBar = new QHBoxLayout;
    snapBar->addWidget(new QLabel(tr("Snapshots of its disks")), 1);
    snapBar->addWidget(take);
    snapBar->addWidget(restore);
    snapBar->addWidget(remove);
    layout->addLayout(snapBar);
    layout->addWidget(snaps, 3);

    struct State {
        std::vector<azure::Disk> disks;
        std::vector<azure::Snapshot> snapshots;
        bool busy = false;
    };
    auto state = std::make_shared<State>();
    auto selectedDisk = [=]() -> const azure::Disk* {
        const QTreeWidgetItem* i = disks->currentItem();
        const int at = i ? i->data(0, Qt::UserRole).toInt() : -1;
        return at >= 0 && at < int(state->disks.size()) ? &state->disks[size_t(at)] : nullptr;
    };
    auto selectedSnapshot = [=]() -> const azure::Snapshot* {
        const QTreeWidgetItem* i = snaps->currentItem();
        const int at = i ? i->data(0, Qt::UserRole).toInt() : -1;
        return at >= 0 && at < int(state->snapshots.size()) ? &state->snapshots[size_t(at)] : nullptr;
    };
    auto update = [=, this] {
        const Vm* v = vm();
        take->setEnabled(!state->busy && selectedDisk() && !selectedDisk()->id.isEmpty());
        remove->setEnabled(!state->busy && selectedSnapshot());
        restore->setEnabled(!state->busy && selectedSnapshot() && v && (v->power == "deallocated" || v->power == "stopped"));
    };
    auto fill = [=] {
        disks->clear();
        for (size_t i = 0; i < state->disks.size(); ++i) {
            const azure::Disk& d = state->disks[i];
            auto* item = new QTreeWidgetItem(disks, {d.name, d.lun < 0 ? tr("OS disk") : QString::number(d.lun), d.sizeGb ? tr("%1 GiB").arg(d.sizeGb) : QString(),
                                                     d.sku, d.caching, d.state});
            item->setData(0, Qt::UserRole, int(i));
        }
        snaps->clear();
        for (size_t i = 0; i < state->snapshots.size(); ++i) {
            const azure::Snapshot& s = state->snapshots[i];
            QString of = s.source.section(QLatin1Char('/'), -1);
            for (const azure::Disk& d : state->disks)
                if (d.id == s.disk && d.id.compare(s.source, Qt::CaseInsensitive) != 0) of = tr("%1 (restored to %2)").arg(of, d.name);
            auto* item = new QTreeWidgetItem(snaps, {s.name, of, when(s.created), s.sizeGb ? tr("%1 GiB").arg(s.sizeGb) : QString()});
            item->setData(0, Qt::UserRole, int(i));
        }
        if (disks->topLevelItemCount()) disks->setCurrentItem(disks->topLevelItem(0));
        update();
    };
    std::shared_ptr<std::function<void()>> load = std::make_shared<std::function<void()>>();
    auto show = [=, this](const QJsonObject& model) {
        auto found = std::make_shared<QJsonArray>();
        auto pending = std::make_shared<int>(1);
        auto finish = [=, this] {
            if (--*pending > 0) return;
            state->disks = azure::disks(model, *found);
            if (!client_) return;
            client_->list(subscriptionPath(u"/providers/Microsoft.Compute/snapshots?api-version="_s + diskApi), later([=](const QJsonArray& value) {
                state->snapshots = azure::snapshots(value, state->disks);
                note->setText(tr("%n disk(s), %1", nullptr, int(state->disks.size())).arg(tr("%n snapshot(s)", nullptr, int(state->snapshots.size()))));
                fill();
            }), later([=, this](const QString& e) {
                state->snapshots.clear();
                fill();
                failure(note)(e);
            }));
        };
        for (const azure::Disk& d : azure::disks(model, {})) {
            if (d.id.isEmpty() || !client_) continue;
            ++*pending;
            client_->call("GET", d.id + u"?api-version="_s + diskApi, {}, later([=](const QByteArray& body) {
                found->append(parsed(body));
                finish();
            }), later([=](const QString&) { finish(); }));
        }
        finish();
    };
    *load = [=, this] {
        if (!client_ || !vm()) return;
        note->setForegroundRole(QPalette::PlaceholderText);
        note->setText(tr("Loading…"));
        // its model as it is now: the list's may be from before a disk was swapped
        client_->call("GET", path(u"?api-version="_s + computeApi), {}, later([show](const QByteArray& body) { show(parsed(body)); }), failure(note));
    };
    connect(disks, &QTreeWidget::currentItemChanged, page, update);
    connect(snaps, &QTreeWidget::currentItemChanged, page, update);
    connect(refresh, &QPushButton::clicked, page, [load] { (*load)(); });
    auto busy = [=](const QString& what) {
        state->busy = true;
        update();
        note->setForegroundRole(QPalette::PlaceholderText);
        note->setText(what);
    };
    auto finished = [=, this](const QString& what) {
        return later([=](const QByteArray&) {
            state->busy = false;
            note->setText(what);
            (*load)();
        });
    };
    auto failed = [=, this] {
        return later([=, this](const QString& e) {
            state->busy = false;
            update();
            failure(note)(e);
        });
    };
    connect(take, &QPushButton::clicked, page, [=, this] {
        const azure::Disk* selected = selectedDisk();
        const Vm* v = vm();
        if (!selected || !v || !client_) return;
        const azure::Disk disk = *selected; // the dialog's event loop may reload both
        const QString location = disk.location.isEmpty() ? QString::fromStdString(v->location) : disk.location, group = QString::fromStdString(v->resourceGroup);
        QDialog dialog(this);
        dialog.setWindowTitle(tr("Take Snapshot"));
        auto* name = new QLineEdit(u"%1-snapshot-%2"_s.arg(disk.name, QDateTime::currentDateTime().toString(u"yyyyMMdd-HHmm"_s)).left(80));
        auto* incremental = new QCheckBox(tr("&Incremental"));
        incremental->setChecked(true);
        incremental->setToolTip(tr("Keeps only what changed since its disk's last snapshot: cheaper, in standard HDD storage"));
        QLabel* about = noteLabel();
        about->setText(tr("Of %1, into resource group %2. Azure charges for its storage until it is deleted.").arg(disk.name, group));
        auto* form = new QFormLayout;
        form->addRow(tr("&Name:"), name);
        form->addRow(QString(), incremental);
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        buttons->button(QDialogButtonBox::Ok)->setText(tr("&Take"));
        connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        auto* l = new QVBoxLayout(&dialog);
        l->addLayout(form);
        l->addWidget(about);
        l->addWidget(buttons);
        dialog.resize(480, dialog.sizeHint().height());
        if (dialog.exec() != QDialog::Accepted || name->text().trimmed().isEmpty() || !client_) return;
        const QString snapshot = name->text().trimmed();
        const QJsonObject body{{u"location"_s, location},
                               {u"sku"_s, QJsonObject{{u"name"_s, u"Standard_LRS"_s}}},
                               {u"properties"_s, QJsonObject{{u"creationData"_s, QJsonObject{{u"createOption"_s, u"Copy"_s}, {u"sourceResourceId"_s, disk.id}}},
                                                             {u"incremental"_s, incremental->isChecked()}}}};
        busy(tr("Taking snapshot %1…").arg(snapshot));
        client_->run("PUT", groupPath(u"/providers/Microsoft.Compute/snapshots/%1?api-version=%2"_s.arg(QString::fromLatin1(QUrl::toPercentEncoding(snapshot)), diskApi)),
                     json(body), finished(tr("Snapshot %1 taken.").arg(snapshot)), failed());
    });
    connect(remove, &QPushButton::clicked, page, [=, this] {
        const azure::Snapshot* s = selectedSnapshot();
        if (!s || !client_) return;
        const QString snapshot = s->name, id = s->id;
        if (!prompts::confirm(this, tr("Delete Snapshot"), tr("Delete snapshot %1? It can't be restored from afterwards.").arg(snapshot), tr("&Delete"))) return;
        if (!client_) return;
        busy(tr("Deleting snapshot %1…").arg(snapshot));
        client_->run("DELETE", id + u"?api-version="_s + diskApi, {}, finished(tr("Snapshot %1 deleted.").arg(snapshot)), failed());
    });
    connect(restore, &QPushButton::clicked, page, [=, this] {
        const azure::Snapshot* s = selectedSnapshot();
        const Vm* v = vm();
        if (!s || !v || !client_) return;
        const auto d = std::find_if(state->disks.begin(), state->disks.end(), [&](const azure::Disk& x) { return x.id == s->disk; });
        if (d == state->disks.end()) return warn(tr("Its disk is no longer attached to %1.").arg(name()));
        const azure::Disk disk = *d;
        const QString snapshotId = s->id, snapshot = s->name;
        const QString newName = u"%1-restored-%2"_s.arg(disk.name.section(u"-restored-"_s, 0, 0), QDateTime::currentDateTime().toString(u"yyyyMMdd-HHmm"_s)).left(80);
        if (!prompts::confirm(this, tr("Restore Snapshot"),
                              tr("Make disk %1 from snapshot %2 and put it in place of %3?\n\n%3 stays in the resource group, detached: delete it in the "
                                 "Azure portal once it is not needed, Azure charges for it until then.")
                                  .arg(newName, snapshot, disk.name),
                              tr("&Restore")))
            return;
        if (!client_) return;
        QJsonObject body{{u"location"_s, disk.location.isEmpty() ? QString::fromStdString(v->location) : disk.location},
                         {u"properties"_s, QJsonObject{{u"creationData"_s, QJsonObject{{u"createOption"_s, u"Copy"_s}, {u"sourceResourceId"_s, snapshotId}}}}}};
        if (!disk.sku.isEmpty()) body[u"sku"_s] = QJsonObject{{u"name"_s, disk.sku}};
        if (!disk.zones.isEmpty()) body[u"zones"_s] = QJsonArray::fromStringList(disk.zones);
        busy(tr("Making disk %1 from %2…").arg(newName, snapshot));
        const QString diskPath = groupPath(u"/providers/Microsoft.Compute/disks/%1"_s.arg(QString::fromLatin1(QUrl::toPercentEncoding(newName))));
        client_->run("PUT", diskPath + u"?api-version="_s + diskApi, json(body), later([=, this](const QByteArray&) {
            note->setText(tr("Putting %1 in place of %2…").arg(newName, disk.name));
            putVm([=](QJsonObject& model) {
                QJsonObject p = sub(model, "properties"), storage = sub(p, "storageProfile");
                if (disk.lun < 0) {
                    QJsonObject os = sub(storage, "osDisk"), managed = sub(os, "managedDisk");
                    managed[u"id"_s] = diskPath;
                    os[u"managedDisk"_s] = managed;
                    os[u"name"_s] = newName;
                    storage[u"osDisk"_s] = os;
                } else {
                    QJsonArray data = storage.value(u"dataDisks"_s).toArray();
                    for (qsizetype i = 0; i < data.size(); ++i) {
                        QJsonObject dd = data[i].toObject();
                        if (dd.value(u"lun"_s).toInt() != disk.lun) continue;
                        QJsonObject managed = sub(dd, "managedDisk");
                        managed[u"id"_s] = diskPath;
                        dd[u"managedDisk"_s] = managed;
                        dd[u"name"_s] = newName;
                        dd[u"createOption"_s] = u"Attach"_s;
                        data[i] = dd;
                    }
                    storage[u"dataDisks"_s] = data;
                }
                p[u"storageProfile"_s] = storage;
                model[u"properties"_s] = p;
            }, [=] { finished(tr("%1 is in place of %2.").arg(newName, disk.name))(QByteArray()); }, failed());
        }), failed());
    });
    follow_.push_back(update);
    loaders_[page] = [load] { (*load)(); };
    return page;
}

// Size ----------------------------------------------------------------------------------------------------------------------------

QWidget* AzureGuest::sizePage()
{
    QLabel* current = new QLabel;
    QLabel* note = noteLabel();
    auto* filter = new QLineEdit;
    filter->setPlaceholderText(tr("Filter sizes…"));
    filter->setClearButtonEnabled(true);
    auto* list = table({tr("Size"), tr("vCPUs"), tr("Memory"), tr("Data disks"), tr("Temporary storage")});
    list->setSortingEnabled(true);
    auto* resize = button("check", tr("&Resize"));
    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(current);
    layout->addWidget(note);
    auto* bar = new QHBoxLayout;
    bar->addWidget(filter, 1);
    bar->addWidget(resize);
    layout->addLayout(bar);
    layout->addWidget(list, 1);
    auto sizes = std::make_shared<std::vector<azure::Size>>();
    auto busy = std::make_shared<bool>(false);
    auto update = [=, this] {
        const Vm* v = vm();
        const QTreeWidgetItem* item = list->currentItem();
        resize->setEnabled(!*busy && v && item && !item->isHidden() && item->text(0) != QString::fromStdString(v->size));
        if (!v) return;
        current->setText(tr("Its size: <b>%1</b>").arg(QString::fromStdString(v->size).toHtmlEscaped()));
    };
    auto fill = [=, this] {
        const Vm* v = vm();
        list->clear();
        for (const azure::Size& s : *sizes) {
            auto* item = new QTreeWidgetItem(list, {s.name, QString::number(s.cores), memoryText(s.memoryMb), QString::number(s.dataDisks),
                                                    s.resourceDiskMb ? tr("%1 GiB").arg(s.resourceDiskMb / 1024) : tr("None")});
            for (int c = 1; c < 5; ++c) item->setTextAlignment(c, Qt::AlignRight | Qt::AlignVCenter);
            if (v && s.name == QString::fromStdString(v->size)) {
                QFont bold = item->font(0);
                bold.setBold(true);
                item->setFont(0, bold);
                list->setCurrentItem(item);
            }
            item->setHidden(!filter->text().isEmpty() && !s.name.contains(filter->text().trimmed(), Qt::CaseInsensitive));
        }
        list->sortByColumn(0, Qt::AscendingOrder);
        update();
    };
    connect(filter, &QLineEdit::textChanged, page, [=] {
        for (int i = 0; i < list->topLevelItemCount(); ++i)
            list->topLevelItem(i)->setHidden(!list->topLevelItem(i)->text(0).contains(filter->text().trimmed(), Qt::CaseInsensitive));
        update();
    });
    connect(list, &QTreeWidget::currentItemChanged, page, update);
    auto load = [=, this] {
        const Vm* v = vm();
        if (!client_ || !v) return;
        update();
        note->setForegroundRole(QPalette::PlaceholderText);
        note->setText(v->power == "running" ? tr("While it runs, Azure lists only the sizes its hardware can take without moving it: stop it for all of "
                                                 "the region's. A new size restarts it.")
                                             : tr("All sizes its region offers it."));
        client_->list(path(u"/vmSizes?api-version="_s + computeApi), later([=](const QJsonArray& value) {
            *sizes = azure::sizes(value);
            fill();
        }), failure(note));
    };
    connect(resize, &QPushButton::clicked, page, [=, this] {
        const Vm* v = vm();
        const QTreeWidgetItem* item = list->currentItem();
        if (!v || !item || !client_) return;
        const QString size = item->text(0);
        if (v->power == "running" &&
            !prompts::confirm(this, tr("Resize"), tr("Resize %1 to %2? Azure restarts it for that.").arg(name(), size), tr("&Resize")))
            return;
        *busy = true;
        update();
        note->setText(tr("Resizing to %1…").arg(size));
        client_->run("PATCH", path(u"?api-version="_s + computeApi), json(QJsonObject{{u"properties"_s, QJsonObject{{u"hardwareProfile"_s, QJsonObject{{u"vmSize"_s, size}}}}}}),
                     later([=, this](const QByteArray&) {
                         *busy = false;
                         note->setText(tr("Resized to %1.").arg(size));
                         if (client_) client_->refresh();
                     }),
                     later([=, this](const QString& e) {
                         *busy = false;
                         update();
                         failure(note)(e);
                     }));
    });
    follow_.push_back([=, this] {
        update();
        const Vm* v = vm();
        for (int i = 0; v && i < list->topLevelItemCount(); ++i) { // its size in bold
            QTreeWidgetItem* item = list->topLevelItem(i);
            QFont f = item->font(0);
            f.setBold(item->text(0) == QString::fromStdString(v->size));
            item->setFont(0, f);
        }
    });
    loaders_[page] = load;
    return page;
}

// Auto-shutdown -------------------------------------------------------------------------------------------------------------------

QWidget* AzureGuest::shutdownPage()
{
    auto* enabled = new QCheckBox(tr("&Shut it down every day"));
    auto* time = new QTimeEdit(QTime(19, 0));
    time->setDisplayFormat(u"HH:mm"_s);
    auto* zone = new QComboBox;
    std::set<QString> windowsIds;
    for (const QByteArray& iana : QTimeZone::availableTimeZoneIds())
        if (const QByteArray w = QTimeZone::ianaIdToWindowsId(iana); !w.isEmpty()) windowsIds.insert(QString::fromLatin1(w));
    for (const QString& w : windowsIds) zone->addItem(w, w);
    const QString here = QString::fromLatin1(QTimeZone::ianaIdToWindowsId(QTimeZone::systemTimeZoneId()));
    auto* notify = new QCheckBox(tr("&Email before it shuts down"));
    auto* email = new QLineEdit;
    email->setPlaceholderText(tr("someone@example.com"));
    auto* minutes = new QSpinBox;
    minutes->setRange(15, 120);
    minutes->setValue(30);
    minutes->setSuffix(tr(" minutes before"));
    auto* save = button("check", tr("&Save"));
    QLabel* note = noteLabel();
    auto* form = new QFormLayout;
    form->addRow(QString(), enabled);
    form->addRow(tr("&Time:"), time);
    form->addRow(tr("Time &zone:"), zone);
    form->addRow(QString(), notify);
    form->addRow(tr("E&mail:"), email);
    form->addRow(tr("&When:"), minutes);
    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* intro = noteLabel();
    intro->setText(tr("As the Azure portal's auto-shutdown: Azure stops (deallocates) it at that time every day, so it no longer charges for its compute."));
    layout->addWidget(intro);
    layout->addLayout(form);
    auto* bar = new QHBoxLayout;
    bar->addWidget(note, 1);
    bar->addWidget(save);
    layout->addLayout(bar);
    layout->addStretch();
    auto schedule = std::make_shared<QString>(); // its resource's path, once known
    auto update = [=] {
        for (QWidget* w : std::initializer_list<QWidget*>{time, zone, notify}) w->setEnabled(enabled->isChecked());
        email->setEnabled(enabled->isChecked() && notify->isChecked());
        minutes->setEnabled(enabled->isChecked() && notify->isChecked());
    };
    for (QCheckBox* c : {enabled, notify}) connect(c, &QCheckBox::toggled, page, update);
    auto setZone = [zone](const QString& id) {
        if (zone->findData(id) < 0) zone->addItem(id, id);
        zone->setCurrentIndex(zone->findData(id));
    };
    auto load = [=, this] {
        const Vm* v = vm();
        if (!client_ || !v) return;
        note->setForegroundRole(QPalette::PlaceholderText);
        note->setText(tr("Loading…"));
        *schedule = groupPath(u"/providers/Microsoft.DevTestLab/schedules/shutdown-computevm-"_s + QString::fromStdString(v->name));
        const QString id = QString::fromStdString(v->id);
        client_->list(groupPath(u"/providers/Microsoft.DevTestLab/schedules?api-version=2018-09-15"_s), later([=](const QJsonArray& value) {
            QJsonObject found;
            for (const QJsonValue& s : value)
                if (text(sub(s.toObject(), "properties"), "targetResourceId").compare(id, Qt::CaseInsensitive) == 0) found = s.toObject();
            const QJsonObject p = sub(found, "properties"), n = sub(p, "notificationSettings");
            if (!found.isEmpty()) *schedule = text(found, "id");
            enabled->setChecked(text(p, "status") == u"Enabled"_s);
            time->setTime(found.isEmpty() ? QTime(19, 0) : QTime::fromString(text(sub(p, "dailyRecurrence"), "time"), u"HHmm"_s));
            setZone(found.isEmpty() || text(p, "timeZoneId").isEmpty() ? (here.isEmpty() ? u"UTC"_s : here) : text(p, "timeZoneId"));
            notify->setChecked(text(n, "status") == u"Enabled"_s);
            email->setText(text(n, "emailRecipient"));
            minutes->setValue(n.value(u"timeInMinutes"_s).toInt(30));
            note->setText(found.isEmpty() ? tr("Not set") : enabled->isChecked() ? tr("On") : tr("Off"));
            update();
        }), later([=](const QString& e) {
            enabled->setChecked(false);
            setZone(here.isEmpty() ? u"UTC"_s : here);
            update();
            note->setText(tr("Not set (%1)").arg(e));
        }));
    };
    auto put = std::make_shared<std::function<void(bool)>>();
    *put = [=, this](bool registered) {
        const Vm* v = vm();
        if (!client_ || !v) return;
        const QJsonObject body{{u"location"_s, QString::fromStdString(v->location)},
                               {u"properties"_s, QJsonObject{{u"status"_s, enabled->isChecked() ? u"Enabled"_s : u"Disabled"_s},
                                                             {u"taskType"_s, u"ComputeVmShutdownTask"_s},
                                                             {u"dailyRecurrence"_s, QJsonObject{{u"time"_s, time->time().toString(u"HHmm"_s)}}},
                                                             {u"timeZoneId"_s, zone->currentData().toString()},
                                                             {u"targetResourceId"_s, QString::fromStdString(v->id)},
                                                             {u"notificationSettings"_s, QJsonObject{{u"status"_s, notify->isChecked() ? u"Enabled"_s : u"Disabled"_s},
                                                                                                     {u"timeInMinutes"_s, minutes->value()},
                                                                                                     {u"emailRecipient"_s, email->text().trimmed()},
                                                                                                     {u"notificationLocale"_s, u"en"_s}}}}}};
        save->setEnabled(false);
        note->setText(tr("Saving…"));
        client_->call("PUT", *schedule + u"?api-version=2018-09-15"_s, json(body), later([=](const QByteArray&) {
            save->setEnabled(true);
            note->setForegroundRole(QPalette::PlaceholderText);
            note->setText(enabled->isChecked() ? tr("Saved: it shuts down at %1 (%2).").arg(time->time().toString(u"HH:mm"_s), zone->currentText()) : tr("Saved: off."));
        }), later([=, this](const QString& e) {
            if (!registered && e.contains(u"regist"_s, Qt::CaseInsensitive) && client_) // the subscription doesn't use DevTest Labs yet: as the portal, register it
                return client_->call("POST", subscriptionPath(u"/providers/Microsoft.DevTestLab/register?api-version=2021-04-01"_s), {},
                                     later([=, this](const QByteArray&) { QTimer::singleShot(5000, save, [=] { (*put)(true); }); }), later([=, this](const QString& e2) {
                                         save->setEnabled(true);
                                         failure(note)(e2);
                                     }));
            save->setEnabled(true);
            failure(note)(e);
        }));
    };
    connect(save, &QPushButton::clicked, page, [put] { (*put)(false); });
    connect(email, &QLineEdit::textChanged, page, [=] {
        save->setEnabled(!notify->isChecked() || !enabled->isChecked() || email->text().contains(QLatin1Char('@')));
    });
    connect(notify, &QCheckBox::toggled, email, [email] { emit email->textChanged(email->text()); });
    update();
    loaders_[page] = load;
    return page;
}

// Reset Password ------------------------------------------------------------------------------------------------------------------

QWidget* AzureGuest::passwordPage()
{
    auto* password = new QRadioButton(tr("Reset &password"));
    auto* key = new QRadioButton(tr("Reset SSH public &key"));
    auto* config = new QRadioButton(tr("Reset SSH &configuration only"));
    config->setToolTip(tr("Puts back sshd's default configuration and restarts it: for when a change there locked you out"));
    password->setChecked(true);
    auto* user = new QLineEdit;
    auto* pass = new QLineEdit;
    auto* confirm = new QLineEdit;
    for (QLineEdit* e : {pass, confirm}) e->setEchoMode(QLineEdit::Password);
    auto* sshKey = new QPlainTextEdit;
    sshKey->setPlaceholderText(u"ssh-ed25519 AAAA…"_s);
    sshKey->setMaximumHeight(90);
    auto* update = button("check", tr("&Update"));
    QLabel* note = noteLabel();
    auto* form = new QFormLayout;
    auto* modes = new QVBoxLayout;
    for (QRadioButton* r : {password, key, config}) modes->addWidget(r);
    form->addRow(tr("Mode:"), modes);
    form->addRow(tr("&Username:"), user);
    form->addRow(tr("Pass&word:"), pass);
    form->addRow(tr("C&onfirm:"), confirm);
    form->addRow(tr("SSH public key:"), sshKey);
    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* intro = noteLabel();
    layout->addWidget(intro);
    layout->addLayout(form);
    auto* bar = new QHBoxLayout;
    bar->addWidget(note, 1);
    bar->addWidget(update);
    layout->addLayout(bar);
    layout->addStretch();
    auto busy = std::make_shared<bool>(false);
    auto refresh = [=, this] {
        const Vm* v = vm();
        const bool isLinux = v && v->os != "Windows";
        for (QWidget* w : std::initializer_list<QWidget*>{password, key, config, form->labelForField(modes)}) w->setVisible(isLinux); // Windows: a password only
        if (!isLinux && !password->isChecked()) password->setChecked(true);
        intro->setText(isLinux ? tr("As the Azure portal's Reset password: through its VM agent, also when SSH lets no one in. A new user is made if the name "
                                  "is new.")
                             : tr("As the Azure portal's Reset password: through its VM agent, also when Remote Desktop lets no one in. A new "
                                  "administrator is made if the name is new. Remote Desktop's own settings: Run Command's ResetRDPCert, SetRDPPort…"));
        const bool byPassword = password->isChecked(), byKey = key->isChecked();
        for (QWidget* w : std::initializer_list<QWidget*>{pass, confirm, form->labelForField(pass), form->labelForField(confirm)}) w->setVisible(byPassword);
        sshKey->setVisible(byKey);
        form->labelForField(sshKey)->setVisible(byKey);
        user->setEnabled(!config->isChecked());
        const bool running = v && v->power == "running";
        update->setEnabled(running && !*busy);
        update->setToolTip(running ? QString() : tr("Its VM agent does it: start it first"));
    };
    for (QRadioButton* r : {password, key, config}) connect(r, &QRadioButton::toggled, page, refresh);
    connect(update, &QPushButton::clicked, page, [=, this] {
        const Vm* v = vm();
        if (!v || !client_) return;
        const bool isLinux = v->os != "Windows";
        const QString name = user->text().trimmed();
        if (!config->isChecked() && name.isEmpty()) return warn(tr("Give a username."));
        if (password->isChecked() && (pass->text().isEmpty() || pass->text() != confirm->text())) return warn(tr("The passwords differ."));
        if (key->isChecked() && !sshKey->toPlainText().trimmed().startsWith(u"ssh-"_s) && !sshKey->toPlainText().trimmed().startsWith(u"ecdsa-"_s))
            return warn(tr("That is not an SSH public key: it starts with ssh- or ecdsa-."));
        QJsonObject secret, settings;
        if (isLinux) {
            if (config->isChecked()) secret[u"reset_ssh"_s] = true;
            else secret[u"username"_s] = name;
            if (password->isChecked()) secret[u"password"_s] = pass->text();
            if (key->isChecked()) secret[u"ssh_key"_s] = sshKey->toPlainText().trimmed();
        } else {
            settings[u"UserName"_s] = name;
            secret[u"Password"_s] = pass->text();
        }
        *busy = true;
        refresh();
        note->setForegroundRole(QPalette::PlaceholderText);
        note->setText(tr("Updating… its VM agent does it, which can take a minute or two."));
        const QString type = isLinux ? u"VMAccessForLinux"_s : u"VMAccessAgent"_s;
        auto done = later([=, this](const QString& error) {
            *busy = false;
            pass->clear();
            confirm->clear();
            refresh();
            if (!error.isEmpty()) return failure(note)(error);
            note->setText(config->isChecked() ? tr("SSH's configuration is reset.")
                          : key->isChecked()  ? tr("%1's SSH public key is set.").arg(name)
                                              : tr("%1's password is set.").arg(name));
        });
        // its access extension under the name it already has, else as the Azure CLI names it
        client_->list(path(u"/extensions?api-version="_s + computeApi), later([=, this](const QJsonArray& value) {
            QString extension = isLinux ? u"VMAccessForLinux"_s : u"enablevmaccess"_s;
            for (const QJsonValue& e : value)
                if (text(sub(e.toObject(), "properties"), "type") == type) extension = text(e.toObject(), "name");
            QJsonObject p{{u"publisher"_s, isLinux ? u"Microsoft.OSTCExtensions"_s : u"Microsoft.Compute"_s},
                          {u"type"_s, type},
                          {u"typeHandlerVersion"_s, isLinux ? u"1.5"_s : u"2.4"_s},
                          {u"autoUpgradeMinorVersion"_s, true},
                          {u"forceUpdateTag"_s, QUuid::createUuid().toString(QUuid::WithoutBraces)}, // runs it again with the same settings
                          {u"protectedSettings"_s, secret}};
            if (!settings.isEmpty()) p[u"settings"_s] = settings;
            const Vm* now = vm();
            if (!client_ || !now) return done(tr("It is gone."));
            client_->run("PUT", path(u"/extensions/%1?api-version=%2"_s.arg(extension, computeApi)),
                         json(QJsonObject{{u"location"_s, QString::fromStdString(now->location)}, {u"properties"_s, p}}),
                         [done](const QByteArray&) { done(QString()); }, done);
        }), done);
    });
    follow_.push_back([=, this] {
        if (user->text().isEmpty()) {
            if (const Vm* v = vm()) user->setText(QString::fromStdString(v->admin));
        }
        refresh();
    });
    loaders_[page] = refresh;
    return page;
}
