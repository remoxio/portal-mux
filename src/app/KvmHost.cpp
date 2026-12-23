#include "app/KvmHost.h"
#include "app/GuestCharts.h"
#include "app/CodeEditor.h"
#include "app/DomainXml.h"
#include "app/Icons.h"
#include "app/KvmActions.h"
#include "app/LibvirtVms.h"
#include "app/ProxmoxForm.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFontDatabase>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QHostAddress>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QSplitter>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <cmath>
#include <limits>

using namespace proxmox::form;
using Qt::StringLiterals::operator""_s;

namespace {
constexpr size_t kept = 900; // 30 minutes of 2 s samples
const double none = std::numeric_limits<double>::quiet_NaN();

QTreeWidget* table(const QStringList& headers)
{
    auto* t = new QTreeWidget;
    t->setHeaderLabels(headers);
    t->setRootIsDecorated(false);
    t->setUniformRowHeights(true);
    t->setAllColumnsShowFocus(true);
    t->header()->setStretchLastSection(true);
    return t;
}

QString yes(bool on) { return on ? KvmHost::tr("Yes") : KvmHost::tr("No"); }

QString modeText(const LibvirtVms::Network& n)
{
    if (n.mode.isEmpty()) return KvmHost::tr("Isolated");
    const QString mode = n.mode == u"nat" ? u"NAT"_s : n.mode == u"route" ? KvmHost::tr("Routed") : n.mode == u"open" ? KvmHost::tr("Open")
                         : n.mode == u"bridge" ? KvmHost::tr("Bridge") : n.mode;
    return n.device.isEmpty() ? mode : KvmHost::tr("%1 to %2").arg(mode, n.device);
}

// a free 192.168.x.0/24, as virt-manager suggests
QString freeSubnet(const std::vector<LibvirtVms::Network>& nets)
{
    for (int x = 100; x < 255; ++x) {
        const QString candidate = u"192.168.%1."_s.arg(x);
        if (std::none_of(nets.begin(), nets.end(), [&](const LibvirtVms::Network& n) { return n.ip.contains(candidate); })) return candidate + u"0/24"_s;
    }
    return u"10.0.100.0/24"_s;
}
} // namespace

KvmHost::KvmHost(LibvirtVms* host, QWidget* parent) : GuestTab({}, parent), host_(host)
{
    addWidgetPage(tr("Summary"), "info", summaryPage());
    addWidgetPage(tr("Virtual Networks"), "network", networksPage());
    addWidgetPage(tr("Storage"), "database", storagePage());
    interfaces_ = table({tr("Name"), tr("State"), tr("Type"), tr("MAC address"), tr("Addresses"), tr("Members")});
    addWidgetPage(tr("Network Interfaces"), "cable", interfaces_);
    connect(host, &LibvirtVms::changed, this, [this] {
        if (host_ && host_->connected() && pools_->topLevelItemCount() == 0 && networks_->topLevelItemCount() == 0) load(); // reconnected
    });
    timer_.setInterval(2000);
    connect(&timer_, &QTimer::timeout, this, &KvmHost::sample);
    timer_.start();
    load();
    sample();
    rail_->setCurrentRow(0);
}

QString KvmHost::name() const { return host_ ? host_->name() : QString(); }

void KvmHost::warn(const QString& text) { QMessageBox::warning(this, name(), text); }

void KvmHost::run(const QString& error)
{
    if (!error.isEmpty()) warn(error);
    load();
}

QWidget* KvmHost::summaryPage()
{
    auto* box = new QGroupBox;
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
    auto gap = [&] { rows->setRowMinimumHeight(at++, 8); };
    hostname_ = row("tag", tr("Hostname"));
    uri_ = row("link", tr("libvirt URI"));
    gap();
    cpu_ = row("cpu", tr("CPU usage"), &cpuBar_);
    used_ = row("memory-stick", tr("Memory usage"), &usedBar_);
    gap();
    hypervisor_ = row("server", tr("Hypervisor"));
    libvirt_ = row("code", tr("libvirt"));
    model_ = row("microchip", tr("Architecture"));
    cpus_ = row("cpu", tr("CPUs"));
    memory_ = row("memory-stick", tr("Memory"));
    rows->setRowStretch(at, 1);

    const QColor blue(0x11, 0x5f, 0xa6), green(0x94, 0xae, 0x0a);
    charts_ = {new RrdChart(tr("CPU Usage"), {{u"cpu"_s, tr("CPU usage"), blue}}, RrdChart::Percent),
               new RrdChart(tr("Memory Usage"), {{u"maxmem"_s, tr("Total"), green}, {u"mem"_s, tr("Used"), blue}}, RrdChart::Bytes)};
    auto* content = new QWidget;
    auto* layout = new QVBoxLayout(content);
    layout->setContentsMargins(0, 0, 8, 0);
    layout->addWidget(box);
    auto* since = new QLabel(tr("Since this tab opened, every 2 seconds:"));
    since->setForegroundRole(QPalette::PlaceholderText);
    layout->addWidget(since);
    for (RrdChart* c : charts_) layout->addWidget(c);
    layout->addStretch();
    auto* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(content);
    return scroll;
}

void KvmHost::sample()
{
    if (!host_) return;
    const std::optional<LibvirtVms::Usage> u = host_->usage();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    double cpu = none, mem = none, maxmem = none;
    if (u && u->total) {
        if (last_ && u->total > last_->total && u->busy >= last_->busy) cpu = std::clamp(double(u->busy - last_->busy) / double(u->total - last_->total), 0.0, 1.0);
        last_ = Last{u->busy, u->total};
    } else {
        last_.reset();
    }
    if (u && u->usedKiB >= 0) {
        mem = double(u->usedKiB) * 1024;
        maxmem = double(u->memoryKiB) * 1024;
    }
    cpu_->setText(std::isnan(cpu) ? (u ? u"…"_s : u"—"_s) : u"%1%"_s.arg(cpu * 100, 0, 'f', 2));
    cpuBar_->set(std::isnan(cpu) ? 0 : cpu, std::isnan(cpu) ? 0 : 1);
    used_->setText(std::isnan(mem) ? u"—"_s : usageText(mem, maxmem));
    usedBar_->set(std::isnan(mem) ? 0 : mem, std::isnan(mem) ? 0 : maxmem);
    rrd_.times.push_back(now / 1000);
    for (const auto& [key, v] : {std::pair{"cpu", cpu}, {"mem", mem}, {"maxmem", maxmem}}) rrd_.values[QLatin1String(key)].push_back(v);
    if (rrd_.times.size() > kept) {
        rrd_.times.erase(rrd_.times.begin());
        for (auto& v : rrd_.values) v.erase(v.begin());
    }
    if (isVisible()) {
        auto shared = std::make_shared<const proxmox::Rrd>(rrd_);
        for (RrdChart* c : charts_) c->setData(shared);
    }
}

QWidget* KvmHost::networksPage()
{
    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* bar = new QHBoxLayout;
    auto button = [this, bar](const QString& text, auto run) {
        auto* b = new QPushButton(text);
        b->setAutoDefault(false);
        connect(b, &QPushButton::clicked, this, run);
        bar->addWidget(b);
        return b;
    };
    using Op = LibvirtVms::ObjectOp;
    button(tr("&Add…"), [this] { addNetwork(); });
    netStart_ = button(tr("&Start"), [this] { run(host_->network(selectedNetwork(), Op::Start)); });
    netStop_ = button(tr("St&op"), [this] { run(host_->network(selectedNetwork(), Op::Stop)); });
    netDelete_ = button(tr("&Delete"), [this] {
        const QString net = selectedNetwork();
        if (QMessageBox::question(this, name(), tr("Delete the virtual network %1? VMs on it lose their network.").arg(net), QMessageBox::Yes | QMessageBox::Cancel,
                                  QMessageBox::Cancel) == QMessageBox::Yes)
            run(host_->network(net, Op::Delete));
    });
    netAutostart_ = button(tr("Start at &Boot"), [this](bool on) { run(host_->network(selectedNetwork(), on ? Op::Autostart : Op::NoAutostart)); });
    netAutostart_->setCheckable(true);
    netXml_ = button(tr("Edit &XML…"), [this] { editXml(true); });
    bar->addStretch();
    networks_ = table({tr("Name"), tr("State"), tr("Start at boot"), tr("Mode"), tr("Bridge"), tr("IP"), tr("DHCP range")});
    connect(networks_, &QTreeWidget::itemSelectionChanged, this, &KvmHost::updateButtons);
    connect(networks_, &QTreeWidget::itemActivated, this, [this] { editXml(true); });
    layout->addLayout(bar);
    layout->addWidget(networks_, 1);
    return page;
}

QWidget* KvmHost::storagePage()
{
    using Op = LibvirtVms::ObjectOp;
    auto bar = [this](QHBoxLayout* bar) {
        return [this, bar](const QString& text, auto run) {
            auto* b = new QPushButton(text);
            b->setAutoDefault(false);
            connect(b, &QPushButton::clicked, this, run);
            bar->addWidget(b);
            return b;
        };
    };
    auto* top = new QWidget;
    auto* topLayout = new QVBoxLayout(top);
    topLayout->setContentsMargins(0, 0, 0, 0);
    auto* poolBar = new QHBoxLayout;
    auto pool = bar(poolBar);
    pool(tr("&Add Pool…"), [this] { addPool(); });
    poolStart_ = pool(tr("&Start"), [this] { run(host_->pool(selectedPool(), Op::Start)); });
    poolStop_ = pool(tr("St&op"), [this] { run(host_->pool(selectedPool(), Op::Stop)); });
    poolRefresh_ = pool(tr("&Refresh"), [this] { load(); });
    poolDelete_ = pool(tr("&Delete"), [this] { deletePool(); });
    poolAutostart_ = pool(tr("Start at &Boot"), [this](bool on) { run(host_->pool(selectedPool(), on ? Op::Autostart : Op::NoAutostart)); });
    poolAutostart_->setCheckable(true);
    poolXml_ = pool(tr("Edit &XML…"), [this] { editXml(false); });
    poolBar->addStretch();
    pools_ = table({tr("Name"), tr("Type"), tr("State"), tr("Start at boot"), tr("Size"), tr("Available"), tr("Location")});
    connect(pools_, &QTreeWidget::itemSelectionChanged, this, [this] {
        fillVolumes();
        updateButtons();
    });
    topLayout->addLayout(poolBar);
    topLayout->addWidget(pools_, 1);

    auto* bottom = new QWidget;
    auto* bottomLayout = new QVBoxLayout(bottom);
    bottomLayout->setContentsMargins(0, 0, 0, 0);
    auto* volBar = new QHBoxLayout;
    volBar->addWidget(new QLabel(tr("Volumes:")));
    auto vol = bar(volBar);
    volAdd_ = vol(tr("Add &Volume…"), [this] { addVolume(); });
    volResize_ = vol(tr("Resi&ze…"), [this] { resizeVolume(); });
    volDelete_ = vol(tr("Delete Vo&lume"), [this] { deleteVolume(); });
    volBar->addStretch();
    volumes_ = table({tr("Name"), tr("Format"), tr("Size"), tr("Allocated"), tr("Used by")});
    connect(volumes_, &QTreeWidget::itemSelectionChanged, this, &KvmHost::updateButtons);
    bottomLayout->addLayout(volBar);
    bottomLayout->addWidget(volumes_, 1);

    auto* split = new QSplitter(Qt::Vertical);
    split->setChildrenCollapsible(false);
    split->addWidget(top);
    split->addWidget(bottom);
    split->setStretchFactor(1, 2);
    return split;
}

QString KvmHost::selectedNetwork() const
{
    const QTreeWidgetItem* i = networks_->currentItem();
    return i && i->isSelected() ? i->text(0) : QString();
}

QString KvmHost::selectedPool() const
{
    const QTreeWidgetItem* i = pools_->currentItem();
    return i && i->isSelected() ? i->text(0) : QString();
}

QString KvmHost::selectedVolume() const
{
    const QTreeWidgetItem* i = volumes_->currentItem();
    return i && i->isSelected() ? i->data(0, Qt::UserRole).toString() : QString();
}

void KvmHost::load()
{
    if (!host_) return;
    uri_->setText(host_->uri());
    const LibvirtVms::Host h = host_->host();
    hostname_->setText(h.hostname.isEmpty() ? u"—"_s : h.hostname);
    hypervisor_->setText(h.hypervisor.isEmpty() ? u"—"_s : h.hypervisor);
    libvirt_->setText(h.libvirt.isEmpty() ? u"—"_s : h.libvirt);
    model_->setText(h.model.isEmpty() ? host_->hostArch() : h.model);
    cpus_->setText(h.cpus ? QString::number(h.cpus) : u"—"_s);
    memory_->setText(h.memoryKiB ? proxmox::humanSize(h.memoryKiB * 1024) : u"—"_s);

    const QString net = selectedNetwork(), pool = selectedPool(), volume = selectedVolume();
    networks_->clear();
    for (const LibvirtVms::Network& n : host_->networkList()) {
        auto* i = new QTreeWidgetItem(networks_, {n.name, n.active ? tr("Active") : tr("Inactive"), yes(n.autostart), modeText(n), n.bridge, n.ip, n.dhcp});
        i->setIcon(0, icons::lucide("network"));
        i->setData(0, Qt::UserRole + 1, n.autostart);
        i->setData(0, Qt::UserRole + 2, n.active);
        if (n.name == net) networks_->setCurrentItem(i);
    }
    interfaces_->clear();
    for (const LibvirtVms::Interface& n : host_->interfaceList()) {
        auto* i = new QTreeWidgetItem(interfaces_, {n.name, n.active ? tr("Up") : tr("Down"), n.type, n.mac, n.addresses, n.members});
        i->setIcon(0, icons::lucide("cable"));
    }
    users_ = kvm::diskUsers(host_);
    pools_->clear();
    for (const LibvirtVms::Pool& p : host_->pools()) {
        auto* i = new QTreeWidgetItem(pools_, {p.name, p.type, p.active ? tr("Active") : tr("Inactive"), yes(p.autostart),
                                               p.active ? proxmox::humanSize(p.capacity) : QString(), p.active ? proxmox::humanSize(p.available) : QString(), p.path});
        i->setIcon(0, icons::lucide("database"));
        i->setData(0, Qt::UserRole + 1, p.autostart);
        i->setData(0, Qt::UserRole + 2, p.active);
        QVariantList volumes;
        for (const LibvirtVms::Volume& v : p.volumes) volumes << QStringList{v.name, v.format, proxmox::humanSize(v.capacity), proxmox::humanSize(v.allocation), v.path};
        i->setData(0, Qt::UserRole, volumes);
        if (p.name == pool) pools_->setCurrentItem(i);
    }
    if (!pools_->currentItem() && pools_->topLevelItemCount()) pools_->setCurrentItem(pools_->topLevelItem(0));
    fillVolumes();
    for (int k = 0; k < volumes_->topLevelItemCount(); ++k)
        if (volumes_->topLevelItem(k)->data(0, Qt::UserRole).toString() == volume) volumes_->setCurrentItem(volumes_->topLevelItem(k));
    for (QTreeWidget* t : {networks_, pools_, volumes_, interfaces_})
        for (int c = 0; c + 1 < t->columnCount(); ++c) t->resizeColumnToContents(c);
    updateButtons();
}

void KvmHost::fillVolumes()
{
    volumes_->clear();
    const QTreeWidgetItem* pool = pools_->currentItem();
    if (!pool) return;
    for (const QVariant& v : pool->data(0, Qt::UserRole).toList()) {
        const QStringList f = v.toStringList();
        auto* i = new QTreeWidgetItem(volumes_, {f[0], f[1], f[2], f[3], users_.count(f[4]) ? users_.at(f[4]).join(u", "_s) : QString()});
        i->setIcon(0, icons::lucide(f[0].endsWith(u".iso"_s, Qt::CaseInsensitive) ? "disc" : "hard-drive"));
        i->setData(0, Qt::UserRole, f[4]);
        i->setToolTip(0, f[4]);
    }
}

void KvmHost::updateButtons()
{
    const bool writable = host_ && host_->connected() && !host_->readOnly();
    const QTreeWidgetItem* n = networks_->currentItem();
    const bool hasNet = writable && !selectedNetwork().isEmpty();
    const bool netOn = hasNet && n->data(0, Qt::UserRole + 2).toBool();
    netStart_->setEnabled(hasNet && !netOn);
    netStop_->setEnabled(netOn);
    netDelete_->setEnabled(hasNet);
    netXml_->setEnabled(hasNet);
    netAutostart_->setEnabled(hasNet);
    netAutostart_->setChecked(hasNet && n->data(0, Qt::UserRole + 1).toBool());
    const QTreeWidgetItem* p = pools_->currentItem();
    const bool hasPool = writable && !selectedPool().isEmpty();
    const bool poolOn = hasPool && p->data(0, Qt::UserRole + 2).toBool();
    poolStart_->setEnabled(hasPool && !poolOn);
    poolStop_->setEnabled(poolOn);
    poolRefresh_->setEnabled(host_ && host_->connected());
    poolDelete_->setEnabled(hasPool);
    poolXml_->setEnabled(hasPool);
    poolAutostart_->setEnabled(hasPool);
    poolAutostart_->setChecked(hasPool && p->data(0, Qt::UserRole + 1).toBool());
    volAdd_->setEnabled(poolOn && p->text(1) != u"iscsi"); // its LUNs are the target's
    volResize_->setEnabled(poolOn && !selectedVolume().isEmpty());
    volDelete_->setEnabled(poolOn && !selectedVolume().isEmpty());
}

void KvmHost::addNetwork()
{
    const std::vector<LibvirtVms::Network> nets = host_->networkList();
    int k = 1;
    auto taken = [&](const QString& n) { return std::any_of(nets.begin(), nets.end(), [&](const LibvirtVms::Network& x) { return x.name == n; }); };
    while (taken(u"network%1"_s.arg(k))) ++k;
    Window w(this, tr("Add: Virtual Network"));
    QLineEdit* netName = line(u"network%1"_s.arg(k));
    QComboBox* mode = choice({{u"nat"_s, u"NAT"_s}, {u"route"_s, tr("Routed")}, {u"open"_s, tr("Open")}, {QString(), tr("Isolated")},
                                 {u"bridge"_s, tr("Bridge on the host")}}, u"nat"_s);
    QLineEdit* device = line({}, tr("Any physical device"));
    QLineEdit* subnet = line(freeSubnet(nets));
    QLineEdit* subnet6 = line({}, tr("None, e.g. fd00:1234::/64"));
    QCheckBox* dhcp = check(tr("Enable DHCPv4"), true);
    QLineEdit* start = line({});
    QLineEdit* end = line({});
    QLineEdit* domain = line({}, tr("None"));
    auto ranges = [=] {
        const auto [address, prefix] = QHostAddress::parseSubnet(subnet->text().trimmed());
        if (address.protocol() != QAbstractSocket::IPv4Protocol || prefix < 8 || prefix > 30) return;
        const quint32 base = address.toIPv4Address() & ~((1u << (32 - prefix)) - 1), size = 1u << (32 - prefix);
        start->setText(QHostAddress(base + size / 2).toString());
        end->setText(QHostAddress(base + size - 2).toString());
    };
    ranges();
    QObject::connect(subnet, &QLineEdit::textEdited, &w, ranges);
    auto follow = [=] {
        const bool bridge = picked(mode) == u"bridge";
        device->setEnabled(picked(mode) == u"nat" || picked(mode) == u"route" || bridge);
        device->setPlaceholderText(bridge ? tr("The host's bridge, e.g. br0") : tr("Any physical device"));
        for (QWidget* e : std::initializer_list<QWidget*>{subnet, subnet6, dhcp, domain}) e->setEnabled(!bridge);
        start->setEnabled(!bridge && dhcp->isChecked());
        end->setEnabled(!bridge && dhcp->isChecked());
    };
    QObject::connect(mode, &QComboBox::currentIndexChanged, &w, follow);
    QObject::connect(dhcp, &QCheckBox::toggled, &w, [=](bool on) {
        start->setEnabled(on);
        end->setEnabled(on);
    });
    w.add(Window::Wide, tr("Name:"), netName);
    w.add(Window::Wide, tr("Mode:"), mode, tr("NAT: guests reach out through the host's address; Routed: the network is routed to them; Open: no firewall rules; Isolated: guests and host only; Bridge: guests join a bridge the host already has, on its LAN"));
    w.add(Window::Wide, tr("Forward to:"), device);
    w.add(Window::Wide, tr("IPv4 network:"), subnet, tr("The host takes its first address"));
    w.add(Window::Wide, QString(), dhcp);
    w.add(Window::Wide, tr("DHCP start:"), start);
    w.add(Window::Wide, tr("DHCP end:"), end);
    w.add(Window::Wide, tr("IPv6 network:"), subnet6, tr("The host takes its first address and announces it to the guests"));
    w.add(Window::Wide, tr("DNS domain:"), domain, {}, true);
    if (!w.run()) return;
    const QString n = netName->text().trimmed();
    if (n.isEmpty() || taken(n)) return warn(tr("Pick a name no other virtual network has."));
    if (picked(mode) == u"bridge") {
        if (device->text().trimmed().isEmpty()) return warn(tr("Name the host's bridge, such as br0."));
        return run(host_->defineNetwork(u"<network><name>%1</name><forward mode='bridge'/><bridge name='%2'/></network>"_s.arg(
                                            domxml::escaped(n), domxml::escaped(device->text().trimmed())), true));
    }
    QString ip6;
    if (const QString text6 = subnet6->text().trimmed(); !text6.isEmpty()) {
        const auto [address6, prefix6] = QHostAddress::parseSubnet(text6);
        if (address6.protocol() != QAbstractSocket::IPv6Protocol || prefix6 < 8 || prefix6 > 64) return warn(tr("The IPv6 network is like fd00:1234::/64."));
        Q_IPV6ADDR first = address6.toIPv6Address();
        for (int bit = prefix6; bit < 128; ++bit) first[bit / 8] &= quint8(~(0x80 >> (bit % 8)));
        first[15] |= 1;
        ip6 = u"<ip family='ipv6' address='%1' prefix='%2'/>"_s.arg(QHostAddress(first).toString()).arg(prefix6);
    }
    const auto [address, prefix] = QHostAddress::parseSubnet(subnet->text().trimmed());
    if (address.protocol() != QAbstractSocket::IPv4Protocol || prefix < 8 || prefix > 30) return warn(tr("The IPv4 network is like 192.168.100.0/24."));
    const quint32 base = address.toIPv4Address() & ~((1u << (32 - prefix)) - 1);
    QString forward;
    if (!picked(mode).isEmpty())
        forward = device->text().trimmed().isEmpty() || picked(mode) == u"open" ? u"<forward mode='%1'/>"_s.arg(picked(mode))
                                                                                : u"<forward mode='%1' dev='%2'/>"_s.arg(picked(mode), domxml::escaped(device->text().trimmed()));
    const QString range = dhcp->isChecked() ? u"<dhcp><range start='%1' end='%2'/></dhcp>"_s.arg(domxml::escaped(start->text().trimmed()), domxml::escaped(end->text().trimmed())) : QString();
    const QString dns = domain->text().trimmed().isEmpty() ? QString() : u"<domain name='%1' localOnly='yes'/>"_s.arg(domxml::escaped(domain->text().trimmed()));
    const QString xml = u"<network><name>%1</name>%2<bridge stp='on' delay='0'/>%3<ip address='%4' prefix='%5'>%6</ip>%7</network>"_s.arg(
        domxml::escaped(n), forward, dns, QHostAddress(base + 1).toString(), QString::number(prefix), range, ip6);
    run(host_->defineNetwork(xml, true));
}

void KvmHost::addPool()
{
    const std::vector<LibvirtVms::Pool> pools = host_->pools();
    int k = 1;
    auto taken = [&](const QString& n) { return std::any_of(pools.begin(), pools.end(), [&](const LibvirtVms::Pool& p) { return p.name == n; }); };
    while (taken(u"pool%1"_s.arg(k))) ++k;
    QString parent = u"/var/lib/libvirt/images"_s;
    for (const LibvirtVms::Pool& p : pools)
        if (p.type == u"dir" && !p.path.isEmpty()) {
            parent = p.path.section(u'/', 0, -2);
            break;
        }
    Window w(this, tr("Add: Storage Pool"));
    QLineEdit* poolName = line(u"pool%1"_s.arg(k));
    QComboBox* type = choice({{u"dir"_s, tr("Filesystem directory")}, {u"netfs"_s, tr("Network exported directory (NFS)")},
                              {u"logical"_s, tr("LVM volume group")}, {u"fs"_s, tr("Pre-formatted block device")},
                              {u"iscsi"_s, tr("iSCSI target")}, {u"zfs"_s, tr("ZFS pool")}},
                             u"dir"_s);
    QLineEdit* target = line(parent + u"/pool%1"_s.arg(k));
    QLineEdit* sourceHost = line({}, u"nfs.example.com"_s);
    QLineEdit* source = line({});
    auto follow = [=] {
        const QString t = picked(type);
        sourceHost->setEnabled(t == u"netfs" || t == u"iscsi");
        sourceHost->setPlaceholderText(t == u"iscsi" ? u"san.example.com"_s : u"nfs.example.com"_s);
        source->setEnabled(t != u"dir");
        target->setEnabled(t != u"logical" && t != u"zfs");
        if (t == u"iscsi") target->setText(u"/dev/disk/by-path"_s);
        source->setPlaceholderText(t == u"netfs" ? tr("/export/images") : t == u"logical" ? tr("The volume group's name") : t == u"fs" ? u"/dev/sdb1"_s
                                   : t == u"iscsi" ? u"iqn.2024-01.com.example:storage"_s : t == u"zfs" ? tr("The ZFS pool or dataset, e.g. tank/vms") : QString());
    };
    follow();
    QObject::connect(type, &QComboBox::currentIndexChanged, &w, follow);
    QObject::connect(poolName, &QLineEdit::textEdited, &w, [=](const QString& n) {
        if (picked(type) == u"dir") target->setText(parent + u'/' + n.trimmed());
    });
    w.add(Window::Wide, tr("Name:"), poolName);
    w.add(Window::Wide, tr("Type:"), type);
    w.add(Window::Wide, tr("Target path:"), target, tr("Where its volumes are: the directory, or the mount point"));
    w.add(Window::Wide, tr("Source host:"), sourceHost);
    w.add(Window::Wide, tr("Source:"), source, tr("The export, the volume group, the device, the target's IQN or the ZFS pool"));
    if (!w.run()) return;
    const QString n = poolName->text().trimmed(), t = picked(type), path = target->text().trimmed(), from = source->text().trimmed();
    if (n.isEmpty() || taken(n)) return warn(tr("Pick a name no other storage pool has."));
    if (t != u"logical" && t != u"zfs" && !path.startsWith(u'/')) return warn(tr("The target path is a full path, from /."));
    if (t != u"dir" && from.isEmpty()) return warn(tr("The source is needed for this type."));
    if (t == u"netfs" && sourceHost->text().trimmed().isEmpty()) return warn(tr("The NFS server is needed."));
    if (t == u"iscsi" && sourceHost->text().trimmed().isEmpty()) return warn(tr("The iSCSI server is needed."));
    QString sourceXml;
    if (t == u"netfs") sourceXml = u"<source><host name='%1'/><dir path='%2'/><format type='auto'/></source>"_s.arg(domxml::escaped(sourceHost->text().trimmed()), domxml::escaped(from));
    else if (t == u"logical") sourceXml = u"<source><name>%1</name><format type='lvm2'/></source>"_s.arg(domxml::escaped(from));
    else if (t == u"iscsi") sourceXml = u"<source><host name='%1'/><device path='%2'/></source>"_s.arg(domxml::escaped(sourceHost->text().trimmed()), domxml::escaped(from));
    else if (t == u"zfs") sourceXml = u"<source><name>%1</name></source>"_s.arg(domxml::escaped(from));
    else if (t == u"fs") sourceXml = u"<source><device path='%1'/><format type='auto'/></source>"_s.arg(domxml::escaped(from));
    const QString targetPath = t == u"logical" ? u"/dev/"_s + from : path;
    const QString targetXml = t == u"zfs" ? QString() : u"<target><path>%1</path></target>"_s.arg(domxml::escaped(targetPath)); // ZFS: libvirt's /dev/zvol/<pool>
    run(host_->definePool(u"<pool type='%1'><name>%2</name>%3%4</pool>"_s.arg(t, domxml::escaped(n), sourceXml, targetXml), true));
}

void KvmHost::deletePool()
{
    const QString pool = selectedPool();
    const QTreeWidgetItem* p = pools_->currentItem();
    const bool dir = p && p->text(1) == u"dir";
    Window w(this, tr("Delete: %1").arg(pool));
    auto* question = new QLabel(tr("Delete the storage pool %1? Its volumes stay where they are, unless its directory goes.").arg(pool));
    question->setWordWrap(true);
    w.add(Window::Wide, QString(), question);
    QCheckBox* storage = check(tr("Delete its directory too: only when it is empty"), false);
    if (dir) w.add(Window::Wide, QString(), storage);
    if (!w.run()) return;
    run(host_->pool(pool, dir && storage->isChecked() ? LibvirtVms::ObjectOp::DeleteWithStorage : LibvirtVms::ObjectOp::Delete));
}

void KvmHost::addVolume()
{
    const QString pool = selectedPool();
    const QTreeWidgetItem* p = pools_->currentItem();
    const bool files = p && p->text(1) != u"logical" && p->text(1) != u"disk" && p->text(1) != u"zfs";
    Window w(this, tr("Add: Volume in %1").arg(pool));
    QLineEdit* volName = line(u"volume1"_s);
    QComboBox* format = choice({{u"qcow2"_s, u"qcow2"_s}, {u"raw"_s, u"raw"_s}}, files ? u"qcow2"_s : u"raw"_s);
    format->setEnabled(files);
    QSpinBox* size = number(1, 65536, 20);
    size->setSuffix(u" GiB"_s);
    w.add(Window::Wide, tr("Name:"), volName, files ? tr("Without an extension it gets one: .qcow2 or .img") : QString());
    w.add(Window::Wide, tr("Format:"), format);
    w.add(Window::Wide, tr("Size:"), size);
    if (!w.run()) return;
    QString file = volName->text().trimmed();
    if (file.isEmpty() || file.contains(u'/')) return warn(tr("A name is needed, without /."));
    if (files && !file.contains(u'.')) file += picked(format) == u"qcow2" ? u".qcow2"_s : u".img"_s;
    QString path;
    run(host_->createVolume(pool, file, (long long)size->value() << 30, files ? picked(format) : u"raw"_s, path));
}

void KvmHost::resizeVolume()
{
    const QString path = selectedVolume();
    const QTreeWidgetItem* v = volumes_->currentItem();
    long long now = 0;
    for (const LibvirtVms::Pool& p : host_->pools())
        for (const LibvirtVms::Volume& vol : p.volumes)
            if (vol.path == path) now = vol.capacity;
    const int gib = int((now + (1LL << 30) - 1) >> 30);
    Window w(this, tr("Resize: %1").arg(v->text(0)));
    QSpinBox* size = number(std::max(1, gib), 65536, std::max(1, gib));
    size->setSuffix(u" GiB"_s);
    w.add(Window::Wide, tr("New size:"), size, tr("Only larger: its file system inside grows separately"));
    if (!w.run() || !changed(size)) return;
    run(host_->resizeVolume(path, (long long)size->value() << 30));
}

void KvmHost::deleteVolume()
{
    const QString path = selectedVolume();
    const QStringList users = users_.count(path) ? users_.at(path) : QStringList();
    const QString text = users.isEmpty() ? tr("Delete %1? Its data is gone for good.").arg(path)
                                         : tr("Delete %1? %2 use it, they lose that disk. Its data is gone for good.").arg(path, users.join(u", "_s));
    if (QMessageBox::warning(this, name(), text, QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes) return;
    run(host_->deleteVolume(path));
}

void KvmHost::editXml(bool network)
{
    const QString object = network ? selectedNetwork() : selectedPool();
    if (object.isEmpty() || !host_) return;
    QString error;
    const QString xml = network ? host_->networkXml(object, error) : host_->poolXml(object, error);
    if (xml.isEmpty()) return warn(error);
    QDialog d(this);
    d.setWindowTitle(tr("Edit XML: %1").arg(object));
    auto* text = new CodeEditor(syntax::Language::Xml, xml);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &d, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &d, &QDialog::reject);
    auto* layout = new QVBoxLayout(&d);
    auto* note = new QLabel(tr("Its definition as libvirt keeps it; an active one takes it at its next start."));
    note->setWordWrap(true);
    layout->addWidget(note);
    layout->addWidget(text, 1);
    layout->addWidget(buttons);
    d.resize(720, 520);
    if (d.exec() != QDialog::Accepted || text->toPlainText() == xml) return;
    run(network ? host_->defineNetwork(text->toPlainText(), false) : host_->definePool(text->toPlainText(), false));
}
