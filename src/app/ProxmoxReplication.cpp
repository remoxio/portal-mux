#include "app/ProxmoxReplication.h"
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
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QTreeWidget>
#include <QUrlQuery>
#include <QVBoxLayout>

using namespace proxmox::form;

static QString text(const QJsonObject& o, const char* key)
{
    const QJsonValue v = o.value(QLatin1String(key));
    return v.isString() ? v.toString() : v.isDouble() ? QString::number(v.toDouble()) : QString();
}

static QString when(const QJsonObject& o, const char* key)
{
    const qint64 secs = o.value(QLatin1String(key)).toInteger();
    return secs ? QDateTime::fromSecsSinceEpoch(secs).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")) : QStringLiteral("-");
}

ProxmoxReplication::ProxmoxReplication(ProxmoxClient* client, proxmox::Guest guest, QWidget* parent)
    : QWidget(parent), client_(client), guest_(std::move(guest))
{
    auto* bar = new QHBoxLayout;
    auto button = [this, bar](const QString& label, auto run) {
        auto* b = new QPushButton(label);
        b->setAutoDefault(false);
        connect(b, &QPushButton::clicked, this, run);
        bar->addWidget(b);
        return b;
    };
    add_ = button(tr("&Add"), [this] { edit(true); });
    edit_ = button(tr("&Edit"), [this] { edit(false); });
    remove_ = button(tr("Re&move"), [this] { remove(); });
    log_ = button(tr("&Log"), [this] { showLog(); });
    now_ = button(tr("&Schedule now"), [this] { scheduleNow(); });
    bar->addStretch();

    list_ = new QTreeWidget;
    list_->setHeaderLabels({tr("Enabled"), tr("ID"), tr("Target"), tr("Status"), tr("Last Sync"), tr("Duration"), tr("Next Sync"), tr("Schedule"),
                            tr("Rate limit"), tr("Comment")});
    list_->setRootIsDecorated(false);
    list_->setUniformRowHeights(true);
    list_->setAllColumnsShowFocus(true);
    connect(list_, &QTreeWidget::itemSelectionChanged, this, &ProxmoxReplication::updateButtons);
    connect(list_, &QTreeWidget::itemActivated, this, [this] { edit(false); });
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

void ProxmoxReplication::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    load();
}

QStringList ProxmoxReplication::targets() const
{
    QStringList out;
    if (client_)
        for (const proxmox::Node& n : client_->resources().nodes)
            if (n.online && n.name != guest_.node) out << QString::fromStdString(n.name);
    return out;
}

std::optional<QJsonObject> ProxmoxReplication::selected() const
{
    const int i = list_->indexOfTopLevelItem(list_->currentItem());
    return i >= 0 && i < int(jobs_.size()) ? std::optional(jobs_[size_t(i)]) : std::nullopt;
}

void ProxmoxReplication::updateButtons()
{
    const bool one = selected().has_value();
    add_->setEnabled(!targets().isEmpty());
    add_->setToolTip(targets().isEmpty() ? tr("There is no other online node to replicate to") : QString());
    for (QPushButton* b : {edit_, remove_, log_, now_}) b->setEnabled(one);
}

void ProxmoxReplication::load()
{
    if (!client_) return;
    const QPointer<ProxmoxReplication> self = this;
    const QString path = QStringLiteral("/nodes/%1/replication?guest=%2").arg(QString::fromStdString(guest_.node)).arg(guest_.vmid);
    client_->call("GET", path, {}, [self](const QByteArray& body) {
        if (!self) return;
        const QString was = self->selected() ? text(*self->selected(), "id") : QString();
        self->jobs_.clear();
        self->list_->clear();
        for (const QJsonValue& v : QJsonDocument::fromJson(body).object().value(QLatin1String("data")).toArray()) {
            const QJsonObject j = v.toObject();
            self->jobs_.push_back(j);
            const QString error = text(j, "error");
            const QString status = j.value(QLatin1String("pid")).toInteger() ? tr("syncing") : !error.isEmpty() ? error : tr("OK");
            const QString rate = text(j, "rate");
            auto* row = new QTreeWidgetItem(self->list_, {text(j, "disable").toInt() ? tr("No") : tr("Yes"), text(j, "id"), text(j, "target"),
                                                          status, when(j, "last_sync"),
                                                          text(j, "duration").isEmpty() ? QString() : tr("%1 s").arg(text(j, "duration").toDouble(), 0, 'f', 1),
                                                          when(j, "next_sync"),
                                                          text(j, "schedule").isEmpty() ? QStringLiteral("*/15") : text(j, "schedule"),
                                                          rate.isEmpty() ? tr("unlimited") : tr("%1 MB/s").arg(rate), text(j, "comment")});
            if (!error.isEmpty()) row->setForeground(3, QColor(0xd9, 0x3f, 0x3f));
            row->setToolTip(3, error);
            if (text(j, "id") == was) self->list_->setCurrentItem(row);
        }
        for (int c = 0; c < 9; ++c) self->list_->resizeColumnToContents(c);
        const bool none = self->jobs_.empty();
        self->note_->setText(none ? (self->targets().isEmpty() ? tr("No replication jobs. Replication needs another node in the cluster, and storage that "
                                                                    "can replicate (ZFS).")
                                                                 : tr("No replication jobs."))
                                  : QString());
        self->note_->setVisible(none);
        self->updateButtons();
    }, [self](const QString& error) {
        if (!self) return;
        self->note_->setText(error);
        self->note_->show();
    });
}

void ProxmoxReplication::send(const QByteArray& method, const QString& path, const QUrlQuery& form)
{
    if (!client_) return;
    const QPointer<ProxmoxReplication> self = this;
    client_->call(method, path, proxmox::formBody(form), [self](const QByteArray&) {
        if (self) self->load();
    }, [self](const QString& error) {
        if (!self) return;
        QMessageBox::warning(self, self->window()->windowTitle(), error);
        self->load();
    });
}

void ProxmoxReplication::edit(bool create)
{
    const std::optional<QJsonObject> job = create ? std::nullopt : selected();
    if (!create && !job) return;
    const QJsonObject j = job.value_or(QJsonObject());
    Window w(this, create ? tr("Create: Replication Job") : tr("Edit: Replication Job"));
    Items nodes;
    for (const QString& n : targets()) nodes << std::pair(n, n);
    if (!create && !targets().contains(text(j, "target"))) nodes << std::pair(text(j, "target"), text(j, "target"));
    QComboBox* target = choice(nodes, create ? (nodes.isEmpty() ? QString() : nodes.first().first) : text(j, "target"));
    target->setEnabled(create); // as the web UI's: a job keeps its target
    QComboBox* schedule = choice(items({{"*/15", QT_TRANSLATE_NOOP("ProxmoxReplication", "Every 15 minutes")},
                                        {"*/30", QT_TRANSLATE_NOOP("ProxmoxReplication", "Every 30 minutes")},
                                        {"*/2:00", QT_TRANSLATE_NOOP("ProxmoxReplication", "Every two hours")},
                                        {"21:00", QT_TRANSLATE_NOOP("ProxmoxReplication", "Every day 21:00")},
                                        {"mon..fri 22:30", QT_TRANSLATE_NOOP("ProxmoxReplication", "Monday to Friday 22:30")}}),
                                 text(j, "schedule").isEmpty() ? QStringLiteral("*/15") : text(j, "schedule"), true);
    QSpinBox* rate = number(0, 1000000, int(text(j, "rate").toDouble()), tr("unlimited"));
    rate->setSuffix(tr(" MB/s"));
    QLineEdit* comment = line(text(j, "comment"));
    QCheckBox* enabled = check({}, !text(j, "disable").toInt());
    w.add(Window::Left, guest_.type == "lxc" ? tr("CT:") : tr("VM:"), new QLabel(QString::number(guest_.vmid)));
    w.add(Window::Left, tr("Target:"), target);
    w.add(Window::Left, tr("Schedule:"), schedule, tr("A calendar event, as */15, 21:00 or mon..fri 22:30"));
    w.add(Window::Right, tr("Rate limit:"), rate);
    w.add(Window::Right, tr("Enabled:"), enabled);
    w.add(Window::Wide, tr("Comment:"), comment);
    if (!w.run()) return;

    QUrlQuery form;
    QStringList cleared;
    auto put = [&](const char* key, const QString& value, bool always) {
        if (!value.isEmpty()) form.addQueryItem(QLatin1String(key), QString(value).replace(QLatin1Char('%'), QStringLiteral("%25")));
        else if (always) cleared << QLatin1String(key);
    };
    put("schedule", picked(schedule) == QLatin1String("*/15") && create ? QString() : picked(schedule), !create);
    put("rate", rate->value() ? QString::number(rate->value()) : QString(), !create);
    put("comment", comment->text(), !create);
    if (!enabled->isChecked()) form.addQueryItem(QStringLiteral("disable"), QStringLiteral("1"));
    else if (!create) cleared << QStringLiteral("disable");
    if (create) {
        auto taken = [this](int n) {
            return std::any_of(jobs_.begin(), jobs_.end(), [&](const QJsonObject& o) { return text(o, "id") == QStringLiteral("%1-%2").arg(guest_.vmid).arg(n); });
        };
        int jobnum = 0; // the first free "<vmid>-<n>"
        while (taken(jobnum)) ++jobnum;
        form.addQueryItem(QStringLiteral("id"), QStringLiteral("%1-%2").arg(guest_.vmid).arg(jobnum));
        form.addQueryItem(QStringLiteral("type"), QStringLiteral("local"));
        form.addQueryItem(QStringLiteral("target"), picked(target));
        return send("POST", QStringLiteral("/cluster/replication"), form);
    }
    if (!cleared.isEmpty()) form.addQueryItem(QStringLiteral("delete"), cleared.join(QLatin1Char(',')));
    send("PUT", QStringLiteral("/cluster/replication/") + text(j, "id"), form);
}

void ProxmoxReplication::remove()
{
    const std::optional<QJsonObject> j = selected();
    if (!j) return;
    const QString id = text(*j, "id");
    if (!prompts::confirm(this, tr("Remove"), tr("Are you sure you want to remove entry '%1'?").arg(id), tr("&Remove"), QStyle::SP_MessageBoxWarning)) return;
    send("DELETE", QStringLiteral("/cluster/replication/") + id, {});
}

void ProxmoxReplication::scheduleNow()
{
    if (const std::optional<QJsonObject> j = selected())
        send("POST", QStringLiteral("/nodes/%1/replication/%2/schedule_now").arg(QString::fromStdString(guest_.node), text(*j, "id")), {});
}

void ProxmoxReplication::showLog()
{
    const std::optional<QJsonObject> j = selected();
    if (!j || !client_) return;
    const QPointer<ProxmoxReplication> self = this;
    const QString id = text(*j, "id");
    client_->call("GET", QStringLiteral("/nodes/%1/replication/%2/log").arg(QString::fromStdString(guest_.node), id), {}, [self, id](const QByteArray& body) {
        if (!self) return;
        QStringList lines;
        for (const QJsonValue& v : QJsonDocument::fromJson(body).object().value(QLatin1String("data")).toArray())
            lines << v.toObject().value(QLatin1String("t")).toString();
        auto* d = new QDialog(self);
        d->setAttribute(Qt::WA_DeleteOnClose);
        d->setWindowTitle(tr("Replication Log: %1").arg(id));
        auto* log = new QPlainTextEdit(lines.isEmpty() ? tr("No log yet.") : lines.join(QLatin1Char('\n')));
        log->setReadOnly(true);
        log->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
        connect(buttons, &QDialogButtonBox::rejected, d, &QDialog::reject);
        auto* layout = new QVBoxLayout(d);
        layout->addWidget(log);
        layout->addWidget(buttons);
        d->resize(700, 420);
        d->open();
    }, [self](const QString& error) {
        if (self) QMessageBox::warning(self, self->window()->windowTitle(), error);
    });
}
