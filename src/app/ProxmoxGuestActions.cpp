#include "app/ProxmoxGuestActions.h"
#include "app/Prompts.h"
#include "app/ProxmoxClient.h"
#include "app/ProxmoxForm.h"
#include "app/ProxmoxTasks.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHttpMultiPart>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QNetworkReply>
#include <QProgressDialog>
#include <QRegularExpression>
#include <QPointer>
#include <QPushButton>
#include <QRadioButton>
#include <QSpinBox>
#include <QTabWidget>
#include <QTimer>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

#include <memory>

using namespace proxmox::form;

namespace proxmox {

namespace {
QString tr(const char* text) { return QCoreApplication::translate("ProxmoxGuestActions", text); }
QString name(const Guest& g) { return QString::fromStdString(g.name); }
QString kind(const Guest& g) { return g.type == "lxc" ? QStringLiteral("CT") : QStringLiteral("VM"); }

// a change that starts a task
void start(ProxmoxClient* c, const std::string& node, const QByteArray& method, const QString& path, const QUrlQuery& form, QWidget* parent,
           const QString& started, const QString& finished, Report report)
{
    const QPointer<ProxmoxClient> client = c;
    const QPointer<QWidget> p = parent;
    auto failed = [p, report](const QString& error) {
        report(error);
        if (p) QMessageBox::warning(p, tr("Proxmox"), error);
    };
    c->call(method, path, formBody(form), [=](const QByteArray& body) {
        report(started);
        if (!client) return;
        client->refresh();
        client->waitTask(node, body, [=](const QString& error) {
            if (client) client->refresh();
            if (!error.isEmpty()) return failed(error);
            report(finished);
        });
    }, failed);
}

// GETs at once; a failed one gives an empty answer
void fetch(ProxmoxClient* c, const QStringList& paths, std::function<void(const QList<QByteArray>&)> done)
{
    auto results = std::make_shared<QList<QByteArray>>(paths.size());
    auto left = std::make_shared<qsizetype>(paths.size());
    for (qsizetype i = 0; i < paths.size(); ++i) {
        auto one = [=](const QByteArray& body) {
            (*results)[i] = body;
            if (--*left == 0) done(*results);
        };
        c->call("GET", paths[i], {}, one, [one](const QString&) { one({}); });
    }
}

// the window was sized before this text came
void grow(QWidget* w)
{
    QWidget* win = w->window();
    win->resize(win->width(), std::max(win->height(), win->sizeHint().height()));
}

QJsonValue dataOf(const QByteArray& json) { return QJsonDocument::fromJson(json).object().value(QLatin1String("data")); }
int nextId(const QByteArray& json) { return std::max(100, dataOf(json).toVariant().toInt()); }

QString first(const std::vector<GridRow>& rows) { return rows.empty() ? QString() : rows.front().value; }

QStringList onlineNodes(const ProxmoxClient* c)
{
    QStringList out;
    for (const Node& n : c->resources().nodes)
        if (n.online) out << QString::fromStdString(n.name);
    return out;
}

Items named(const QStringList& names)
{
    Items out;
    for (const QString& n : names) out << std::pair(n, n);
    return out;
}

bool fileStorage(const std::vector<Storage>& storages, const QString& name) // takes qcow2 and vmdk
{
    for (const Storage& s : storages)
        if (s.name == name)
            return QStringList({"dir", "nfs", "cifs", "glusterfs", "cephfs"}).contains(s.type); // as newDisk
    return false;
}
} // namespace

void cloneGuest(ProxmoxClient* client, const Guest& guest, QWidget* parent, Report report)
{
    const QPointer<ProxmoxClient> c = client;
    const QPointer<QWidget> p = parent;
    const bool container = guest.type == "lxc";
    fetch(client, {QStringLiteral("/cluster/nextid"), ProxmoxClient::guestPath(guest, QStringLiteral("snapshot")),
                   QStringLiteral("/nodes/%1/storage?content=%2&enabled=1").arg(QString::fromStdString(guest.node), container ? "rootdir" : "images")},
          [=](const QList<QByteArray>& got) {
              if (!c || !p) return;
              const std::vector<Storage> storages = parseStorages(got[2]);
              Window w(p, tr("Clone %1%2 %3 (%4)").arg(kind(guest), guest.isTemplate ? tr(" Template") : QString()).arg(guest.vmid).arg(name(guest)));
              QComboBox* target = choice(named(onlineNodes(c)), QString::fromStdString(guest.node));
              QSpinBox* id = number(100, 999999999, nextId(got[0]));
              QLineEdit* newName = line({});
              Items modes = {{QStringLiteral("copy"), tr("Full Clone")}};
              if (guest.isTemplate) modes.prepend({QStringLiteral("clone"), tr("Linked Clone")});
              QComboBox* mode = choice(modes, guest.isTemplate ? QStringLiteral("clone") : QStringLiteral("copy"));
              Items snaps = {{QStringLiteral("current"), tr("current")}};
              for (const VmSnapshot& s : parseSnapshots(got[1]))
                  if (s.name != QLatin1String("current")) snaps << std::pair(s.name, s.name);
              QComboBox* snapshot = choice(snaps, QStringLiteral("current"));
              Items targets = {{QString(), tr("Same as source")}};
              for (const Storage& s : storages) targets << std::pair(s.name, s.name);
              QComboBox* storage = choice(targets, {});
              QComboBox* format = choice(items({{"raw", QT_TRANSLATE_NOOP("ProxmoxSettings", "Raw disk image (raw)")},
                                                {"qcow2", QT_TRANSLATE_NOOP("ProxmoxSettings", "QEMU image format (qcow2)")},
                                                {"vmdk", QT_TRANSLATE_NOOP("ProxmoxSettings", "VMware image format (vmdk)")}}),
                                         QStringLiteral("qcow2"));
              w.add(Window::Left, tr("Target node:"), target);
              w.add(Window::Left, container ? tr("CT ID:") : tr("VM ID:"), id);
              w.add(Window::Left, container ? tr("Hostname:") : tr("Name:"), newName);
              w.add(Window::Right, tr("Mode:"), mode, tr("A linked clone shares the template's disks and needs less space"));
              if (snaps.size() > 1) w.add(Window::Right, tr("Snapshot:"), snapshot);
              w.add(Window::Right, tr("Target Storage:"), storage);
              if (!container) w.add(Window::Right, tr("Format:"), format);
              auto update = [=] {
                  const bool full = picked(mode) == QLatin1String("copy");
                  storage->setEnabled(full);
                  format->setEnabled(full && fileStorage(storages, picked(storage)));
              };
              QObject::connect(mode, &QComboBox::currentIndexChanged, &w, update);
              QObject::connect(storage, &QComboBox::currentIndexChanged, &w, update);
              update();
              if (!w.run() || !c) return;
              QUrlQuery form;
              form.addQueryItem(QStringLiteral("newid"), QString::number(id->value()));
              if (!newName->text().isEmpty()) form.addQueryItem(container ? QStringLiteral("hostname") : QStringLiteral("name"), newName->text());
              if (picked(target) != QString::fromStdString(guest.node)) form.addQueryItem(QStringLiteral("target"), picked(target));
              if (picked(snapshot) != QLatin1String("current")) form.addQueryItem(QStringLiteral("snapname"), picked(snapshot));
              if (picked(mode) == QLatin1String("copy")) {
                  form.addQueryItem(QStringLiteral("full"), QStringLiteral("1"));
                  if (!picked(storage).isEmpty()) form.addQueryItem(QStringLiteral("storage"), picked(storage));
                  if (!container && format->isEnabled()) form.addQueryItem(QStringLiteral("format"), picked(format));
              }
              start(c, guest.node, "POST", ProxmoxClient::guestPath(guest, QStringLiteral("clone")), form, p,
                    tr("Cloning %1 as %2…").arg(name(guest)).arg(id->value()), tr("%1 cloned as %2").arg(name(guest)).arg(id->value()), report);
          });
}

void convertToTemplate(ProxmoxClient* client, const Guest& guest, QWidget* parent, Report report)
{
    const QString question = guest.type == "lxc" ? tr("Are you sure you want to convert this CT into a template?")
                                                 : tr("Are you sure you want to convert this VM into a template?");
    if (!prompts::confirm(parent, tr("Convert to template"), question + QLatin1Char(' ') + tr("A template can't be started; it is cloned instead."),
                          tr("&Convert"), QStyle::SP_MessageBoxWarning))
        return;
    start(client, guest.node, "POST", ProxmoxClient::guestPath(guest, QStringLiteral("template")), {}, parent,
          tr("Converting %1 to a template…").arg(name(guest)), tr("%1 is a template now").arg(name(guest)), report);
}

void migrateGuest(ProxmoxClient* client, const Guest& guest, QWidget* parent, Report report)
{
    const bool container = guest.type == "lxc", running = guest.status == "running";
    QStringList nodes = onlineNodes(client);
    nodes.removeAll(QString::fromStdString(guest.node));
    if (nodes.isEmpty()) return (void)QMessageBox::information(parent, tr("Migrate"), tr("There is no other online node to move it to."));
    Window w(parent, tr("Migrate %1 %2 (%3)").arg(kind(guest)).arg(guest.vmid).arg(name(guest)));
    QComboBox* target = choice(named(nodes), nodes.first());
    auto* mode = new QLabel(container ? (running ? tr("Restart Mode") : tr("Offline")) : running ? tr("Online") : tr("Offline"));
    auto* checks = new QLabel;
    checks->setWordWrap(true);
    checks->setTextFormat(Qt::RichText);
    w.add(Window::Left, tr("Source node:"), new QLabel(QString::fromStdString(guest.node)));
    w.add(Window::Left, tr("Target node:"), target);
    w.add(Window::Right, tr("Mode:"), mode, container && running ? tr("It is shut down, moved and started again") : QString());
    QComboBox* storage = nullptr;
    if (!container && running) {
        storage = new QComboBox;
        storage->addItem(tr("Current layout"), QString());
        w.add(Window::Right, tr("Target storage:"), storage, tr("Where its local disks go on the target"));
    }
    w.add(Window::Wide, {}, checks);
    auto check = std::make_shared<MigrateCheck>();
    const QPointer<ProxmoxClient> c = client;
    const QPointer<QLabel> label = checks;
    auto recheck = [=] {
        if (container || !c) return;
        *check = {};
        label->setText(tr("Checking…"));
        const QString to = picked(target);
        c->call("GET", ProxmoxClient::guestPath(guest, QStringLiteral("migrate?target=") + to), {}, [=](const QByteArray& body) {
            if (!label || picked(target) != to) return;
            *check = migrateCheck(body, guest.vmid, to);
            QStringList lines;
            for (const QString& e : check->errors) lines << QStringLiteral("<span style='color:#d9534f'>✖ %1</span>").arg(e.toHtmlEscaped());
            for (const QString& x : check->warnings) lines << QStringLiteral("<span style='color:#e68a00'>⚠ %1</span>").arg(x.toHtmlEscaped());
            label->setText(lines.join(QStringLiteral("<br>")));
            grow(label);
        }, [=](const QString& error) {
            if (!label) return;
            label->setText(error.toHtmlEscaped());
            grow(label);
        });
        if (storage)
            c->call("GET", QStringLiteral("/nodes/%1/storage?content=images&enabled=1").arg(to), {}, [=](const QByteArray& body) {
                if (!label || picked(target) != to) return;
                while (storage->count() > 1) storage->removeItem(1);
                for (const Storage& s : parseStorages(body)) storage->addItem(s.name, s.name);
            }, [](const QString&) {});
    };
    QObject::connect(target, &QComboBox::currentIndexChanged, &w, recheck);
    recheck();
    if (!w.run() || !c) return;
    if (!check->errors.isEmpty())
        return (void)QMessageBox::warning(parent, tr("Migrate"), tr("It can't be migrated to %1:").arg(picked(target)) + QLatin1Char('\n') + check->errors.join(QLatin1Char('\n')));
    QUrlQuery form;
    form.addQueryItem(QStringLiteral("target"), picked(target));
    if (running) form.addQueryItem(container ? QStringLiteral("restart") : QStringLiteral("online"), QStringLiteral("1"));
    if (check->localDisks) form.addQueryItem(QStringLiteral("with-local-disks"), QStringLiteral("1"));
    if (storage && check->localDisks && !storage->currentData().toString().isEmpty()) form.addQueryItem(QStringLiteral("targetstorage"), storage->currentData().toString());
    start(client, guest.node, "POST", ProxmoxClient::guestPath(guest, QStringLiteral("migrate")), form, parent,
          tr("Migrating %1 to %2…").arg(name(guest), picked(target)), tr("%1 migrated to %2").arg(name(guest), picked(target)), report);
}

void removeGuest(ProxmoxClient* client, const Guest& guest, QWidget* parent, Report report)
{
    Window w(parent, tr("Destroy %1 %2 (%3)").arg(kind(guest)).arg(guest.vmid).arg(name(guest)));
    QLineEdit* id = line({});
    QCheckBox* purge = check(tr("Purge from job configurations"), true);
    QCheckBox* unreferenced = check(tr("Destroy unreferenced disks owned by guest"), false);
    auto* warning = new QLabel(tr("This removes it and its disks for good. Referenced disks will always be destroyed."));
    warning->setWordWrap(true);
    w.add(Window::Wide, {}, warning);
    w.add(Window::Wide, tr("Please enter the ID to confirm (%1):").arg(guest.vmid), id);
    w.add(Window::Wide, {}, purge, tr("Also out of backup jobs, replication and HA"));
    w.add(Window::Wide, {}, unreferenced, tr("Disks on its storages named after it, though not in its configuration"));
    if (!w.run()) return;
    if (id->text().trimmed() != QString::number(guest.vmid)) return (void)QMessageBox::information(parent, tr("Remove"), tr("The ID didn't match: nothing was removed."));
    const QString path = QStringLiteral("/nodes/%1/%2/%3?purge=%4&destroy-unreferenced-disks=%5")
                             .arg(QString::fromStdString(guest.node), QString::fromStdString(guest.type))
                             .arg(guest.vmid)
                             .arg(purge->isChecked() ? 1 : 0)
                             .arg(unreferenced->isChecked() ? 1 : 0);
    start(client, guest.node, "DELETE", path, {}, parent, tr("Removing %1…").arg(name(guest)), tr("%1 removed").arg(name(guest)), report);
}

namespace {
// The web UI's wizards: tabs of two columns, Back and Next, a Confirm tab with what is sent and "Start after created".
class Wizard : public QDialog {
public:
    struct Tab {
        QFormLayout *left, *right;
        QVBoxLayout* below;
    };
    Wizard(QWidget* parent, const QString& title) : QDialog(parent)
    {
        setWindowTitle(title);
        tabs_ = new QTabWidget;
        back_ = new QPushButton(tr("&Back"));
        next_ = new QPushButton(tr("&Next"));
        finish_ = new QPushButton(tr("&Finish"));
        auto* cancel = new QPushButton(tr("Cancel"));
        for (QPushButton* b : {back_, next_, finish_, cancel}) b->setAutoDefault(false);
        next_->setDefault(true);
        connect(back_, &QPushButton::clicked, this, [this] { tabs_->setCurrentIndex(tabs_->currentIndex() - 1); });
        connect(next_, &QPushButton::clicked, this, [this] {
            if (valid()) tabs_->setCurrentIndex(tabs_->currentIndex() + 1);
        });
        connect(finish_, &QPushButton::clicked, this, [this] {
            if (valid()) accept();
        });
        connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
        connect(tabs_, &QTabWidget::currentChanged, this, [this](int i) {
            back_->setEnabled(i > 0);
            const bool last = i == tabs_->count() - 1;
            next_->setVisible(!last);
            finish_->setVisible(last);
            (last ? finish_ : next_)->setDefault(true);
            if (last && list_) showParams();
        });
        auto* buttons = new QHBoxLayout;
        buttons->addStretch();
        for (QPushButton* b : {back_, next_, finish_, cancel}) buttons->addWidget(b);
        auto* layout = new QVBoxLayout(this);
        layout->addWidget(tabs_, 1);
        layout->addLayout(buttons);
        resize(760, 480);
    }
    Tab add(const QString& title)
    {
        auto* page = new QWidget;
        auto* columns = new QHBoxLayout;
        columns->setSpacing(24);
        Tab t{new QFormLayout, new QFormLayout, new QVBoxLayout(page)};
        for (QFormLayout* f : {t.left, t.right}) {
            f->setVerticalSpacing(8);
            columns->addLayout(f, 1);
        }
        t.below->addLayout(columns);
        tabs_->addTab(page, title);
        return t;
    }
    // last: the parameters, a check of the tabs (an error moves there and says why)
    bool run(std::function<QUrlQuery()> params, std::function<std::pair<int, QString>()> check)
    {
        params_ = std::move(params);
        check_ = std::move(check);
        Tab confirm = add(tr("Confirm"));
        list_ = new QTreeWidget;
        list_->setHeaderLabels({tr("Key"), tr("Value")});
        list_->setRootIsDecorated(false);
        confirm.below->addWidget(list_, 1);
        start_ = new QCheckBox(tr("Start after created"));
        confirm.below->addWidget(start_);
        tabs_->setCurrentIndex(0);
        back_->setEnabled(false);
        finish_->hide();
        next_->show();
        next_->setDefault(true);
        return exec() == QDialog::Accepted;
    }
    QUrlQuery params() const
    {
        QUrlQuery q = params_();
        if (start_->isChecked()) q.addQueryItem(QStringLiteral("start"), QStringLiteral("1"));
        return q;
    }

private:
    bool valid()
    {
        const auto [tab, error] = check_();
        if (error.isEmpty() || tab > tabs_->currentIndex()) return true;
        tabs_->setCurrentIndex(tab);
        QMessageBox::warning(this, windowTitle(), error);
        return false;
    }
    void showParams()
    {
        list_->clear();
        for (const auto& [key, value] : params_().queryItems(QUrl::FullyDecoded))
            new QTreeWidgetItem(list_, {key, key.contains(QLatin1String("password")) ? QStringLiteral("********") : value});
        list_->resizeColumnToContents(0);
    }

    QTabWidget* tabs_;
    QPushButton *back_, *next_, *finish_;
    QTreeWidget* list_ = nullptr;
    QCheckBox* start_ = nullptr;
    std::function<QUrlQuery()> params_;
    std::function<std::pair<int, QString>()> check_;
};

void add(QUrlQuery& q, const QString& key, const QString& value)
{
    if (!value.isEmpty()) q.addQueryItem(key, QString(value).replace(QLatin1Char('%'), QStringLiteral("%25")));
}

QString startup(QLineEdit* order, QLineEdit* up, QLineEdit* down)
{
    QStringList parts;
    if (!order->text().isEmpty()) parts << QStringLiteral("order=") + order->text();
    if (!up->text().isEmpty()) parts << QStringLiteral("up=") + up->text();
    if (!down->text().isEmpty()) parts << QStringLiteral("down=") + down->text();
    return parts.join(QLatin1Char(','));
}

Items storageItems(const std::vector<Storage>& storages)
{
    Items out;
    for (const Storage& s : storages) out << std::pair(s.name, s.name);
    return out;
}
} // namespace

void createVm(ProxmoxClient* client, const QString& node, QWidget* parent, Report report)
{
    const QPointer<ProxmoxClient> c = client;
    const QPointer<QWidget> p = parent;
    const QString at = QStringLiteral("/nodes/") + node;
    fetch(client, {QStringLiteral("/cluster/nextid"), at + QStringLiteral("/storage?content=images&enabled=1"), at + QStringLiteral("/storage?content=iso&enabled=1"),
                   at + QStringLiteral("/network?type=any_bridge"), at + QStringLiteral("/capabilities/qemu/cpu")},
          [=](const QList<QByteArray>& got) {
              if (!c || !p) return;
              const std::vector<Storage> isoStorages = parseStorages(got[2]);
              QStringList paths;
              for (const Storage& s : isoStorages) paths << at + QStringLiteral("/storage/%1/content?content=iso").arg(s.name);
              auto open = [=](const QList<QByteArray>& isoLists) {
                  if (!c || !p) return;
                  const std::vector<Storage> storages = parseStorages(got[1]);
                  const QStringList bridges = bridgeNames(got[3]);
                  std::vector<GridRow> cpus = cpuModels(got[4]);
                  Wizard wz(p, tr("Create: Virtual Machine on %1").arg(node));

                  Wizard::Tab general = wz.add(tr("General"));
                  QSpinBox* id = number(100, 999999999, nextId(got[0]));
                  QLineEdit* vmName = line({});
                  QCheckBox* onboot = check({}, false);
                  QLineEdit *order = line({}, tr("any")), *up = line({}, tr("default")), *down = line({}, tr("default"));
                  general.left->addRow(tr("Node:"), new QLabel(node));
                  general.left->addRow(tr("VM ID:"), id);
                  general.left->addRow(tr("Name:"), vmName);
                  general.right->addRow(tr("Start at boot:"), onboot);
                  general.right->addRow(tr("Start/Shutdown order:"), order);
                  general.right->addRow(tr("Startup delay:"), up);
                  general.right->addRow(tr("Shutdown timeout:"), down);

                  Wizard::Tab os = wz.add(tr("OS"));
                  auto* useIso = new QRadioButton(tr("Use CD/DVD disc image file (iso)"));
                  auto* useDrive = new QRadioButton(tr("Use physical CD/DVD Drive"));
                  auto* noMedia = new QRadioButton(tr("Do not use any media"));
                  useIso->setChecked(true);
                  QComboBox* isoStorage = choice(storageItems(isoStorages), isoStorages.empty() ? QString() : isoStorages.front().name);
                  auto isosOn = [=](const QString& storage) {
                      std::vector<GridRow> out;
                      for (qsizetype i = 0; i < qsizetype(isoStorages.size()); ++i)
                          if (isoStorages[size_t(i)].name == storage) out = isoImages(isoLists.value(i));
                      return out;
                  };
                  QComboBox* iso = grid({tr("Name"), tr("Size")}, isosOn(picked(isoStorage)), first(isosOn(picked(isoStorage))));
                  QObject::connect(isoStorage, &QComboBox::currentIndexChanged, &wz, [=] { setRows(iso, isosOn(picked(isoStorage)), first(isosOn(picked(isoStorage)))); });
                  QComboBox* ostype = choice(choicesOf(QStringLiteral("ostype"), false), QStringLiteral("l26"));
                  os.left->addRow(useIso);
                  os.left->addRow(tr("Storage:"), isoStorage);
                  os.left->addRow(tr("ISO image:"), iso);
                  os.left->addRow(useDrive);
                  os.left->addRow(noMedia);
                  os.right->addRow(tr("Guest OS:"), ostype);
                  for (QRadioButton* r : {useIso, useDrive, noMedia})
                      QObject::connect(r, &QRadioButton::toggled, &wz, [=] {
                          isoStorage->setEnabled(useIso->isChecked());
                          iso->setEnabled(useIso->isChecked());
                      });

                  Wizard::Tab system = wz.add(tr("System"));
                  QComboBox* vga = choice(displayTypes(), {});
                  QComboBox* machine = choice(items({{"", QT_TRANSLATE_NOOP("ProxmoxSettings", "Default (i440fx)")}, {"q35", "q35"}}), {});
                  QComboBox* bios = choice(choicesOf(QStringLiteral("bios"), false), {});
                  QComboBox* scsihw = choice(choicesOf(QStringLiteral("scsihw"), false), QStringLiteral("virtio-scsi-single"));
                  QCheckBox* agent = check({}, false);
                  QCheckBox* efi = check({}, true);
                  QComboBox* efiStorage = storageGrid(storages, {});
                  QCheckBox* keys = check({}, true);
                  QCheckBox* tpm = check({}, false);
                  QComboBox* tpmStorage = storageGrid(storages, {});
                  QComboBox* tpmVersion = choice(items({{"v2.0", "v2.0"}, {"v1.2", "v1.2"}}), QStringLiteral("v2.0"));
                  system.left->addRow(tr("Graphic card:"), vga);
                  system.left->addRow(tr("Machine:"), machine);
                  system.left->addRow(tr("BIOS:"), bios);
                  system.left->addRow(tr("Add EFI Disk:"), efi);
                  system.left->addRow(tr("EFI Storage:"), efiStorage);
                  system.left->addRow(tr("Pre-Enroll keys:"), keys);
                  system.right->addRow(tr("SCSI Controller:"), scsihw);
                  system.right->addRow(tr("Qemu Agent:"), agent);
                  system.right->addRow(tr("Add TPM:"), tpm);
                  system.right->addRow(tr("TPM Storage:"), tpmStorage);
                  system.right->addRow(tr("Version:"), tpmVersion);
                  auto systemUpdate = [=] {
                      const bool ovmf = picked(bios) == QLatin1String("ovmf");
                      efi->setEnabled(ovmf);
                      efiStorage->setEnabled(ovmf && efi->isChecked());
                      keys->setEnabled(ovmf && efi->isChecked());
                      tpmStorage->setEnabled(tpm->isChecked());
                      tpmVersion->setEnabled(tpm->isChecked());
                  };
                  QObject::connect(bios, &QComboBox::currentIndexChanged, &wz, systemUpdate);
                  QObject::connect(efi, &QCheckBox::toggled, &wz, systemUpdate);
                  QObject::connect(tpm, &QCheckBox::toggled, &wz, systemUpdate);
                  systemUpdate();

                  Wizard::Tab disks = wz.add(tr("Disks"));
                  QCheckBox* noDisk = check(tr("No hard disk"), false);
                  QComboBox* bus = choice(items({{"ide", "IDE"}, {"sata", "SATA"}, {"scsi", "SCSI"}, {"virtio", "VirtIO Block"}}), QStringLiteral("scsi"));
                  QSpinBox* busNumber = number(0, 30, 0);
                  auto* slot = new QWidget;
                  auto* slotLayout = new QHBoxLayout(slot);
                  slotLayout->setContentsMargins(0, 0, 0, 0);
                  slotLayout->addWidget(bus, 1);
                  slotLayout->addWidget(busNumber);
                  QComboBox* diskStorage = storageGrid(storages, {});
                  QSpinBox* size = number(1, 128 * 1024, 32);
                  QComboBox* cache = choice(choicesOf(QStringLiteral("cache"), false), {});
                  QCheckBox* discard = check({}, false);
                  QCheckBox* iothread = check({}, true);
                  QCheckBox* ssd = check({}, false);
                  QCheckBox* backup = check({}, true);
                  disks.left->addRow(noDisk);
                  disks.left->addRow(tr("Bus/Device:"), slot);
                  disks.left->addRow(tr("Storage:"), diskStorage);
                  disks.left->addRow(tr("Disk size (GiB):"), size);
                  disks.right->addRow(tr("Cache:"), cache);
                  disks.right->addRow(tr("Discard:"), discard);
                  disks.right->addRow(tr("IO thread:"), iothread);
                  disks.right->addRow(tr("SSD emulation:"), ssd);
                  disks.right->addRow(tr("Backup:"), backup);
                  QObject::connect(noDisk, &QCheckBox::toggled, &wz, [=](bool none) {
                      for (QWidget* f : std::initializer_list<QWidget*>{slot, diskStorage, size, cache, discard, iothread, ssd, backup}) f->setEnabled(!none);
                  });

                  Wizard::Tab cpu = wz.add(tr("CPU"));
                  QSpinBox* sockets = number(1, 4, 1);
                  QSpinBox* cores = number(1, 8192, 1);
                  QComboBox* cpuType = grid({tr("Model"), tr("Vendor")}, cpus, QStringLiteral("x86-64-v2-AES"));
                  cpu.left->addRow(tr("Sockets:"), sockets);
                  cpu.left->addRow(tr("Cores:"), cores);
                  cpu.right->addRow(tr("Type:"), cpuType);

                  Wizard::Tab memory = wz.add(tr("Memory"));
                  QSpinBox* mem = number(16, 4 << 20, 2048);
                  QSpinBox* minimum = number(0, 4 << 20, 2048);
                  QCheckBox* balloon = check({}, true);
                  memory.left->addRow(tr("Memory (MiB):"), mem);
                  memory.left->addRow(tr("Minimum memory (MiB):"), minimum);
                  memory.right->addRow(tr("Ballooning Device:"), balloon);
                  QObject::connect(mem, &QSpinBox::valueChanged, minimum, &QSpinBox::setValue);
                  QObject::connect(balloon, &QCheckBox::toggled, minimum, &QWidget::setEnabled);

                  Wizard::Tab network = wz.add(tr("Network"));
                  QCheckBox* noNet = check(tr("No network device"), false);
                  QComboBox* bridge = choice(named(bridges), bridges.isEmpty() ? QString() : bridges.first());
                  QSpinBox* vlan = number(0, 4094, 0, tr("no VLAN"));
                  QCheckBox* firewall = check({}, true);
                  QComboBox* model = choice(choicesOf(QStringLiteral("model"), false), QStringLiteral("virtio"));
                  QLineEdit* mac = line({}, tr("auto"));
                  network.left->addRow(noNet);
                  network.left->addRow(tr("Bridge:"), bridge);
                  network.left->addRow(tr("VLAN Tag:"), vlan);
                  network.left->addRow(tr("Firewall:"), firewall);
                  network.right->addRow(tr("Model:"), model);
                  network.right->addRow(tr("MAC address:"), mac);
                  QObject::connect(noNet, &QCheckBox::toggled, &wz, [=](bool none) {
                      for (QWidget* f : std::initializer_list<QWidget*>{bridge, vlan, firewall, model, mac}) f->setEnabled(!none);
                  });

                  auto storageNamed = [storages](const QString& name) {
                      for (const Storage& s : storages)
                          if (s.name == name) return s;
                      return Storage{name, {}};
                  };
                  auto params = [=] {
                      QUrlQuery q;
                      q.addQueryItem(QStringLiteral("vmid"), QString::number(id->value()));
                      add(q, QStringLiteral("name"), vmName->text());
                      if (onboot->isChecked()) q.addQueryItem(QStringLiteral("onboot"), QStringLiteral("1"));
                      add(q, QStringLiteral("startup"), startup(order, up, down));
                      q.addQueryItem(QStringLiteral("ostype"), picked(ostype));
                      QStringList boot;
                      const QString diskKey = picked(bus) + QString::number(busNumber->value());
                      if (!noDisk->isChecked()) {
                          QStringList d = {newDisk(storageNamed(picked(diskStorage)), size->value(), {})};
                          if (!picked(cache).isEmpty()) d << QStringLiteral("cache=") + picked(cache);
                          if (discard->isChecked()) d << QStringLiteral("discard=on");
                          if (iothread->isChecked() && (picked(bus) == QLatin1String("scsi") || picked(bus) == QLatin1String("virtio"))) d << QStringLiteral("iothread=1");
                          if (ssd->isChecked() && picked(bus) != QLatin1String("virtio")) d << QStringLiteral("ssd=1");
                          if (!backup->isChecked()) d << QStringLiteral("backup=0");
                          q.addQueryItem(diskKey, d.join(QLatin1Char(',')));
                          boot << diskKey;
                      }
                      const QString cdKey = diskKey == QLatin1String("ide2") ? QStringLiteral("ide0") : QStringLiteral("ide2");
                      if (useIso->isChecked() && !picked(iso).isEmpty()) q.addQueryItem(cdKey, picked(iso) + QStringLiteral(",media=cdrom"));
                      else if (useDrive->isChecked()) q.addQueryItem(cdKey, QStringLiteral("cdrom,media=cdrom"));
                      if (!noMedia->isChecked()) boot << cdKey;
                      add(q, QStringLiteral("vga"), picked(vga));
                      add(q, QStringLiteral("machine"), picked(machine));
                      add(q, QStringLiteral("bios"), picked(bios));
                      if (efi->isEnabled() && efi->isChecked())
                          q.addQueryItem(QStringLiteral("efidisk0"), newDisk(storageNamed(picked(efiStorage)), 1, {}) + QStringLiteral(",efitype=4m") +
                                                                         (keys->isChecked() ? QStringLiteral(",pre-enrolled-keys=1") : QString()));
                      if (tpm->isChecked()) q.addQueryItem(QStringLiteral("tpmstate0"), QStringLiteral("%1:1,version=%2").arg(picked(tpmStorage), picked(tpmVersion)));
                      add(q, QStringLiteral("scsihw"), picked(scsihw));
                      if (agent->isChecked()) q.addQueryItem(QStringLiteral("agent"), QStringLiteral("1"));
                      q.addQueryItem(QStringLiteral("sockets"), QString::number(sockets->value()));
                      q.addQueryItem(QStringLiteral("cores"), QString::number(cores->value()));
                      add(q, QStringLiteral("cpu"), picked(cpuType));
                      q.addQueryItem(QStringLiteral("memory"), QString::number(mem->value()));
                      if (!balloon->isChecked()) q.addQueryItem(QStringLiteral("balloon"), QStringLiteral("0"));
                      else if (minimum->value() != mem->value()) q.addQueryItem(QStringLiteral("balloon"), QString::number(minimum->value()));
                      if (!noNet->isChecked()) {
                          QString net = picked(model) + (mac->text().isEmpty() ? QString() : QLatin1Char('=') + mac->text()) + QStringLiteral(",bridge=") + picked(bridge);
                          if (vlan->value()) net += QStringLiteral(",tag=%1").arg(vlan->value());
                          if (firewall->isChecked()) net += QStringLiteral(",firewall=1");
                          q.addQueryItem(QStringLiteral("net0"), net);
                          boot << QStringLiteral("net0");
                      }
                      if (!boot.isEmpty()) q.addQueryItem(QStringLiteral("boot"), QStringLiteral("order=") + boot.join(QLatin1Char(';')));
                      return q;
                  };
                  auto check = [=]() -> std::pair<int, QString> {
                      if (useIso->isChecked() && picked(iso).isEmpty()) return {1, tr("Choose an ISO image, or another kind of media.")};
                      if (!noDisk->isChecked() && picked(diskStorage).isEmpty()) return {3, tr("No storage on %1 takes disk images.").arg(node)};
                      if (!noNet->isChecked() && picked(bridge).isEmpty()) return {6, tr("Choose a bridge, or no network device.")};
                      return {-1, {}};
                  };
                  if (!wz.run(params, check) || !c) return;
                  start(c, node.toStdString(), "POST", at + QStringLiteral("/qemu"), wz.params(), p, tr("Creating VM %1…").arg(id->value()),
                        tr("VM %1 created").arg(id->value()), report);
              };
              if (paths.isEmpty()) return open({});
              fetch(c, paths, open);
          });
}

void createCt(ProxmoxClient* client, const QString& node, QWidget* parent, Report report)
{
    const QPointer<ProxmoxClient> c = client;
    const QPointer<QWidget> p = parent;
    const QString at = QStringLiteral("/nodes/") + node;
    fetch(client, {QStringLiteral("/cluster/nextid"), at + QStringLiteral("/storage?content=rootdir&enabled=1"), at + QStringLiteral("/storage?content=vztmpl&enabled=1"),
                   at + QStringLiteral("/network?type=any_bridge")},
          [=](const QList<QByteArray>& got) {
              if (!c || !p) return;
              const std::vector<Storage> templateStorages = parseStorages(got[2]);
              QStringList paths;
              for (const Storage& s : templateStorages) paths << at + QStringLiteral("/storage/%1/content?content=vztmpl").arg(s.name);
              auto open = [=](const QList<QByteArray>& lists) {
                  if (!c || !p) return;
                  const std::vector<Storage> storages = parseStorages(got[1]);
                  const QStringList bridges = bridgeNames(got[3]);
                  Wizard wz(p, tr("Create: LXC Container on %1").arg(node));

                  Wizard::Tab general = wz.add(tr("General"));
                  QSpinBox* id = number(100, 999999999, nextId(got[0]));
                  QLineEdit* hostname = line({});
                  QCheckBox* unprivileged = check({}, true);
                  QCheckBox* nesting = check({}, true);
                  QLineEdit* password = line({});
                  QLineEdit* again = line({});
                  for (QLineEdit* e : {password, again}) e->setEchoMode(QLineEdit::Password);
                  QLineEdit* key = line({}, tr("ssh-ed25519 AAAA… (optional)"));
                  general.left->addRow(tr("Node:"), new QLabel(node));
                  general.left->addRow(tr("CT ID:"), id);
                  general.left->addRow(tr("Hostname:"), hostname);
                  general.left->addRow(tr("Unprivileged container:"), unprivileged);
                  general.left->addRow(tr("Nesting:"), nesting);
                  general.right->addRow(tr("Password:"), password);
                  general.right->addRow(tr("Confirm password:"), again);
                  general.right->addRow(tr("SSH public key:"), key);

                  Wizard::Tab tmpl = wz.add(tr("Template"));
                  QComboBox* tmplStorage = choice(storageItems(templateStorages), templateStorages.empty() ? QString() : templateStorages.front().name);
                  auto templatesOn = [=](const QString& storage) {
                      std::vector<GridRow> out;
                      for (qsizetype i = 0; i < qsizetype(templateStorages.size()); ++i)
                          if (templateStorages[size_t(i)].name == storage) out = isoImages(lists.value(i)); // same columns: name, size
                      return out;
                  };
                  QComboBox* ostemplate = grid({tr("Name"), tr("Size")}, templatesOn(picked(tmplStorage)), first(templatesOn(picked(tmplStorage))));
                  QObject::connect(tmplStorage, &QComboBox::currentIndexChanged, &wz,
                                   [=] { setRows(ostemplate, templatesOn(picked(tmplStorage)), first(templatesOn(picked(tmplStorage)))); });
                  tmpl.left->addRow(tr("Storage:"), tmplStorage);
                  tmpl.left->addRow(tr("Template:"), ostemplate);

                  Wizard::Tab disks = wz.add(tr("Disks"));
                  QComboBox* storage = storageGrid(storages, {});
                  QSpinBox* size = number(1, 128 * 1024, 8);
                  disks.left->addRow(tr("Storage:"), storage);
                  disks.left->addRow(tr("Disk size (GiB):"), size);

                  Wizard::Tab cpu = wz.add(tr("CPU"));
                  QSpinBox* cores = number(1, 8192, 1);
                  cpu.left->addRow(tr("Cores:"), cores);

                  Wizard::Tab memory = wz.add(tr("Memory"));
                  QSpinBox* mem = number(16, 4 << 20, 512);
                  QSpinBox* swap = number(0, 4 << 20, 512);
                  memory.left->addRow(tr("Memory (MiB):"), mem);
                  memory.left->addRow(tr("Swap (MiB):"), swap);

                  Wizard::Tab network = wz.add(tr("Network"));
                  QLineEdit* nic = line(QStringLiteral("eth0"));
                  QLineEdit* mac = line({}, tr("auto"));
                  QComboBox* bridge = choice(named(bridges), bridges.isEmpty() ? QString() : bridges.first());
                  QSpinBox* vlan = number(0, 4094, 0, tr("no VLAN"));
                  QCheckBox* firewall = check({}, true);
                  QComboBox* v4 = choice(items({{"static", QT_TRANSLATE_NOOP("ProxmoxSettings", "Static")}, {"dhcp", "DHCP"}}), QStringLiteral("static"));
                  QLineEdit* ip = line({}, QStringLiteral("192.168.1.20/24"));
                  QLineEdit* gw = line({});
                  QComboBox* v6 = choice(items({{"static", QT_TRANSLATE_NOOP("ProxmoxSettings", "Static")}, {"dhcp", "DHCP"}, {"auto", "SLAAC"}}), QStringLiteral("static"));
                  QLineEdit* ip6 = line({});
                  QLineEdit* gw6 = line({});
                  network.left->addRow(tr("Name:"), nic);
                  network.left->addRow(tr("MAC address:"), mac);
                  network.left->addRow(tr("Bridge:"), bridge);
                  network.left->addRow(tr("VLAN Tag:"), vlan);
                  network.left->addRow(tr("Firewall:"), firewall);
                  network.right->addRow(tr("IPv4:"), v4);
                  network.right->addRow(tr("IPv4/CIDR:"), ip);
                  network.right->addRow(tr("Gateway (IPv4):"), gw);
                  network.right->addRow(tr("IPv6:"), v6);
                  network.right->addRow(tr("IPv6/CIDR:"), ip6);
                  network.right->addRow(tr("Gateway (IPv6):"), gw6);
                  auto netUpdate = [=] {
                      const bool s4 = picked(v4) == QLatin1String("static"), s6 = picked(v6) == QLatin1String("static");
                      ip->setEnabled(s4);
                      gw->setEnabled(s4);
                      ip6->setEnabled(s6);
                      gw6->setEnabled(s6);
                  };
                  QObject::connect(v4, &QComboBox::currentIndexChanged, &wz, netUpdate);
                  QObject::connect(v6, &QComboBox::currentIndexChanged, &wz, netUpdate);

                  Wizard::Tab dns = wz.add(tr("DNS"));
                  QLineEdit* domain = line({}, tr("use host settings"));
                  QLineEdit* servers = line({}, tr("use host settings"));
                  dns.left->addRow(tr("DNS domain:"), domain);
                  dns.left->addRow(tr("DNS servers:"), servers);

                  auto params = [=] {
                      QUrlQuery q;
                      q.addQueryItem(QStringLiteral("vmid"), QString::number(id->value()));
                      add(q, QStringLiteral("hostname"), hostname->text());
                      q.addQueryItem(QStringLiteral("ostemplate"), picked(ostemplate));
                      add(q, QStringLiteral("password"), password->text());
                      add(q, QStringLiteral("ssh-public-keys"), key->text().trimmed());
                      q.addQueryItem(QStringLiteral("unprivileged"), unprivileged->isChecked() ? QStringLiteral("1") : QStringLiteral("0"));
                      if (nesting->isChecked()) q.addQueryItem(QStringLiteral("features"), QStringLiteral("nesting=1"));
                      q.addQueryItem(QStringLiteral("rootfs"), QStringLiteral("%1:%2").arg(picked(storage)).arg(size->value()));
                      q.addQueryItem(QStringLiteral("cores"), QString::number(cores->value()));
                      q.addQueryItem(QStringLiteral("memory"), QString::number(mem->value()));
                      q.addQueryItem(QStringLiteral("swap"), QString::number(swap->value()));
                      QStringList net = {QStringLiteral("name=") + nic->text(), QStringLiteral("bridge=") + picked(bridge)};
                      if (!mac->text().isEmpty()) net << QStringLiteral("hwaddr=") + mac->text();
                      if (vlan->value()) net << QStringLiteral("tag=%1").arg(vlan->value());
                      if (firewall->isChecked()) net << QStringLiteral("firewall=1");
                      if (picked(v4) != QLatin1String("static")) net << QStringLiteral("ip=") + picked(v4);
                      else if (!ip->text().isEmpty()) net << QStringLiteral("ip=") + ip->text();
                      if (picked(v4) == QLatin1String("static") && !gw->text().isEmpty()) net << QStringLiteral("gw=") + gw->text();
                      if (picked(v6) != QLatin1String("static")) net << QStringLiteral("ip6=") + picked(v6);
                      else if (!ip6->text().isEmpty()) net << QStringLiteral("ip6=") + ip6->text();
                      if (picked(v6) == QLatin1String("static") && !gw6->text().isEmpty()) net << QStringLiteral("gw6=") + gw6->text();
                      q.addQueryItem(QStringLiteral("net0"), net.join(QLatin1Char(',')));
                      add(q, QStringLiteral("searchdomain"), domain->text());
                      add(q, QStringLiteral("nameserver"), servers->text());
                      return q;
                  };
                  auto check = [=]() -> std::pair<int, QString> {
                      if (password->text().isEmpty() && key->text().trimmed().isEmpty()) return {0, tr("Give it a password or an SSH public key, to log in.")};
                      if (!password->text().isEmpty() && password->text().size() < 5) return {0, tr("The password needs at least 5 characters.")};
                      if (password->text() != again->text()) return {0, tr("The passwords don't match.")};
                      if (picked(ostemplate).isEmpty()) return {1, tr("Choose a template. Templates are downloaded on the storage's page of the web UI.")};
                      if (picked(storage).isEmpty()) return {2, tr("No storage on %1 takes container disks.").arg(node)};
                      if (picked(bridge).isEmpty()) return {5, tr("Choose a bridge.")};
                      return {-1, {}};
                  };
                  if (!wz.run(params, check) || !c) return;
                  start(c, node.toStdString(), "POST", at + QStringLiteral("/lxc"), wz.params(), p, tr("Creating CT %1…").arg(id->value()),
                        tr("CT %1 created").arg(id->value()), report);
              };
              if (paths.isEmpty()) return open({});
              fetch(c, paths, open);
          });
}

namespace {
// Storage and Content, as the web UI's upload and download windows; the storages follow the content
struct Target {
    QComboBox *content, *storage;
};
Target target(Window& w, const std::vector<Storage>& iso, const std::vector<Storage>& templates)
{
    Target t{choice(items({{"iso", QT_TRANSLATE_NOOP("ProxmoxGuestActions", "ISO image")},
                           {"vztmpl", QT_TRANSLATE_NOOP("ProxmoxGuestActions", "Container template")}}),
                    iso.empty() ? QStringLiteral("vztmpl") : QStringLiteral("iso")),
             storageGrid(iso.empty() ? templates : iso, {})};
    QObject::connect(t.content, &QComboBox::currentIndexChanged, t.storage, [t, iso, templates] {
        const std::vector<Storage>& list = picked(t.content) == QLatin1String("iso") ? iso : templates;
        setRows(t.storage, storageRows(list), list.empty() ? QString() : list.front().name);
    });
    w.add(Window::Left, tr("&Storage:"), t.storage);
    w.add(Window::Left, tr("&Content:"), t.content);
    return t;
}

bool validName(const QString& name) { return QRegularExpression(QStringLiteral("^[^\"/\\\\\\r\\n]+$")).match(name).hasMatch(); }

void withStorages(ProxmoxClient* c, const QString& node, QWidget* parent,
                  std::function<void(const std::vector<Storage>& iso, const std::vector<Storage>& templates)> then)
{
    const QString at = QStringLiteral("/nodes/") + node;
    fetch(c, {at + QStringLiteral("/storage?content=iso&enabled=1"), at + QStringLiteral("/storage?content=vztmpl&enabled=1")},
          [then, node, p = QPointer<QWidget>(parent)](const QList<QByteArray>& got) {
              if (!p) return;
              const std::vector<Storage> iso = parseStorages(got[0]), templates = parseStorages(got[1]);
              if (iso.empty() && templates.empty())
                  return void(QMessageBox::warning(p, tr("Proxmox"), tr("No storage of %1 takes ISO images or container templates that this login may use.").arg(node)));
              then(iso, templates);
          });
}
} // namespace

void uploadToStorage(ProxmoxClient* c, const QString& node, QWidget* parent, Report report)
{
    const QPointer<ProxmoxClient> client = c;
    withStorages(c, node, parent, [=](const std::vector<Storage>& iso, const std::vector<Storage>& templates) {
        Window w(parent, tr("Upload"));
        Target t = target(w, iso, templates);
        auto* file = line({}, tr("Choose a file"));
        auto* name = line({});
        auto* browse = new QPushButton(tr("Se&lect File…"));
        auto* row = new QWidget;
        auto* rowLayout = new QHBoxLayout(row);
        rowLayout->setContentsMargins(0, 0, 0, 0);
        rowLayout->addWidget(file, 1);
        rowLayout->addWidget(browse);
        QObject::connect(browse, &QPushButton::clicked, row, [file, name, content = t.content, row] {
            const QString path = QFileDialog::getOpenFileName(row, tr("Upload"), file->text(),
                                                              picked(content) == QLatin1String("iso") ? tr("Images (*.iso *.img);;All files (*)")
                                                                                                    : tr("Templates (*.tar.gz *.tar.xz *.tar.zst);;All files (*)"));
            if (path.isEmpty()) return;
            file->setText(path);
            name->setText(QFileInfo(path).fileName());
        });
        w.add(Window::Wide, tr("&File:"), row);
        w.add(Window::Wide, tr("File &name:"), name, tr("Its name on the storage"));
        if (!w.run() || !client) return;
        const QString path = file->text(), fileName = name->text().trimmed();
        auto* data = new QFile(path);
        if (!data->open(QIODevice::ReadOnly)) {
            QMessageBox::warning(parent, tr("Upload"), tr("Can't read %1: %2").arg(path, data->errorString()));
            return delete data;
        }
        if (!validName(fileName)) {
            QMessageBox::warning(parent, tr("Upload"), tr("The file name can't be empty or have \", / or \\ in it."));
            return delete data;
        }
        auto* parts = new QHttpMultiPart(QHttpMultiPart::FormDataType);
        QHttpPart content;
        content.setHeader(QNetworkRequest::ContentDispositionHeader, QStringLiteral("form-data; name=\"content\""));
        content.setBody(picked(t.content).toLatin1());
        QHttpPart part; // the file last, as the web UI sends it
        part.setHeader(QNetworkRequest::ContentDispositionHeader, QStringLiteral("form-data; name=\"filename\"; filename=\"%1\"").arg(fileName));
        part.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/octet-stream"));
        part.setBodyDevice(data);
        data->setParent(parts);
        parts->append(content);
        parts->append(part);
        const QString storage = picked(t.storage);
        auto* progress = new QProgressDialog(tr("Uploading %1 to %2…").arg(fileName, storage), tr("Cancel"), 0, 100, parent);
        progress->setWindowTitle(tr("Upload"));
        progress->setAttribute(Qt::WA_DeleteOnClose);
        progress->setMinimumDuration(0);
        progress->setAutoClose(false);
        progress->setAutoReset(false);
        const std::string nodeId = node.toStdString();
        QNetworkReply* reply = client->upload(QStringLiteral("/nodes/%1/storage/%2/upload").arg(node, storage), parts,
            [=](const QByteArray& body) {
                if (progress) progress->close();
                report(tr("%1 uploaded; storing it on %2…").arg(fileName, storage));
                if (client) client->waitTask(nodeId, body, [=](const QString& error) {
                    report(error.isEmpty() ? tr("%1 is on %2.").arg(fileName, storage) : error);
                    if (!error.isEmpty() && parent) QMessageBox::warning(parent, tr("Upload"), error);
                });
            },
            [=](const QString& error) {
                if (progress) progress->close();
                report(error);
                if (parent) QMessageBox::warning(parent, tr("Upload"), error);
            });
        QObject::connect(reply, &QNetworkReply::uploadProgress, progress, [progress](qint64 sent, qint64 total) {
            if (total > 0) progress->setValue(int(sent * 100 / total));
        });
        QObject::connect(progress, &QProgressDialog::canceled, reply, [reply, progress, report] {
            reply->abort();
            progress->close();
            report(tr("Upload canceled."));
        });
        progress->show();
    });
}

void downloadToStorage(ProxmoxClient* c, const QString& node, QWidget* parent, Report report)
{
    const QPointer<ProxmoxClient> client = c;
    withStorages(c, node, parent, [=](const std::vector<Storage>& iso, const std::vector<Storage>& templates) {
        Window w(parent, tr("Download from URL"));
        Target t = target(w, iso, templates);
        auto* url = line({}, QStringLiteral("https://"));
        auto* name = line({});
        auto* verify = check({}, true);
        QObject::connect(url, &QLineEdit::textEdited, name, [url, name] { // the URL's last part, as long as the name is not typed
            if (!name->isModified()) name->setText(QUrl(url->text().trimmed()).fileName());
        });
        url->setMinimumWidth(420);
        QTimer::singleShot(0, url, [url] { url->setFocus(); }); // the window focuses its first field when shown
        w.add(Window::Wide, tr("&URL:"), url);
        w.add(Window::Wide, tr("File &name:"), name, tr("Its name on the storage"));
        w.add(Window::Left, tr("&Verify certificates:"), verify, {}, true);
        if (!w.run() || !client) return;
        const QString fileName = name->text().trimmed(), storage = picked(t.storage);
        if (!QUrl(url->text().trimmed()).isValid() || url->text().trimmed().isEmpty() || !validName(fileName))
            return void(QMessageBox::warning(parent, tr("Download from URL"), tr("It needs a URL and a file name without \", / or \\ in it.")));
        QUrlQuery form;
        form.addQueryItem(QStringLiteral("content"), picked(t.content));
        form.addQueryItem(QStringLiteral("filename"), QString(fileName).replace(QLatin1Char('%'), QStringLiteral("%25")));
        form.addQueryItem(QStringLiteral("url"), url->text().trimmed().replace(QLatin1Char('%'), QStringLiteral("%25")));
        if (!verify->isChecked()) form.addQueryItem(QStringLiteral("verify-certificates"), QStringLiteral("0"));
        client->call("POST", QStringLiteral("/nodes/%1/storage/%2/download-url").arg(node, storage), formBody(form),
            [=](const QByteArray& body) {
                report(tr("Downloading %1 to %2…").arg(fileName, storage));
                const QString upid = QJsonDocument::fromJson(body).object().value(QLatin1String("data")).toString();
                if (client && parent && !upid.isEmpty()) showTask(client, node, upid, tr("Download %1").arg(fileName), parent); // its log shows the progress
            },
            [=](const QString& error) {
                report(error);
                if (parent) QMessageBox::warning(parent, tr("Download from URL"), error);
            });
    });
}

} // namespace proxmox
