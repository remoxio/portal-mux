#include "app/ProxmoxSnapshots.h"
#include "app/Prompts.h"
#include "app/ProxmoxClient.h"
#include "app/ProxmoxForm.h"

#include <QCheckBox>
#include <QDateTime>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpressionValidator>
#include <QTreeWidget>
#include <QUrlQuery>
#include <QVBoxLayout>

using namespace proxmox::form;

ProxmoxSnapshots::ProxmoxSnapshots(ProxmoxClient* client, proxmox::Guest guest, QWidget* parent)
    : QWidget(parent), client_(client), guest_(std::move(guest)), container_(guest_.type == "lxc")
{
    auto* bar = new QHBoxLayout;
    auto button = [this, bar](const QString& text, void (ProxmoxSnapshots::*run)()) {
        auto* b = new QPushButton(text);
        b->setAutoDefault(false);
        connect(b, &QPushButton::clicked, this, run);
        bar->addWidget(b);
        return b;
    };
    take_ = button(tr("&Take Snapshot"), &ProxmoxSnapshots::take);
    rollback_ = button(tr("&Rollback"), &ProxmoxSnapshots::rollback);
    edit_ = button(tr("&Edit"), &ProxmoxSnapshots::edit);
    remove_ = button(tr("Re&move"), &ProxmoxSnapshots::remove);
    bar->addStretch();

    list_ = new QTreeWidget;
    list_->setHeaderLabels({tr("Name"), tr("RAM"), tr("Date/Status"), tr("Description")});
    list_->setRootIsDecorated(false);
    list_->setUniformRowHeights(true);
    list_->setAllColumnsShowFocus(true);
    list_->setColumnHidden(1, container_);
    connect(list_, &QTreeWidget::itemSelectionChanged, this, &ProxmoxSnapshots::updateButtons);
    connect(list_, &QTreeWidget::itemActivated, this, &ProxmoxSnapshots::edit);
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

void ProxmoxSnapshots::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    if (loaded_) return;
    loaded_ = true;
    load();
}

QString ProxmoxSnapshots::path(const QString& tail) const
{
    const QString at = ProxmoxClient::guestPath(guest_, QStringLiteral("snapshot"));
    return tail.isEmpty() ? at : at + QLatin1Char('/') + tail;
}

bool ProxmoxSnapshots::running() const
{
    if (!client_) return false;
    for (const proxmox::Guest& g : client_->resources().guests)
        if (g.key() == guest_.key()) return g.status == "running";
    return false;
}

void ProxmoxSnapshots::load()
{
    if (!client_) return;
    working_ = true;
    note_->setText(tr("Loading…"));
    note_->show();
    updateButtons();
    const QPointer<ProxmoxSnapshots> self = this;
    client_->call("GET", path(), {}, [self](const QByteArray& body) {
        if (!self) return;
        const QString was = self->selected() ? self->selected()->name : QString();
        self->snapshots_ = proxmox::parseSnapshots(body);
        self->list_->clear();
        for (const VmSnapshot& s : self->snapshots_) {
            auto* row = new QTreeWidgetItem(self->list_, {s.name, s.memory ? tr("Yes") : QString(), QLocale().toString(s.created, QStringLiteral("yyyy-MM-dd HH:mm:ss")),
                                                          s.description.section(QLatin1Char('\n'), 0, 0)});
            row->setToolTip(3, s.description);
            if (s.current) {
                QFont bold = row->font(0);
                bold.setBold(true);
                for (int c = 0; c < 4; ++c) row->setFont(c, bold);
                row->setToolTip(0, tr("The current one: it changed from this snapshot last"));
            }
            if (s.name == was) self->list_->setCurrentItem(row);
        }
        for (int c = 0; c < 3; ++c) self->list_->resizeColumnToContents(c);
        self->working_ = false;
        self->note_->setText(self->snapshots_.empty() ? tr("No snapshots yet.") : QString());
        self->note_->setVisible(self->snapshots_.empty());
        self->updateButtons();
    }, [self](const QString& error) {
        if (!self) return;
        self->working_ = false;
        self->note_->setText(error);
        self->updateButtons();
    });
}

void ProxmoxSnapshots::updateButtons()
{
    const bool one = !working_ && selected();
    take_->setEnabled(!working_ && !guest_.isTemplate);
    for (QPushButton* b : {rollback_, edit_, remove_}) b->setEnabled(one);
}

const VmSnapshot* ProxmoxSnapshots::selected() const
{
    const int i = list_->indexOfTopLevelItem(list_->currentItem());
    return i >= 0 && i < int(snapshots_.size()) ? &snapshots_[size_t(i)] : nullptr;
}

void ProxmoxSnapshots::run(const QByteArray& method, const QString& at, const QUrlQuery& form, const QString& doing)
{
    if (!client_) return;
    working_ = true;
    note_->setText(doing);
    note_->show();
    updateButtons();
    const QPointer<ProxmoxSnapshots> self = this;
    auto done = [self](const QString& error) {
        if (!self) return;
        if (!error.isEmpty()) QMessageBox::warning(self, self->window()->windowTitle(), error);
        if (self->client_) self->client_->refresh();
        self->load();
    };
    client_->call(method, at, proxmox::formBody(form), [self, done](const QByteArray& body) {
        if (self && self->client_) self->client_->waitTask(self->guest_.node, body, done);
    }, done);
}

static QString literal(const QString& text) { return QString(text).replace(QLatin1Char('%'), QStringLiteral("%25")); } // not an escape

void ProxmoxSnapshots::take()
{
    Window w(this, tr("Take Snapshot"));
    QLineEdit* name = line(QDateTime::currentDateTime().toString(QStringLiteral("'snapshot-'yyyyMMdd-HHmm")));
    name->setValidator(new QRegularExpressionValidator(QRegularExpression(QStringLiteral("[A-Za-z][A-Za-z0-9_-]{0,39}")), name));
    const bool live = !container_ && running();
    QCheckBox* ram = check({}, live);
    ram->setEnabled(live);
    auto* description = new QPlainTextEdit;
    description->setTabChangesFocus(true);
    w.add(Window::Left, tr("Name:"), name, tr("A letter, then letters, digits, - or _"));
    if (!container_) w.add(Window::Right, tr("Include RAM:"), ram, tr("While it runs: rolling back resumes it where it was; it pauses meanwhile"));
    w.add(Window::Wide, tr("Description:"), description);
    if (!w.run() || name->text().isEmpty()) return;
    QUrlQuery form;
    form.addQueryItem(QStringLiteral("snapname"), name->text());
    if (ram->isChecked()) form.addQueryItem(QStringLiteral("vmstate"), QStringLiteral("1"));
    if (!description->toPlainText().isEmpty()) form.addQueryItem(QStringLiteral("description"), literal(description->toPlainText()));
    run("POST", path(), form, tr("Taking \"%1\"…").arg(name->text()));
}

void ProxmoxSnapshots::rollback()
{
    const VmSnapshot* s = selected();
    if (!s) return;
    const QString name = s->name;
    if (!prompts::confirm(this, tr("Rollback"),
                          tr("Are you sure you want to rollback to snapshot '%1'? This will permanently erase the current state of %2.")
                              .arg(name, QString::fromStdString(guest_.name)),
                          tr("&Rollback"), QStyle::SP_MessageBoxWarning))
        return;
    run("POST", path(name + QStringLiteral("/rollback")), {}, tr("Rolling back to \"%1\"…").arg(name));
}

void ProxmoxSnapshots::edit()
{
    const VmSnapshot* s = selected();
    if (!s) return;
    const QString name = s->name;
    Window w(this, tr("Edit: Snapshot"));
    auto* description = new QPlainTextEdit(s->description);
    description->setTabChangesFocus(true);
    w.add(Window::Left, tr("Name:"), new QLabel(name));
    w.add(Window::Right, tr("Date:"), new QLabel(QLocale().toString(s->created, QStringLiteral("yyyy-MM-dd HH:mm:ss"))));
    w.add(Window::Wide, tr("Description:"), description);
    if (!w.run() || description->toPlainText() == s->description) return;
    QUrlQuery form;
    form.addQueryItem(QStringLiteral("description"), literal(description->toPlainText()));
    run("PUT", path(name + QStringLiteral("/config")), form, tr("Saving…"));
}

void ProxmoxSnapshots::remove()
{
    const VmSnapshot* s = selected();
    if (!s) return;
    const QString name = s->name;
    if (!prompts::confirm(this, tr("Remove"), tr("Are you sure you want to remove entry '%1'?").arg(name), tr("&Remove"), QStyle::SP_MessageBoxWarning)) return;
    run("DELETE", path(name), {}, tr("Removing \"%1\"…").arg(name));
}
