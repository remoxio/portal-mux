#include "app/KvmSnapshots.h"
#include "app/LibvirtVms.h"
#include "app/Prompts.h"
#include "app/ProxmoxForm.h"

#include <QCheckBox>
#include <QDateTime>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpressionValidator>
#include <QTreeWidget>
#include <QVBoxLayout>

using namespace proxmox::form;

KvmSnapshots::KvmSnapshots(LibvirtVms* host, std::string uuid, QWidget* parent) : QWidget(parent), host_(host), uuid_(std::move(uuid))
{
    auto* bar = new QHBoxLayout;
    auto button = [this, bar](const QString& text, void (KvmSnapshots::*run)()) {
        auto* b = new QPushButton(text);
        b->setAutoDefault(false);
        connect(b, &QPushButton::clicked, this, run);
        bar->addWidget(b);
        return b;
    };
    take_ = button(tr("&Take Snapshot"), &KvmSnapshots::take);
    rollback_ = button(tr("&Rollback"), &KvmSnapshots::rollback);
    edit_ = button(tr("&Edit"), &KvmSnapshots::edit);
    remove_ = button(tr("Re&move"), &KvmSnapshots::remove);
    bar->addStretch();

    list_ = new QTreeWidget;
    list_->setHeaderLabels({tr("Name"), tr("RAM"), tr("Date/Status"), tr("Description")});
    list_->setRootIsDecorated(false);
    list_->setUniformRowHeights(true);
    list_->setAllColumnsShowFocus(true);
    connect(list_, &QTreeWidget::itemSelectionChanged, this, &KvmSnapshots::updateButtons);
    connect(list_, &QTreeWidget::itemActivated, this, &KvmSnapshots::edit);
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

void KvmSnapshots::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    if (!working_) load(); // taken elsewhere meanwhile, too
}

bool KvmSnapshots::running() const
{
    if (!host_) return false;
    for (const LibvirtVms::Vm& vm : host_->vms())
        if (vm.uuid == uuid_) return vm.state == LibvirtVms::State::Running || vm.state == LibvirtVms::State::Paused;
    return false;
}

void KvmSnapshots::load()
{
    if (!host_) return;
    const QString was = selected() ? selected()->name : QString();
    QString error;
    snapshots_ = host_->snapshots(uuid_, error);
    list_->clear();
    for (const VmSnapshot& s : snapshots_) {
        auto* row = new QTreeWidgetItem(list_, {s.name, s.memory ? tr("Yes") : QString(), QLocale().toString(s.created, QStringLiteral("yyyy-MM-dd HH:mm:ss")),
                                                s.description.section(QLatin1Char('\n'), 0, 0)});
        row->setToolTip(3, s.description);
        if (s.current) {
            QFont bold = row->font(0);
            bold.setBold(true);
            for (int c = 0; c < 4; ++c) row->setFont(c, bold);
            row->setToolTip(0, tr("The current one: it changed from this snapshot last"));
        }
        if (s.name == was) list_->setCurrentItem(row);
    }
    for (int c = 0; c < 3; ++c) list_->resizeColumnToContents(c);
    note_->setText(!error.isEmpty() ? error : snapshots_.empty() ? tr("No snapshots yet.") : QString());
    note_->setVisible(!note_->text().isEmpty());
    updateButtons();
}

void KvmSnapshots::updateButtons()
{
    const bool ready = !working_ && host_ && !host_->readOnly();
    take_->setEnabled(ready);
    for (QPushButton* b : {rollback_, edit_, remove_}) b->setEnabled(ready && selected());
}

const VmSnapshot* KvmSnapshots::selected() const
{
    const int i = list_->indexOfTopLevelItem(list_->currentItem());
    return i >= 0 && i < int(snapshots_.size()) ? &snapshots_[size_t(i)] : nullptr;
}

void KvmSnapshots::run(SnapshotOp op, const VmSnapshot& snapshot, const QString& doing)
{
    if (!host_) return;
    working_ = true;
    note_->setText(doing);
    note_->show();
    updateButtons();
    const QPointer<KvmSnapshots> self = this;
    host_->snapshot(uuid_, op, snapshot, [self](const QString& error) {
        if (!self) return;
        self->working_ = false;
        if (!error.isEmpty()) QMessageBox::warning(self, self->window()->windowTitle(), error);
        self->load();
    });
}

void KvmSnapshots::take()
{
    Window w(this, tr("Take Snapshot"));
    QLineEdit* name = line(QDateTime::currentDateTime().toString(QStringLiteral("'snapshot-'yyyyMMdd-HHmm")));
    name->setValidator(new QRegularExpressionValidator(QRegularExpression(QStringLiteral("[A-Za-z][A-Za-z0-9_-]{0,39}")), name)); // libvirt puts it in a QEMU job id

    const bool live = running();
    QCheckBox* ram = check({}, live);
    ram->setEnabled(false); // libvirt takes it with a running VM's memory, without one when it's off
    auto* description = new QPlainTextEdit;
    description->setTabChangesFocus(true);
    w.add(Window::Left, tr("Name:"), name, tr("A letter, then letters, digits, - or _"));
    w.add(Window::Right, tr("Include RAM:"), ram, tr("While it runs: rolling back resumes it where it was; it pauses meanwhile"));
    w.add(Window::Wide, tr("Description:"), description);
    if (!w.run() || name->text().trimmed().isEmpty()) return;
    VmSnapshot s;
    s.name = name->text().trimmed();
    s.description = description->toPlainText();
    run(SnapshotOp::Take, s, tr("Taking \"%1\"…").arg(s.name));
}

void KvmSnapshots::rollback()
{
    const VmSnapshot* s = selected();
    if (!s) return;
    const VmSnapshot copy = *s;
    if (!prompts::confirm(this, tr("Rollback"), tr("Are you sure you want to rollback to snapshot '%1'? This will permanently erase its current state.").arg(copy.name),
                          tr("&Rollback"), QStyle::SP_MessageBoxWarning))
        return;
    run(SnapshotOp::Revert, copy, tr("Rolling back to \"%1\"…").arg(copy.name));
}

void KvmSnapshots::edit()
{
    const VmSnapshot* s = selected();
    if (!s) return;
    VmSnapshot copy = *s;
    Window w(this, tr("Edit: Snapshot"));
    auto* description = new QPlainTextEdit(copy.description);
    description->setTabChangesFocus(true);
    w.add(Window::Left, tr("Name:"), new QLabel(copy.name));
    w.add(Window::Right, tr("Date:"), new QLabel(QLocale().toString(copy.created, QStringLiteral("yyyy-MM-dd HH:mm:ss"))));
    w.add(Window::Wide, tr("Description:"), description);
    if (!w.run() || description->toPlainText() == copy.description) return;
    copy.description = description->toPlainText();
    run(SnapshotOp::Edit, copy, tr("Saving…"));
}

void KvmSnapshots::remove()
{
    const VmSnapshot* s = selected();
    if (!s) return;
    const VmSnapshot copy = *s;
    if (!prompts::confirm(this, tr("Remove"), tr("Are you sure you want to remove entry '%1'?").arg(copy.name), tr("&Remove"), QStyle::SP_MessageBoxWarning)) return;
    run(SnapshotOp::Delete, copy, tr("Removing \"%1\"…").arg(copy.name));
}
