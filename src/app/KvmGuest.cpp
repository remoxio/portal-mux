#include "app/KvmGuest.h"
#include "app/Icons.h"
#include "app/KvmActions.h"
#include "app/KvmOverview.h"
#include "app/KvmSnapshots.h"
#include "app/Prompts.h"
#include "app/ProxmoxForm.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QStackedWidget>
#include <QSpinBox>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>

using namespace proxmox::form;
using domxml::Row;
using Qt::StringLiterals::operator""_s;

namespace {
const QColor waiting(0xE6, 0x8A, 0x00);
const QString libosinfoNs = u"http://libosinfo.org/xmlns/libvirt/domain/1.0"_s;

bool running(LibvirtVms::State s)
{
    using S = LibvirtVms::State;
    return s == S::Running || s == S::Paused || s == S::ShuttingDown || s == S::Suspended;
}

QDomElement removeAll(QDomElement parent, const QString& name)
{
    while (!parent.firstChildElement(name).isNull()) parent.removeChild(parent.firstChildElement(name));
    return parent;
}
} // namespace

KvmGuest::KvmGuest(LibvirtVms* host, std::string uuid, MakeConsole makeConsole, QWidget* parent)
    : GuestTab(std::move(makeConsole), parent), host_(host), uuid_(std::move(uuid))
{
    overview_ = new KvmOverview(host, uuid_);
    connect(overview_, &KvmOverview::editDescription, this, [this] { editText(u"description"_s); });
    addWidgetPage(tr("Overview"), "info", overview_);
    addConsolePage(tr("Console"), "terminal", {});
    addPage(u"hardware"_s, tr("Hardware"), "monitor");
    addPage(u"options"_s, tr("Options"), "settings");
    addWidgetPage(tr("Snapshots"), "rotate-ccw-clock", new KvmSnapshots(host, uuid_));

    auto* xmlPage = new QWidget;
    xml_ = new QPlainTextEdit;
    xml_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    xml_->setLineWrapMode(QPlainTextEdit::NoWrap);
    applyXml_ = new QPushButton(tr("&Apply"));
    resetXml_ = new QPushButton(tr("&Reset"));
    for (QPushButton* b : {applyXml_, resetXml_}) b->setAutoDefault(false);
    applyXml_->setToolTip(tr("Defines it with this XML: what its next start uses"));
    connect(xml_, &QPlainTextEdit::textChanged, this, [this] {
        const bool edited = xml_->toPlainText() != shownXml_;
        applyXml_->setEnabled(edited);
        resetXml_->setEnabled(edited);
    });
    connect(resetXml_, &QPushButton::clicked, this, [this] { xml_->setPlainText(shownXml_); });
    connect(applyXml_, &QPushButton::clicked, this, [this] {
        if (!host_) return;
        if (const QString error = host_->define(xml_->toPlainText()); !error.isEmpty()) return warn(error);
        shownXml_.clear(); // shown again as libvirt keeps it
        load();
    });
    auto* xmlBar = new QHBoxLayout;
    xmlBar->addWidget(new QLabel(tr("Its definition as libvirt keeps it, for what no page offers.")), 1);
    xmlBar->addWidget(resetXml_);
    xmlBar->addWidget(applyXml_);
    auto* xmlLayout = new QVBoxLayout(xmlPage);
    xmlLayout->setContentsMargins(0, 0, 0, 0);
    xmlLayout->addLayout(xmlBar);
    xmlLayout->addWidget(xml_, 1);
    addWidgetPage(tr("XML"), "code", xmlPage);

    connect(host, &LibvirtVms::changed, this, &KvmGuest::load); // started, stopped, defined elsewhere
    load();
    rail_->setCurrentRow(0);
}

QString KvmGuest::name() const { return doc_.documentElement().firstChildElement(u"name"_s).text(); }

bool KvmGuest::active() const
{
    if (!host_) return false;
    for (const LibvirtVms::Vm& vm : host_->vms())
        if (vm.uuid == uuid_) return running(vm.state);
    return false;
}

void KvmGuest::warn(const QString& text) { QMessageBox::warning(this, name(), text); }

void KvmGuest::addPage(const QString& id, const QString& title, const char* icon)
{
    Page p;
    p.id = id;
    p.widget = new QWidget;
    auto* layout = new QVBoxLayout(p.widget);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* bar = new QHBoxLayout;
    auto button = [this, bar](const QString& text, auto run) {
        auto* b = new QPushButton(text);
        b->setAutoDefault(false);
        connect(b, &QPushButton::clicked, this, run);
        bar->addWidget(b);
        return b;
    };
    if (id == u"hardware") {
        p.add = button(tr("&Add"), [] {});
        auto* menu = new QMenu(p.add);
        auto item = [this, menu](const char* icon, const QString& text, std::function<void()> run) { menu->addAction(icons::lucide(icon), text, this, run); };
        item("hard-drive", tr("&Storage…"), [this] { editDisk({}); });
        item("network", tr("&Network…"), [this] { editNet({}); });
        item("mouse", tr("&Input…"), [this] { editInput({}); });
        item("monitor", tr("&Graphics…"), [this] { editGraphics({}); });
        item("volume-2", tr("S&ound…"), [this] { editSound({}); });
        item("terminal", tr("Se&rial…"), [this] { editChar({}, u"serial"_s); });
        item("terminal", tr("&Parallel…"), [this] { editChar({}, u"parallel"_s); });
        item("terminal", tr("&Console…"), [this] { editChar({}, u"console"_s); });
        item("terminal", tr("C&hannel…"), [this] { editChar({}, u"channel"_s); });
        item("usb", tr("&USB Host Device…"), [this] { addHostDevice(u"usb"_s); });
        item("circuit-board", tr("PCI Host &Device…"), [this] { addHostDevice(u"pci"_s); });
        item("monitor", tr("&Video…"), [this] { editVideo({}); });
        item("shield-alert", tr("&Watchdog…"), [this] { editWatchdog({}); });
        item("folder", tr("&Filesystem…"), [this] { editFilesystem({}); });
        item("credit-card", tr("Smart&card…"), [this] { editSmartcard({}); });
        item("usb", tr("USB &Redirection"), [this] { addRedirect(); });
        item("shield-check", tr("&TPM…"), [this] { editTpm({}); });
        item("dices", tr("R&NG…"), [this] { editRng({}); });
        item("siren", tr("Pani&c Notifier…"), [this] { editPanic({}); });
        item("plug", tr("VirtIO VS&OCK…"), [this] { editVsock({}); });
        item("cable", tr("Contro&ller…"), [this] { editController({}); });
        p.add->setMenu(menu);
        p.remove = button(tr("&Remove"), [this] { remove(); });
    }
    p.edit = button(tr("&Edit"), [this] { edit(); });
    if (id == u"hardware") {
        p.disk = button(tr("&Disk Action"), [] {});
        auto* menu = new QMenu(p.disk);
        menu->addAction(tr("Re&size…"), this, &KvmGuest::resizeDisk);
        p.disk->setMenu(menu);
        p.xml = button(tr("Edit &XML…"), [this] { editXml(); });
        p.xml->setToolTip(tr("This device's XML, as libvirt keeps it"));
    }
    bar->addStretch();
    p.table = new QTreeWidget;
    p.table->setColumnCount(2);
    p.table->setHeaderHidden(true);
    p.table->setRootIsDecorated(false);
    p.table->setUniformRowHeights(true);
    p.table->setAllColumnsShowFocus(true);
    p.table->setIconSize(QSize(16, 16));
    connect(p.table, &QTreeWidget::itemSelectionChanged, this, &KvmGuest::updateButtons);
    connect(p.table, &QTreeWidget::itemActivated, this, [this] {
        if (page().edit->isEnabled()) edit();
    });
    layout->addLayout(bar);
    layout->addWidget(p.table, 1);
    addWidgetPage(title, icon, p.widget);
    pages_.push_back(std::move(p));
}

KvmGuest::Page& KvmGuest::page()
{
    for (Page& p : pages_)
        if (p.widget == stack_->currentWidget()) return p;
    return pages_.front();
}

const Row* KvmGuest::selected(const Page& p) const
{
    const int i = p.table->indexOfTopLevelItem(p.table->currentItem());
    return i >= 0 && i < int(p.rows.size()) ? &p.rows[size_t(i)] : nullptr;
}

void KvmGuest::shown()
{
    note_->setVisible(!note_->text().isEmpty() && std::any_of(pages_.begin(), pages_.end(), [this](const Page& p) { return p.widget == stack_->currentWidget(); }));
    updateButtons();
}

void KvmGuest::load()
{
    if (!host_ || !host_->connected()) return;
    QString error;
    const QString xml = host_->domainXml(uuid_, false, error);
    if (xml.isEmpty()) {
        note_->setText(error);
        note_->show();
        return;
    }
    doc_.setContent(xml);
    live_.clear();
    if (active()) live_.setContent(host_->domainXml(uuid_, true, error));
    autostart_ = host_->autostart(uuid_);
    setWindowTitle(tr("Virtual machine %1 on %2").arg(name(), host_->name()));
    const QDomElement devices = root().firstChildElement(u"devices"_s);
    static const QString serialPage = tr("Serial Console");
    const bool serial = !devices.firstChildElement(u"serial"_s).isNull() || !devices.firstChildElement(u"console"_s).isNull();
    if (serial && rail_->findItems(serialPage, Qt::MatchExactly).isEmpty()) {
        addConsolePage(serialPage, "square-terminal", u"serial"_s, 2);
        rail_->item(2)->setToolTip(tr("Its serial console as a text terminal: a console in the guest, as a getty on ttyS0"));
    }
    overview_->setDefinition(root(), autostart_);
    fill();
}

void KvmGuest::fill()
{
    std::map<QString, Row> live;
    if (!live_.isNull())
        for (const auto& rows : {domxml::hardware(live_.documentElement(), true), domxml::options(live_.documentElement())})
            for (const Row& r : rows) live[r.id] = r;
    bool waits = false;
    for (Page& p : pages_) {
        const QTreeWidgetItem* current = p.table->currentItem();
        const QString was = current ? current->data(0, Qt::UserRole).toString() : QString();
        p.rows = p.id == u"hardware" ? domxml::hardware(root(), false) : domxml::options(root());
        if (!live.empty() && p.id == u"hardware") // removed, still there until its next start
            for (const auto& [id, r] : live)
                if (!r.tag.isEmpty() && std::none_of(p.rows.begin(), p.rows.end(), [&](const Row& x) { return x.id == id; })) {
                    Row gone = r;
                    gone.index = -1;
                    p.rows.push_back(gone);
                }
        p.table->clear();
        for (Row& r : p.rows) {
            if (r.id == u"autostart") r.value = autostart_ ? tr("Yes") : tr("No");
            auto* item = new QTreeWidgetItem(p.table, {r.title, r.value});
            item->setData(0, Qt::UserRole, r.id);
            item->setIcon(0, icons::lucide(r.icon.toLatin1().constData()));
            item->setToolTip(1, r.value);
            const auto l = live.find(r.id);
            QString later;
            if (r.index < 0 && !r.tag.isEmpty()) later = tr("Removed at its next start");
            else if (!live.empty() && !r.tag.isEmpty() && l == live.end()) later = tr("Added at its next start");
            else if (l != live.end() && l->second.same != r.same && r.id != u"autostart") later = tr("Now: %1").arg(l->second.value);
            if (!later.isEmpty()) {
                waits = true;
                item->setForeground(1, waiting);
                QFont font = item->font(1);
                font.setStrikeOut(r.index < 0 && !r.tag.isEmpty());
                item->setFont(1, font);
                item->setToolTip(1, later);
            } else if (r.value.isEmpty()) {
                item->setForeground(1, p.table->palette().color(QPalette::PlaceholderText));
            }
            if (r.id == was) p.table->setCurrentItem(item);
        }
        p.table->resizeColumnToContents(0);
        p.table->setColumnWidth(0, p.table->columnWidth(0) + 24);
    }
    note_->setText(waits ? (liveNote_.isEmpty() ? tr("Orange: waits for its next start.") : tr("Orange: waits for its next start. %1").arg(liveNote_)) : QString());
    shown();
    const QString xml = doc_.toString(2);
    if (xml_->toPlainText() == shownXml_ || shownXml_.isEmpty()) { // not while it is being edited
        shownXml_ = xml;
        xml_->setPlainText(xml);
    }
}

void KvmGuest::updateButtons()
{
    const bool ready = host_ && host_->connected() && !host_->readOnly() && !doc_.isNull();
    for (Page& p : pages_) {
        const Row* r = ready ? selected(p) : nullptr;
        const bool device = r && !r->tag.isEmpty() && r->index >= 0;
        if (p.add) p.add->setEnabled(ready);
        p.edit->setEnabled(r && (r->tag.isEmpty() || device));
        if (p.remove) p.remove->setEnabled(device);
        if (p.xml) p.xml->setEnabled(device);
        if (p.disk) p.disk->setEnabled(device && r->tag == u"disk" && domxml::device(root(), r->index).attribute(u"device"_s, u"disk"_s) == u"disk");
    }
}

QDomElement KvmGuest::element(const QString& id) const
{
    for (const Row& r : domxml::hardware(root(), false))
        if (r.id == id && r.index >= 0) return domxml::device(root(), r.index);
    return {};
}

bool KvmGuest::save(const Change& change, const std::function<QString()>& live)
{
    if (!host_) return false;
    QString error;
    const QString xml = host_->domainXml(uuid_, false, error); // as it is now: changed elsewhere meanwhile, too
    if (xml.isEmpty()) return warn(error), false;
    QDomDocument doc;
    doc.setContent(xml);
    change(doc.documentElement());
    if (const QString e = host_->define(doc.toString()); !e.isEmpty()) return warn(e), false;
    liveNote_.clear();
    if (live && active()) liveNote_ = live();
    load();
    return true;
}

bool KvmGuest::saveDevice(const QString& id, const QDomElement& device, bool hotplug)
{
    const QString text = domxml::elementXml(device);
    return save(
        [&](QDomElement domain) {
            QDomDocument copy;
            copy.setContent(text);
            const QDomNode node = domain.ownerDocument().importNode(copy.documentElement(), true);
            QDomElement devices = domxml::child(domain, u"devices"_s);
            QDomElement was;
            for (const Row& r : domxml::hardware(domain, false))
                if (!id.isEmpty() && r.id == id && r.index >= 0) was = domxml::device(domain, r.index);
            if (was.isNull()) devices.appendChild(node);
            else devices.replaceChild(node, was);
        },
        hotplug ? std::function<QString()>([this, id, text] {
            return host_->liveDevice(uuid_, id.isEmpty() ? LibvirtVms::DeviceOp::Attach : LibvirtVms::DeviceOp::Update, text);
        })
                : std::function<QString()>());
}

void KvmGuest::edit()
{
    const Row* r = selected(page());
    if (!r) return;
    const QString id = r->id, tag = r->tag;
    if (id == u"cpu") return editProcessors();
    if (id == u"memory") return editMemory();
    if (id == u"name") return editName();
    if (id == u"title" || id == u"description") return editText(id);
    if (id == u"autostart") return editAutostart();
    if (id == u"boot") return editBoot();
    if (id == u"bootmenu") return editBootMenu();
    if (id == u"firmware") return editFirmware();
    if (id == u"machine") return editMachine();
    if (id == u"os") return editOs();
    if (id == u"features") return editFeatures();
    if (id == u"clock") return editClock();
    if (id.startsWith(u"on_"_s)) return editLifecycle(id);
    if (id == u"kernel") return editKernel();
    if (tag == u"disk") return editDisk(id);
    if (tag == u"interface") return editNet(id);
    if (tag == u"input") return editInput(id);
    if (tag == u"graphics") return editGraphics(id);
    if (tag == u"sound") return editSound(id);
    if (QStringList{"serial", "parallel", "console", "channel"}.contains(tag)) return editChar(id, tag);
    if (tag == u"hostdev") return editHostDevice(id);
    if (tag == u"video") return editVideo(id);
    if (tag == u"watchdog") return editWatchdog(id);
    if (tag == u"controller") return editController(id);
    if (tag == u"filesystem") return editFilesystem(id);
    if (tag == u"smartcard") return editSmartcard(id);
    if (tag == u"tpm") return editTpm(id);
    if (tag == u"rng") return editRng(id);
    if (tag == u"panic") return editPanic(id);
    if (tag == u"vsock") return editVsock(id);
    editXml();
}

void KvmGuest::remove()
{
    const Row* r = selected(page());
    if (!r || r->tag.isEmpty() || r->index < 0) return;
    const QString id = r->id, title = r->title;
    if (!prompts::confirm(this, tr("Remove"), tr("Remove %1 from %2?").arg(title, name()), tr("&Remove"), QStyle::SP_MessageBoxWarning)) return;
    QString liveXml;
    if (!live_.isNull())
        for (const Row& l : domxml::hardware(live_.documentElement(), true))
            if (l.id == id) liveXml = domxml::elementXml(domxml::device(live_.documentElement(), l.index));
    save(
        [&](QDomElement domain) {
            for (const Row& x : domxml::hardware(domain, false))
                if (x.id == id && x.index >= 0) {
                    QDomElement e = domxml::device(domain, x.index);
                    e.parentNode().removeChild(e);
                    return;
                }
        },
        liveXml.isEmpty() ? std::function<QString()>() : [this, liveXml] { return host_->liveDevice(uuid_, LibvirtVms::DeviceOp::Detach, liveXml); });
}

void KvmGuest::editXml()
{
    const Row* r = selected(page());
    if (!r || r->tag.isEmpty() || r->index < 0) return;
    const QString id = r->id;
    Window w(this, tr("Edit XML: %1").arg(r->title));
    auto* text = new QPlainTextEdit(domxml::elementXml(domxml::device(root(), r->index)));
    text->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    text->setLineWrapMode(QPlainTextEdit::NoWrap);
    text->setMinimumSize(560, 320);
    w.add(Window::Wide, QString(), text);
    if (!w.run()) return;
    QDomDocument edited;
    if (const auto parsed = edited.setContent(text->toPlainText()); !parsed) return warn(tr("Not valid XML: %1").arg(parsed.errorMessage));
    saveDevice(id, edited.documentElement());
}

void KvmGuest::resizeDisk()
{
    const Row* r = selected(page());
    if (!r || r->tag != u"disk" || r->index < 0) return;
    const QDomElement disk = domxml::device(root(), r->index);
    const QString path = disk.firstChildElement(u"source"_s).attribute(u"file"_s, disk.firstChildElement(u"source"_s).attribute(u"dev"_s));
    const QString target = disk.firstChildElement(u"target"_s).attribute(u"dev"_s);
    long long size = 0;
    for (const LibvirtVms::Pool& p : host_->pools())
        for (const LibvirtVms::Volume& v : p.volumes)
            if (v.path == path) size = v.capacity;
    if (size <= 0) return warn(tr("%1 is not in one of the host's storage pools: libvirt can only resize volumes it knows.").arg(path));
    const int gib = int((size + (1LL << 30) - 1) >> 30);
    Window w(this, tr("Resize: %1").arg(r->title));
    QSpinBox* add = number(0, 65536, 0);
    add->setSuffix(u" GiB"_s);
    w.add(Window::Left, tr("Size increment:"), add, tr("Now %1 GiB; the guest's partitions are not grown").arg(gib));
    if (!w.run() || add->value() == 0) return;
    const long long bytes = size + (long long)add->value() * (1LL << 30);
    const QString error = active() ? host_->resizeLiveDisk(uuid_, target, bytes) : host_->resizeVolume(path, bytes);
    if (!error.isEmpty()) return warn(error);
    load();
}

// Options

void KvmGuest::editName()
{
    if (active()) return warn(tr("Shut it down first: libvirt renames only a virtual machine that is off."));
    Window w(this, tr("Edit: Name"));
    QLineEdit* field = line(name());
    w.add(Window::Left, tr("Name:"), field);
    if (!w.run() || !changed(field) || field->text().trimmed().isEmpty()) return;
    if (const QString error = host_->rename(uuid_, field->text().trimmed()); !error.isEmpty()) return warn(error);
    load();
}

void KvmGuest::editText(const QString& id)
{
    const bool description = id == u"description";
    const QString was = root().firstChildElement(id).text();
    Window w(this, description ? tr("Edit: Description") : tr("Edit: Title"));
    QLineEdit* title = description ? nullptr : line(was, tr("Shown instead of its name where there is room"));
    QPlainTextEdit* notes = description ? new QPlainTextEdit(was) : nullptr;
    if (notes) {
        notes->setTabChangesFocus(true);
        notes->setMinimumSize(480, 200);
        w.add(Window::Wide, QString(), notes);
    } else {
        w.add(Window::Left, tr("Title:"), title);
    }
    if (!w.run()) return;
    const QString now = notes ? notes->toPlainText() : title->text().trimmed();
    if (now == was) return;
    if (const QString error = host_->setMetadata(uuid_, description, now); !error.isEmpty()) return warn(error);
    load();
}

void KvmGuest::editAutostart()
{
    Window w(this, tr("Edit: Start at host boot"));
    QCheckBox* on = check(tr("Start it when the host starts"), autostart_);
    w.add(Window::Left, QString(), on);
    if (!w.run() || !changed(on)) return;
    if (const QString error = host_->setAutostart(uuid_, on->isChecked()); !error.isEmpty()) return warn(error);
    load();
}

void KvmGuest::editBoot()
{
    auto* list = new QListWidget;
    list->setDragDropMode(QAbstractItemView::InternalMove);
    list->setMinimumWidth(480);
    const std::vector<Row> rows = domxml::hardware(root(), false);
    auto rowAt = [&](int index) -> const Row* {
        for (const Row& r : rows)
            if (r.index == index) return &r;
        return nullptr;
    };
    auto indexOf = [this](const QDomElement& e) {
        int i = 0;
        for (QDomElement d = root().firstChildElement(u"devices"_s).firstChildElement(); !d.isNull() && d != e; d = d.nextSiblingElement()) ++i;
        return i;
    };
    QList<int> first;
    for (const QDomElement& d : domxml::bootDevices(root())) first << indexOf(d);
    const bool legacy = first.isEmpty(); // <os><boot dev>: the first of a kind
    auto add = [&](const Row& r, bool on) {
        auto* item = new QListWidgetItem(icons::lucide(r.icon.toLatin1().constData()), u"%1: %2"_s.arg(r.title, r.value), list);
        item->setData(Qt::UserRole, r.index);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(on ? Qt::Checked : Qt::Unchecked);
    };
    for (int index : first)
        if (const Row* r = rowAt(index)) add(*r, true);
    QStringList legacyDevs;
    for (QDomElement b = root().firstChildElement(u"os"_s).firstChildElement(u"boot"_s); !b.isNull(); b = b.nextSiblingElement(u"boot"_s))
        legacyDevs << b.attribute(u"dev"_s);
    for (const Row& r : rows) {
        if (!QStringList{"disk", "interface", "hostdev", "redirdev"}.contains(r.tag) || first.contains(r.index)) continue;
        const QString kind = r.tag == u"interface" ? u"network"_s : r.icon == u"disc" ? u"cdrom"_s : r.icon == u"save" ? u"fd"_s : u"hd"_s;
        add(r, legacy && legacyDevs.contains(kind));
    }
    auto checked = [list] {
        QList<int> out;
        for (int i = 0; i < list->count(); ++i)
            if (list->item(i)->checkState() == Qt::Checked) out << list->item(i)->data(Qt::UserRole).toInt();
        return out;
    };
    const QList<int> was = checked();
    Window w(this, tr("Edit: Boot order"));
    auto* up = new QPushButton(icons::lucide("arrow-up"), tr("&Up"));
    auto* down = new QPushButton(icons::lucide("arrow-down"), tr("&Down"));
    auto move = [list](int by) {
        const int row = list->currentRow();
        if (row < 0 || row + by < 0 || row + by >= list->count()) return;
        list->insertItem(row + by, list->takeItem(row));
        list->setCurrentRow(row + by);
    };
    connect(up, &QPushButton::clicked, &w, [move] { move(-1); });
    connect(down, &QPushButton::clicked, &w, [move] { move(1); });
    auto* side = new QVBoxLayout;
    side->addWidget(up);
    side->addWidget(down);
    side->addStretch();
    auto* box = new QWidget;
    auto* row = new QHBoxLayout(box);
    row->setContentsMargins(0, 0, 0, 0);
    row->addWidget(list, 1);
    row->addLayout(side);
    w.add(Window::Wide, QString(), new QLabel(tr("It starts from the first checked device that boots; drag to reorder:")));
    w.add(Window::Wide, QString(), box);
    if (!w.run()) return;
    const QList<int> now = checked();
    if (now == was && !legacy) return;
    QStringList ids;
    for (int index : now)
        if (const Row* r = rowAt(index)) ids << r->id;
    save([ids](QDomElement domain) {
        std::vector<QDomElement> devices;
        const std::vector<Row> rows = domxml::hardware(domain, false);
        for (const QString& id : ids)
            for (const Row& r : rows)
                if (r.id == id && r.index >= 0) devices.push_back(domxml::device(domain, r.index));
        domxml::setBootOrder(domain, devices);
    });
}

void KvmGuest::editBootMenu()
{
    const bool was = root().firstChildElement(u"os"_s).firstChildElement(u"bootmenu"_s).attribute(u"enable"_s) == u"yes";
    Window w(this, tr("Edit: Boot menu"));
    QCheckBox* on = check(tr("Show the firmware's boot menu at start"), was);
    w.add(Window::Left, QString(), on);
    if (!w.run() || !changed(on)) return;
    save([on = on->isChecked()](QDomElement domain) {
        QDomElement os = domxml::child(domain, u"os"_s);
        removeAll(os, u"bootmenu"_s);
        if (on) os.appendChild(domain.ownerDocument().createElement(u"bootmenu"_s)).toElement().setAttribute(u"enable"_s, u"yes"_s);
    });
}

void KvmGuest::editFirmware()
{
    const QString was = domxml::firmware(root());
    const QString current = was == u"BIOS" ? u"bios"_s : was == u"UEFI" ? u"efi"_s : was.startsWith(u"UEFI"_s) ? u"secure"_s : was;
    Window w(this, tr("Edit: Firmware"));
    QComboBox* firmware = choice({{u"bios"_s, u"BIOS"_s}, {u"efi"_s, u"UEFI"_s}, {u"secure"_s, tr("UEFI with Secure Boot")}}, current);
    w.add(Window::Left, tr("Firmware:"), firmware, tr("An installed system may not start with another firmware; libvirt picks the firmware's files"));
    if (!w.run() || !changed(firmware)) return;
    save([to = picked(firmware)](QDomElement domain) {
        QDomElement os = domxml::child(domain, u"os"_s);
        for (const QString& name : {u"loader"_s, u"nvram"_s, u"firmware"_s}) removeAll(os, name);
        if (to == u"bios") return os.removeAttribute(u"firmware"_s);
        os.setAttribute(u"firmware"_s, u"efi"_s);
        QDomElement features = os.ownerDocument().createElement(u"firmware"_s);
        for (const QString& name : {u"secure-boot"_s, u"enrolled-keys"_s}) {
            QDomElement f = features.appendChild(os.ownerDocument().createElement(u"feature"_s)).toElement();
            f.setAttribute(u"enabled"_s, to == u"secure" ? u"yes"_s : u"no"_s);
            f.setAttribute(u"name"_s, name);
        }
        os.insertAfter(features, os.firstChildElement(u"type"_s));
        if (to == u"secure") domxml::child(domxml::child(domain, u"features"_s), u"smm"_s).setAttribute(u"state"_s, u"on"_s); // Secure Boot needs it
    });
}

void KvmGuest::editMachine()
{
    const QDomElement type = root().firstChildElement(u"os"_s).firstChildElement(u"type"_s);
    const QString arch = type.attribute(u"arch"_s), was = type.attribute(u"machine"_s);
    QDomDocument caps;
    caps.setContent(host_->capabilities());
    Items list;
    for (QDomElement g = caps.documentElement().firstChildElement(u"guest"_s); !g.isNull(); g = g.nextSiblingElement(u"guest"_s)) {
        const QDomElement a = g.firstChildElement(u"arch"_s);
        if (a.attribute(u"name"_s) != arch) continue;
        for (QDomElement m = a.firstChildElement(u"machine"_s); !m.isNull(); m = m.nextSiblingElement(u"machine"_s))
            if (std::none_of(list.begin(), list.end(), [&](const auto& i) { return i.first == m.text(); }))
                list.append({m.text(), m.hasAttribute(u"canonical"_s) ? u"%1 (%2)"_s.arg(m.text(), m.attribute(u"canonical"_s)) : m.text()});
    }
    std::sort(list.begin(), list.end());
    Window w(this, tr("Edit: Chipset"));
    QComboBox* machine = choice(list, was, true);
    w.add(Window::Left, tr("Machine type:"), machine, tr("Changing it on an installed system can stop it from starting: its devices move"));
    if (!w.run() || !changed(machine)) return;
    save([to = picked(machine)](QDomElement domain) { domxml::child(domxml::child(domain, u"os"_s), u"type"_s).setAttribute(u"machine"_s, to); });
}

void KvmGuest::editOs()
{
    QString was;
    for (QDomElement m = root().firstChildElement(u"metadata"_s).firstChildElement(); !m.isNull(); m = m.nextSiblingElement())
        if (m.localName() == u"libosinfo" || m.tagName().endsWith(u":libosinfo"_s)) was = m.firstChildElement().attribute(u"id"_s);
    Window w(this, tr("Edit: Operating system"));
    QComboBox* id = grid({tr("Operating system"), tr("Short ID")}, kvm::osRows(), was, true);
    id->setMinimumWidth(420);
    w.add(Window::Left, tr("Operating system:"), id, tr("As virt-manager writes it in its metadata: tools pick their defaults by it"));
    if (!w.run() || !changed(id)) return;
    save([to = picked(id).trimmed()](QDomElement domain) {
        QDomElement metadata = domxml::child(domain, u"metadata"_s);
        for (QDomElement m = metadata.firstChildElement(); !m.isNull();) {
            const QDomElement next = m.nextSiblingElement();
            if (m.localName() == u"libosinfo" || m.tagName().endsWith(u":libosinfo"_s)) metadata.removeChild(m);
            m = next;
        }
        if (to.isEmpty()) return;
        QDomDocument doc = domain.ownerDocument();
        QDomElement info = metadata.appendChild(doc.createElementNS(libosinfoNs, u"libosinfo:libosinfo"_s)).toElement();
        info.appendChild(doc.createElementNS(libosinfoNs, u"libosinfo:os"_s)).toElement().setAttribute(u"id"_s, to);
    });
}

void KvmGuest::editFeatures()
{
    const QDomElement features = root().firstChildElement(u"features"_s);
    auto has = [&](const QString& name) {
        const QDomElement f = features.firstChildElement(name);
        return !f.isNull() && f.attribute(u"state"_s) != u"off";
    };
    Window w(this, tr("Edit: Hypervisor features"));
    QCheckBox* acpi = check(u"ACPI"_s, has(u"acpi"_s));
    QCheckBox* apic = check(u"APIC"_s, has(u"apic"_s));
    QCheckBox* pae = check(u"PAE"_s, has(u"pae"_s));
    QCheckBox* smm = check(tr("SMM (needed by Secure Boot)"), has(u"smm"_s));
    QCheckBox* hyperv = check(tr("Hyper-V enlightenments (Windows guests)"), !features.firstChildElement(u"hyperv"_s).isNull());
    QCheckBox* hidden = check(tr("Hide KVM from the guest"), features.firstChildElement(u"kvm"_s).firstChildElement(u"hidden"_s).attribute(u"state"_s) == u"on");
    QCheckBox* vmport = check(tr("VMware I/O port"), features.firstChildElement(u"vmport"_s).attribute(u"state"_s, u"on"_s) != u"off" && !features.firstChildElement(u"vmport"_s).isNull());
    w.add(Window::Left, QString(), acpi, tr("Power buttons and shutdown requests: needed for Shut Down"));
    w.add(Window::Left, QString(), apic);
    w.add(Window::Left, QString(), pae);
    w.add(Window::Left, QString(), smm);
    w.add(Window::Right, QString(), hyperv);
    w.add(Window::Right, QString(), hidden, tr("For drivers that refuse to run in a virtual machine"));
    w.add(Window::Right, QString(), vmport);
    if (!w.run()) return;
    const QList<QCheckBox*> all = {acpi, apic, pae, smm, hyperv, hidden, vmport};
    if (std::none_of(all.begin(), all.end(), [](QCheckBox* c) { return changed(c); })) return;
    save([=](QDomElement domain) {
        QDomElement f = domxml::child(domain, u"features"_s);
        auto toggle = [&](QCheckBox* box, const QString& name) {
            if (!changed(box)) return;
            removeAll(f, name);
            if (box->isChecked()) f.appendChild(domain.ownerDocument().createElement(name));
        };
        toggle(acpi, u"acpi"_s);
        toggle(apic, u"apic"_s);
        toggle(pae, u"pae"_s);
        if (changed(smm)) {
            removeAll(f, u"smm"_s);
            f.appendChild(domain.ownerDocument().createElement(u"smm"_s)).toElement().setAttribute(u"state"_s, smm->isChecked() ? u"on"_s : u"off"_s);
        }
        if (changed(hyperv)) {
            removeAll(f, u"hyperv"_s);
            if (hyperv->isChecked()) { // virt-manager's set for Windows
                QDomElement h = f.appendChild(domain.ownerDocument().createElement(u"hyperv"_s)).toElement();
                h.setAttribute(u"mode"_s, u"custom"_s);
                for (const QString& name : {u"relaxed"_s, u"vapic"_s, u"spinlocks"_s, u"vpindex"_s, u"runtime"_s, u"synic"_s, u"stimer"_s, u"frequencies"_s}) {
                    QDomElement e = h.appendChild(domain.ownerDocument().createElement(name)).toElement();
                    e.setAttribute(u"state"_s, u"on"_s);
                    if (name == u"spinlocks") e.setAttribute(u"retries"_s, 8191);
                }
            }
        }
        if (changed(hidden)) {
            QDomElement kvm = domxml::child(f, u"kvm"_s);
            removeAll(kvm, u"hidden"_s);
            if (hidden->isChecked()) kvm.appendChild(domain.ownerDocument().createElement(u"hidden"_s)).toElement().setAttribute(u"state"_s, u"on"_s);
            if (!kvm.hasChildNodes()) f.removeChild(kvm);
        }
        if (changed(vmport)) {
            removeAll(f, u"vmport"_s);
            f.appendChild(domain.ownerDocument().createElement(u"vmport"_s)).toElement().setAttribute(u"state"_s, vmport->isChecked() ? u"on"_s : u"off"_s);
        }
    });
}

void KvmGuest::editClock()
{
    const QString was = root().firstChildElement(u"clock"_s).attribute(u"offset"_s, u"utc"_s);
    Window w(this, tr("Edit: Clock"));
    QComboBox* offset = choice({{u"utc"_s, u"UTC"_s}, {u"localtime"_s, tr("Local time (Windows guests)")}}, was);
    w.add(Window::Left, tr("Hardware clock:"), offset);
    if (!w.run() || !changed(offset)) return;
    save([to = picked(offset)](QDomElement domain) { domxml::child(domain, u"clock"_s).setAttribute(u"offset"_s, to); });
}

void KvmGuest::editLifecycle(const QString& id)
{
    Items list = {{u"destroy"_s, tr("Stop it")}, {u"restart"_s, tr("Restart it")}, {u"preserve"_s, tr("Keep it as it is")},
                  {u"rename-restart"_s, tr("Rename it and start a new one")}};
    if (id == u"on_crash") list.append({{u"coredump-destroy"_s, tr("Dump its core, then stop it")}, {u"coredump-restart"_s, tr("Dump its core, then restart it")}});
    const QString was = root().firstChildElement(id).text();
    const Row* r = selected(page());
    Window w(this, tr("Edit: %1").arg(r ? r->title : id));
    QComboBox* action = choice(list, was);
    w.add(Window::Left, tr("Then:"), action);
    if (!w.run() || !changed(action)) return;
    save([id, to = picked(action)](QDomElement domain) { domxml::setText(domxml::child(domain, id), to); });
}

void KvmGuest::editKernel()
{
    const QDomElement os = root().firstChildElement(u"os"_s);
    auto text = [&os](const char* name) { return os.firstChildElement(QLatin1String(name)).text(); };
    Window w(this, tr("Edit: Direct kernel boot"));
    QCheckBox* on = check(tr("Start this kernel instead of its disks' boot loader"), !text("kernel").isEmpty());
    QLineEdit* kernel = line(text("kernel"), u"/var/lib/libvirt/boot/vmlinuz"_s);
    QLineEdit* initrd = line(text("initrd"));
    QLineEdit* dtb = line(text("dtb"));
    QLineEdit* args = line(text("cmdline"), u"console=ttyS0 root=/dev/vda1"_s);
    w.add(Window::Wide, QString(), on);
    w.add(Window::Left, tr("Kernel path:"), kernel, tr("A path on the host"));
    w.add(Window::Left, tr("Initrd path:"), initrd);
    w.add(Window::Right, tr("DTB path:"), dtb);
    w.add(Window::Right, tr("Kernel args:"), args);
    auto follow = [=] {
        for (QLineEdit* e : {kernel, initrd, dtb, args}) e->setEnabled(on->isChecked());
    };
    connect(on, &QCheckBox::toggled, &w, follow);
    follow();
    if (!w.run()) return;
    if (!changed(on) && !changed(kernel) && !changed(initrd) && !changed(dtb) && !changed(args)) return;
    if (on->isChecked() && kernel->text().trimmed().isEmpty()) return warn(tr("A kernel path is needed."));
    save([=, enabled = on->isChecked()](QDomElement domain) {
        QDomElement os = domxml::child(domain, u"os"_s);
        for (const auto& [name, field] : {std::pair{u"kernel"_s, kernel}, {u"initrd"_s, initrd}, {u"dtb"_s, dtb}, {u"cmdline"_s, args}}) {
            removeAll(os, name);
            if (enabled && !field->text().trimmed().isEmpty()) domxml::setText(os.appendChild(domain.ownerDocument().createElement(name)).toElement(), field->text().trimmed());
        }
    });
}
