#include "app/KvmOverview.h"
#include "app/DomainXml.h"
#include "app/GuestCharts.h"
#include "app/Icons.h"
#include "app/LibvirtVms.h"
#include "app/VmView.h"

#include <QDateTime>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QTextBrowser>
#include <QVBoxLayout>

#include <cmath>
#include <limits>
#include <memory>

using Qt::StringLiterals::operator""_s;

namespace {
constexpr size_t keep = 900; // 30 minutes of 2 s samples
const double none = std::numeric_limits<double>::quiet_NaN();
} // namespace

KvmOverview::KvmOverview(LibvirtVms* host, std::string uuid, QWidget* parent) : QWidget(parent), host_(host), uuid_(std::move(uuid))
{
    box_ = new QGroupBox;
    auto* rows = new QGridLayout(box_);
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
    auto gap = [&] { rows->setRowMinimumHeight(at++, 8); };
    status_ = row("info", tr("Status"));
    autostart_ = row("power", tr("Start at host boot"));
    uuidLabel_ = row("fingerprint-pattern", tr("UUID"));
    gap();
    cpu_ = row("cpu", tr("CPU usage"), &cpuBar_);
    memory_ = row("memory-stick", tr("Memory usage"), &memoryBar_);
    gap();
    hostname_ = row("tag", tr("Hostname"));
    os_ = row("app-window", tr("Operating system"));
    QLabel* ips = row("network", tr("IPs"));
    addresses_ = new AddressLines;
    rows->removeWidget(ips);
    delete ips;
    rows->addWidget(addresses_, at - 1, 2);
    gap();
    hypervisor_ = row("server", tr("Hypervisor"));
    arch_ = row("microchip", tr("Architecture"));
    emulator_ = row("terminal", tr("Emulator"));
    chipset_ = row("cpu", tr("Chipset"));
    firmware_ = row("microchip", tr("Firmware"));
    rows->setRowStretch(at, 1);

    auto* notes = new QGroupBox(tr("Description"));
    description_ = new QTextBrowser;
    description_->setFrameShape(QFrame::NoFrame);
    description_->setPlaceholderText(tr("No description"));
    auto* edit = new QPushButton(icons::lucide("pencil"), tr("&Edit"));
    edit->setAutoDefault(false);
    connect(edit, &QPushButton::clicked, this, &KvmOverview::editDescription);
    auto* notesLayout = new QVBoxLayout(notes);
    notesLayout->addWidget(description_, 1);
    notesLayout->addWidget(edit, 0, Qt::AlignRight);

    auto* top = new QHBoxLayout;
    top->addWidget(box_, 1);
    top->addWidget(notes, 1);

    const QColor blue(0x11, 0x5f, 0xa6), green(0x94, 0xae, 0x0a);
    charts_ = {new RrdChart(tr("CPU Usage"), {{u"cpu"_s, tr("CPU usage"), blue}}, RrdChart::Percent),
               new RrdChart(tr("Memory Usage"), {{u"maxmem"_s, tr("Total"), green}, {u"mem"_s, tr("Used"), blue}}, RrdChart::Bytes),
               new RrdChart(tr("Network Traffic"), {{u"netin"_s, tr("Incoming"), blue}, {u"netout"_s, tr("Outgoing"), green}}, RrdChart::Rate),
               new RrdChart(tr("Disk IO"), {{u"diskread"_s, tr("Reads"), blue}, {u"diskwrite"_s, tr("Writes"), green}}, RrdChart::Rate)};
    auto* content = new QWidget;
    auto* layout = new QVBoxLayout(content);
    layout->setContentsMargins(0, 0, 8, 0);
    layout->addLayout(top);
    auto* since = new QLabel(tr("Since this tab opened, every 2 seconds:"));
    since->setForegroundRole(QPalette::PlaceholderText);
    layout->addWidget(since);
    for (RrdChart* c : charts_) layout->addWidget(c);
    layout->addStretch();
    auto* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(content);
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->addWidget(scroll);

    timer_.setInterval(2000);
    connect(&timer_, &QTimer::timeout, this, &KvmOverview::sample);
    timer_.start();
    sample();
}

void KvmOverview::setDefinition(const QDomElement& domain, bool autostart)
{
    const QString name = domain.firstChildElement(u"name"_s).text(), title = domain.firstChildElement(u"title"_s).text();
    box_->setTitle(title.isEmpty() ? name : u"%1 (%2)"_s.arg(title, name));
    uuidLabel_->setText(domain.firstChildElement(u"uuid"_s).text());
    autostart_->setText(autostart ? tr("Yes") : tr("No"));
    const QDomElement type = domain.firstChildElement(u"os"_s).firstChildElement(u"type"_s);
    hypervisor_->setText(domain.attribute(u"type"_s).toUpper());
    arch_->setText(type.attribute(u"arch"_s));
    emulator_->setText(domain.firstChildElement(u"devices"_s).firstChildElement(u"emulator"_s).text());
    chipset_->setText(type.attribute(u"machine"_s));
    firmware_->setText(domxml::firmware(domain));
    description_->setPlainText(domain.firstChildElement(u"description"_s).text());
}

void KvmOverview::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    askAgent();
}

void KvmOverview::sample()
{
    if (!host_) return;
    LibvirtVms::State state = LibvirtVms::State::Other;
    for (const LibvirtVms::Vm& vm : host_->vms())
        if (vm.uuid == uuid_) state = vm.state;
    status_->setText(VmView::stateText(state));
    const bool on = state == LibvirtVms::State::Running || state == LibvirtVms::State::Paused;
    const std::optional<LibvirtVms::Stats> s = on ? host_->stats(uuid_) : std::nullopt;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    double cpu = none, mem = none, maxmem = none, rates[4] = {none, none, none, none};
    if (s) {
        if (last_ && now > last_->at && s->cpuTime >= last_->cpuTime && s->cpus > 0) {
            const double wall = double(now - last_->at) / 1000;
            cpu = std::clamp(double(s->cpuTime - last_->cpuTime) / 1e9 / wall / s->cpus, 0.0, 1.0);
            const long long now4[4] = {s->received, s->sent, s->read, s->written}, was4[4] = {last_->received, last_->sent, last_->read, last_->written};
            for (int i = 0; i < 4; ++i) rates[i] = now4[i] >= was4[i] ? double(now4[i] - was4[i]) / wall : none;
        }
        last_ = Last{now, s->cpuTime, s->read, s->written, s->received, s->sent};
        maxmem = double(s->memoryKiB) * 1024;
        mem = double(s->usedKiB >= 0 ? s->usedKiB : s->memoryKiB) * 1024;
        cpu_->setText(std::isnan(cpu) ? QStringLiteral("…") : tr("%1% of %n CPU(s)", nullptr, s->cpus).arg(cpu * 100, 0, 'f', 2));
        cpuBar_->set(std::isnan(cpu) ? 0 : cpu, 1);
        memory_->setText(s->usedKiB >= 0 ? usageText(mem, maxmem) : tr("%1 given; the guest's balloon driver reports no use").arg(proxmox::humanSize((long long)maxmem)));
        memoryBar_->set(s->usedKiB >= 0 ? mem : 0, s->usedKiB >= 0 ? maxmem : 0);
    } else {
        last_.reset();
        cpu_->setText(QStringLiteral("—"));
        memory_->setText(QStringLiteral("—"));
        cpuBar_->set(0, 0);
        memoryBar_->set(0, 0);
    }
    rrd_.times.push_back(now / 1000);
    const std::pair<const char*, double> values[] = {{"cpu", cpu}, {"mem", mem}, {"maxmem", maxmem}, {"netin", rates[0]}, {"netout", rates[1]},
                                                     {"diskread", rates[2]}, {"diskwrite", rates[3]}};
    for (const auto& [key, v] : values) rrd_.values[QLatin1String(key)].push_back(v);
    if (rrd_.times.size() > keep) {
        rrd_.times.erase(rrd_.times.begin());
        for (auto& v : rrd_.values) v.erase(v.begin());
    }
    if (isVisible()) {
        auto shared = std::make_shared<const proxmox::Rrd>(rrd_);
        for (RrdChart* c : charts_) c->setData(shared);
    }
    if (++ticks_ % 5 == 0 && isVisible()) askAgent(); // every 10 s
    if (!on) addresses_->setNics({}, QStringLiteral("—"));
}

void KvmOverview::askAgent()
{
    if (!host_ || asking_) return;
    bool on = false;
    for (const LibvirtVms::Vm& vm : host_->vms())
        if (vm.uuid == uuid_) on = vm.state == LibvirtVms::State::Running;
    if (!on) {
        hostname_->setText(QStringLiteral("—"));
        os_->setText(QStringLiteral("—"));
        return;
    }
    asking_ = true;
    const QPointer<KvmOverview> self = this;
    host_->guestInfo(uuid_, [self](const LibvirtVms::GuestInfo& g) {
        if (!self) return;
        self->asking_ = false;
        const QString agent = g.error.isEmpty() ? QString() : tr("Guest agent not running");
        self->hostname_->setText(g.hostname.isEmpty() ? agent : g.hostname);
        self->os_->setText(g.os.isEmpty() ? agent : g.kernel.isEmpty() ? g.os : tr("%1 (kernel %2)").arg(g.os, g.kernel));
        self->addresses_->setNics(g.nics, g.error.isEmpty() ? tr("No network information") : tr("Guest agent not running, and no DHCP lease"));
    });
}
