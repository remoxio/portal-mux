#include "app/ProxmoxBackups.h"
#include "app/Icons.h"
#include "app/Prompts.h"
#include "app/ProxmoxClient.h"
#include "app/ProxmoxForm.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

using namespace proxmox::form;

ProxmoxBackups::ProxmoxBackups(ProxmoxClient* client, proxmox::Guest guest, QWidget* parent)
    : QWidget(parent), client_(client), guest_(std::move(guest)), container_(guest_.type == "lxc")
{
    auto* bar = new QHBoxLayout;
    auto button = [this, bar](const QString& text, void (ProxmoxBackups::*run)()) {
        auto* b = new QPushButton(text);
        b->setAutoDefault(false);
        connect(b, &QPushButton::clicked, this, run);
        bar->addWidget(b);
        return b;
    };
    backup_ = button(tr("&Backup now"), &ProxmoxBackups::backupNow);
    restore_ = button(tr("&Restore"), &ProxmoxBackups::restore);
    config_ = button(tr("Show &Configuration"), &ProxmoxBackups::showConfig);
    notes_ = button(tr("Edit &Notes"), &ProxmoxBackups::editNotes);
    protect_ = button(tr("Change &Protection"), &ProxmoxBackups::toggleProtection);
    remove_ = button(tr("Re&move"), &ProxmoxBackups::remove);
    bar->addStretch();
    bar->addWidget(new QLabel(tr("Storage:")));
    storage_ = new QComboBox;
    storage_->setMinimumWidth(140);
    connect(storage_, &QComboBox::currentIndexChanged, this, &ProxmoxBackups::load);
    bar->addWidget(storage_);

    list_ = new QTreeWidget;
    list_->setHeaderLabels({tr("Name"), tr("Notes"), tr("Protected"), tr("Date"), tr("Format"), tr("Size"), tr("Encrypted"), tr("Verify State")});
    list_->setRootIsDecorated(false);
    list_->setUniformRowHeights(true);
    list_->setAllColumnsShowFocus(true);
    list_->header()->setStretchLastSection(false);
    list_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    connect(list_, &QTreeWidget::itemSelectionChanged, this, &ProxmoxBackups::updateButtons);
    connect(list_, &QTreeWidget::itemActivated, this, &ProxmoxBackups::showConfig);
    note_ = new QLabel;
    note_->setWordWrap(true);
    note_->hide();

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addLayout(bar);
    layout->addWidget(list_, 1);
    layout->addWidget(note_);
    updateButtons();
}

void ProxmoxBackups::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    if (loaded_ || !client_) return;
    loaded_ = true;
    const QPointer<ProxmoxBackups> self = this;
    const QString at = QStringLiteral("/nodes/") + QString::fromStdString(guest_.node);
    setBusy(tr("Loading…"));
    client_->call("GET", at + QStringLiteral("/storage?content=backup&enabled=1"), {}, [self](const QByteArray& body) {
        if (!self) return;
        self->storages_ = proxmox::parseStorages(body);
        const QSignalBlocker quiet(self->storage_);
        for (const proxmox::Storage& s : self->storages_) self->storage_->addItem(s.name, s.name);
        if (self->storages_.empty()) {
            self->working_ = false;
            self->note_->setText(tr("No storage on %1 holds backups.").arg(QString::fromStdString(self->guest_.node)));
            return self->updateButtons();
        }
        self->load();
    }, [self](const QString& error) {
        if (!self) return;
        self->working_ = false;
        self->note_->setText(error);
        self->updateButtons();
    });
    client_->call("GET", at + QStringLiteral("/storage?content=%1&enabled=1").arg(container_ ? "rootdir" : "images"), {},
                  [self](const QByteArray& body) {
                      if (self) self->targets_ = proxmox::parseStorages(body);
                  }, [](const QString&) {});
}

bool ProxmoxBackups::pbs() const
{
    for (const proxmox::Storage& s : storages_)
        if (s.name == storage_->currentData().toString()) return s.type == QLatin1String("pbs");
    return false;
}

void ProxmoxBackups::load()
{
    if (!client_ || storage_->currentIndex() < 0) return;
    setBusy(tr("Loading…"));
    const QPointer<ProxmoxBackups> self = this;
    const QString path = QStringLiteral("/nodes/%1/storage/%2/content?content=backup&vmid=%3")
                             .arg(QString::fromStdString(guest_.node), storage_->currentData().toString())
                             .arg(guest_.vmid);
    client_->call("GET", path, {}, [self](const QByteArray& body) {
        if (!self) return;
        const QString was = self->selected() ? self->selected()->volid : QString();
        self->backups_ = proxmox::parseBackups(body);
        self->list_->clear();
        for (const proxmox::Backup& b : self->backups_) {
            auto* row = new QTreeWidgetItem(self->list_, {b.volid.section(QLatin1Char(':'), 1), b.notes, {},
                                                          QLocale().toString(QDateTime::fromSecsSinceEpoch(b.ctime), QStringLiteral("yyyy-MM-dd HH:mm:ss")),
                                                          b.format, proxmox::humanSize(b.size), b.encrypted ? tr("Yes") : tr("No"), b.verified});
            if (b.isProtected) row->setIcon(2, icons::lucide("lock"));
            row->setToolTip(0, b.volid);
            row->setToolTip(2, b.isProtected ? tr("Protected: it can't be removed, not by pruning either") : QString());
            if (b.volid == was) self->list_->setCurrentItem(row);
        }
        const bool pbs = self->pbs();
        self->list_->setColumnHidden(6, !pbs);
        self->list_->setColumnHidden(7, !pbs);
        for (int c = 1; c < 8; ++c) self->list_->resizeColumnToContents(c);
        self->working_ = false;
        self->note_->setText(self->backups_.empty() ? tr("No backups of it on this storage.") : QString());
        self->note_->setVisible(self->backups_.empty());
        self->updateButtons();
    }, [self](const QString& error) {
        if (!self) return;
        self->working_ = false;
        self->note_->setText(error);
        self->updateButtons();
    });
}

void ProxmoxBackups::updateButtons()
{
    const proxmox::Backup* b = working_ ? nullptr : selected();
    backup_->setEnabled(!working_ && !storages_.empty() && !guest_.isTemplate);
    backup_->setToolTip(guest_.isTemplate ? tr("A template is backed up from the cluster's backup jobs") : QString());
    for (QPushButton* button : {restore_, config_, notes_, protect_}) button->setEnabled(b);
    remove_->setEnabled(b && !b->isProtected);
    remove_->setToolTip(b && b->isProtected ? tr("Protected: change its protection first") : QString());
}

const proxmox::Backup* ProxmoxBackups::selected() const
{
    const int i = list_->indexOfTopLevelItem(list_->currentItem());
    return i >= 0 && i < int(backups_.size()) ? &backups_[size_t(i)] : nullptr;
}

QString ProxmoxBackups::contentPath(const proxmox::Backup& b) const
{
    return QStringLiteral("/nodes/%1/storage/%2/content/%3").arg(QString::fromStdString(guest_.node), b.volid.section(QLatin1Char(':'), 0, 0), b.volid);
}

void ProxmoxBackups::setBusy(const QString& text)
{
    working_ = true;
    note_->setText(text);
    note_->show();
    updateButtons();
}

void ProxmoxBackups::run(const QByteArray& method, const QString& path, const QUrlQuery& form, const QString& doing)
{
    if (!client_) return;
    setBusy(doing);
    const QPointer<ProxmoxBackups> self = this;
    auto done = [self](const QString& error) {
        if (!self) return;
        if (!error.isEmpty()) QMessageBox::warning(self, self->window()->windowTitle(), error);
        if (self->client_) self->client_->refresh();
        self->load();
    };
    client_->call(method, path, proxmox::formBody(form), [self, done](const QByteArray& body) {
        if (self && self->client_) self->client_->waitTask(self->guest_.node, body, done);
    }, done);
}

void ProxmoxBackups::backupNow()
{
    Window w(this, tr("Backup %1 %2 (%3)").arg(container_ ? tr("CT") : tr("VM")).arg(guest_.vmid).arg(QString::fromStdString(guest_.name)));
    Items storages;
    for (const proxmox::Storage& s : storages_) storages << std::pair(s.name, s.name);
    QComboBox* storage = choice(storages, storage_->currentData().toString());
    QComboBox* mode = choice(items({{"snapshot", QT_TRANSLATE_NOOP("ProxmoxBackups", "Snapshot")}, {"suspend", QT_TRANSLATE_NOOP("ProxmoxBackups", "Suspend")},
                                    {"stop", QT_TRANSLATE_NOOP("ProxmoxBackups", "Stop")}}),
                             QStringLiteral("snapshot"));
    QCheckBox* isProtected = check({}, false);
    QComboBox* compress = choice(items({{"0", QT_TRANSLATE_NOOP("ProxmoxBackups", "none")}, {"lzo", QT_TRANSLATE_NOOP("ProxmoxBackups", "LZO (fast)")},
                                        {"gzip", QT_TRANSLATE_NOOP("ProxmoxBackups", "GZIP (good)")},
                                        {"zstd", QT_TRANSLATE_NOOP("ProxmoxBackups", "ZSTD (fast and good)")}}),
                                 QStringLiteral("zstd"));
    QLineEdit* notes = line(QStringLiteral("{{guestname}}"));
    w.add(Window::Left, tr("Storage:"), storage);
    w.add(Window::Left, tr("Mode:"), mode, tr("Snapshot: while it runs; Suspend: paused for a moment; Stop: shut down for the backup, then started again"));
    w.add(Window::Right, tr("Protected:"), isProtected, tr("Not removed by pruning, nor by hand until it's changed"));
    w.add(Window::Right, tr("Compression:"), compress, tr("Proxmox Backup Server storages compress on their own"));
    w.add(Window::Wide, tr("Notes:"), notes, tr("Variables: {{cluster}}, {{guestname}}, {{node}}, {{vmid}}"));
    auto pbsOnly = [this, storage, compress] {
        bool isPbs = false;
        for (const proxmox::Storage& s : storages_)
            if (s.name == picked(storage)) isPbs = s.type == QLatin1String("pbs");
        compress->setEnabled(!isPbs);
    };
    connect(storage, &QComboBox::currentIndexChanged, &w, pbsOnly);
    pbsOnly();
    if (!w.run()) return;
    QUrlQuery form;
    form.addQueryItem(QStringLiteral("storage"), picked(storage));
    form.addQueryItem(QStringLiteral("vmid"), QString::number(guest_.vmid));
    form.addQueryItem(QStringLiteral("mode"), picked(mode));
    form.addQueryItem(QStringLiteral("remove"), QStringLiteral("0")); // never prunes older ones, as the web UI's by default
    if (compress->isEnabled()) form.addQueryItem(QStringLiteral("compress"), picked(compress));
    if (isProtected->isChecked()) form.addQueryItem(QStringLiteral("protected"), QStringLiteral("1"));
    if (!notes->text().isEmpty())
        form.addQueryItem(QStringLiteral("notes-template"), QString(notes->text()).replace(QLatin1Char('\\'), QStringLiteral("\\\\")).replace(QLatin1Char('%'), QStringLiteral("%25")));
    run("POST", QStringLiteral("/nodes/%1/vzdump").arg(QString::fromStdString(guest_.node)), form, tr("Backing up… (it goes on if this window is closed)"));
}

void ProxmoxBackups::restore()
{
    const proxmox::Backup* b = selected();
    if (!b) return;
    const QString volid = b->volid, kind = container_ ? tr("CT") : tr("VM");
    Window w(this, tr("Overwrite Restore: %1 %2 (%3)").arg(kind).arg(guest_.vmid).arg(QString::fromStdString(guest_.name)));
    auto* source = new QLabel(volid.section(QLatin1Char(':'), 1));
    source->setTextInteractionFlags(Qt::TextSelectableByMouse);
    Items targets = {{QString(), container_ ? tr("As in the backup") : tr("From backup configuration")}};
    for (const proxmox::Storage& s : targets_) targets << std::pair(s.name, s.name);
    QComboBox* storage = choice(targets, {});
    QCheckBox* unique = check({}, false);
    QCheckBox* start = check({}, false);
    QComboBox* privilege = container_ ? choice(items({{"keep", QT_TRANSLATE_NOOP("ProxmoxBackups", "From Backup")},
                                                     {"1", QT_TRANSLATE_NOOP("ProxmoxBackups", "Unprivileged")},
                                                     {"0", QT_TRANSLATE_NOOP("ProxmoxBackups", "Privileged")}}),
                                              QStringLiteral("keep"))
                                       : nullptr;
    QSpinBox* limit = number(0, 100000, 0, tr("Default"));
    QLineEdit* name = line({}, tr("From backup"));
    QSpinBox* memory = number(0, 4 << 20, 0, tr("From backup"));
    QSpinBox* cores = number(0, 8192, 0, tr("From backup"));
    QSpinBox* sockets = container_ ? nullptr : number(0, 4, 0, tr("From backup"));
    w.add(Window::Left, tr("Source:"), source);
    w.add(Window::Left, tr("Storage:"), storage, tr("Where its disks go"));
    w.add(Window::Right, tr("Unique:"), unique, tr("New MAC addresses and other unique IDs, as for a copy"));
    w.add(Window::Right, tr("Start after restore:"), start);
    if (privilege) w.add(Window::Left, tr("Privilege Level:"), privilege);
    w.add(Window::Left, tr("Bandwidth Limit (MiB/s):"), limit, tr("Default: the target storage's restore limit"), true);
    w.add(Window::Left, container_ ? tr("Hostname:") : tr("Name:"), name, tr("Override Settings"), true);
    w.add(Window::Left, tr("Memory (MiB):"), memory, {}, true);
    w.add(Window::Right, tr("Cores:"), cores, {}, true);
    if (sockets) w.add(Window::Right, tr("Sockets:"), sockets, {}, true);
    if (!w.run()) return;
    const QString what = container_ ? tr("Restore CT %1. This will permanently erase current CT data. Mount point volumes are also erased.").arg(guest_.vmid)
                                    : tr("Restore VM %1. This will permanently erase current VM data.").arg(guest_.vmid);
    if (!prompts::confirm(this, tr("Confirm"), what, tr("&Restore"), QStyle::SP_MessageBoxWarning)) return;
    QUrlQuery form;
    form.addQueryItem(QStringLiteral("vmid"), QString::number(guest_.vmid));
    form.addQueryItem(QStringLiteral("force"), QStringLiteral("1"));
    form.addQueryItem(container_ ? QStringLiteral("ostemplate") : QStringLiteral("archive"), volid);
    if (container_) form.addQueryItem(QStringLiteral("restore"), QStringLiteral("1"));
    if (!picked(storage).isEmpty()) form.addQueryItem(QStringLiteral("storage"), picked(storage));
    if (unique->isChecked()) form.addQueryItem(QStringLiteral("unique"), QStringLiteral("1"));
    if (start->isChecked()) form.addQueryItem(QStringLiteral("start"), QStringLiteral("1"));
    if (privilege && picked(privilege) != QLatin1String("keep")) form.addQueryItem(QStringLiteral("unprivileged"), picked(privilege));
    if (limit->value()) form.addQueryItem(QStringLiteral("bwlimit"), QString::number(limit->value() * 1024)); // KiB/s
    if (!name->text().isEmpty()) form.addQueryItem(container_ ? QStringLiteral("hostname") : QStringLiteral("name"), name->text());
    if (memory->value()) form.addQueryItem(QStringLiteral("memory"), QString::number(memory->value()));
    if (cores->value()) form.addQueryItem(QStringLiteral("cores"), QString::number(cores->value()));
    if (sockets && sockets->value()) form.addQueryItem(QStringLiteral("sockets"), QString::number(sockets->value()));
    run("POST", QStringLiteral("/nodes/%1/%2").arg(QString::fromStdString(guest_.node), QString::fromStdString(guest_.type)), form, tr("Restoring…"));
}

void ProxmoxBackups::showConfig()
{
    const proxmox::Backup* b = selected();
    if (!b || !client_) return;
    const QPointer<ProxmoxBackups> self = this;
    const QString path = QStringLiteral("/nodes/%1/vzdump/extractconfig?volume=%2")
                             .arg(QString::fromStdString(guest_.node), QString::fromLatin1(QUrl::toPercentEncoding(b->volid)));
    client_->call("GET", path, {}, [self, name = b->volid.section(QLatin1Char('/'), -1)](const QByteArray& body) {
        if (!self) return;
        auto* d = new QDialog(self);
        d->setAttribute(Qt::WA_DeleteOnClose);
        d->setWindowTitle(tr("Configuration of %1").arg(name));
        auto* text = new QPlainTextEdit(QJsonDocument::fromJson(body).object().value(QLatin1String("data")).toString());
        text->setReadOnly(true);
        text->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
        connect(buttons, &QDialogButtonBox::rejected, d, &QDialog::reject);
        auto* layout = new QVBoxLayout(d);
        layout->addWidget(text);
        layout->addWidget(buttons);
        d->resize(680, 480);
        d->open();
    }, [self](const QString& error) {
        if (self) QMessageBox::warning(self, self->window()->windowTitle(), error);
    });
}

void ProxmoxBackups::editNotes()
{
    const proxmox::Backup* b = selected();
    if (!b) return;
    Window w(this, tr("Edit: Notes"));
    QLineEdit* notes = line(b->notes);
    notes->setMinimumWidth(360);
    w.add(Window::Wide, tr("Notes:"), notes);
    if (!w.run() || !changed(notes)) return;
    QUrlQuery form;
    form.addQueryItem(QStringLiteral("notes"), QString(notes->text()).replace(QLatin1Char('%'), QStringLiteral("%25")));
    run("PUT", contentPath(*b), form, tr("Saving…"));
}

void ProxmoxBackups::toggleProtection()
{
    const proxmox::Backup* b = selected();
    if (!b) return;
    QUrlQuery form;
    form.addQueryItem(QStringLiteral("protected"), b->isProtected ? QStringLiteral("0") : QStringLiteral("1"));
    run("PUT", contentPath(*b), form, tr("Saving…"));
}

void ProxmoxBackups::remove()
{
    const proxmox::Backup* b = selected();
    if (!b || b->isProtected) return;
    if (!prompts::confirm(this, tr("Remove"), tr("Are you sure you want to remove entry '%1'? This will permanently erase all data.").arg(b->volid),
                          tr("&Remove"), QStyle::SP_MessageBoxWarning))
        return;
    run("DELETE", contentPath(*b), {}, tr("Removing…"));
}
