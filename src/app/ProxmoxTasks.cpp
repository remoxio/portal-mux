#include "app/ProxmoxTasks.h"
#include "app/ProxmoxClient.h"

#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QHash>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLocale>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QTabWidget>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>

static QJsonValue dataOf(const QByteArray& body) { return QJsonDocument::fromJson(body).object().value(QLatin1String("data")); }

static QString when(qint64 secs) { return secs ? QDateTime::fromSecsSinceEpoch(secs).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")) : QString(); }

QString ProxmoxTasks::describe(const QString& type, const QString& id, bool container)
{
    static const QHash<QString, const char*> names = {
        {"qmstart", QT_TR_NOOP("Start")},           {"qmstop", QT_TR_NOOP("Stop")},
        {"qmshutdown", QT_TR_NOOP("Shutdown")},     {"qmreboot", QT_TR_NOOP("Reboot")},
        {"qmreset", QT_TR_NOOP("Reset")},           {"qmpause", QT_TR_NOOP("Pause")},
        {"qmsuspend", QT_TR_NOOP("Hibernate")},     {"qmresume", QT_TR_NOOP("Resume")},
        {"qmsnapshot", QT_TR_NOOP("Snapshot")},     {"qmrollback", QT_TR_NOOP("Rollback")},
        {"qmdelsnapshot", QT_TR_NOOP("Delete Snapshot")}, {"qmclone", QT_TR_NOOP("Clone")},
        {"qmconfig", QT_TR_NOOP("Configure")},      {"qmcreate", QT_TR_NOOP("Create")},
        {"qmdestroy", QT_TR_NOOP("Destroy")},       {"qmigrate", QT_TR_NOOP("Migrate")},
        {"qmmove", QT_TR_NOOP("Move disk")},        {"qmtemplate", QT_TR_NOOP("Convert to template")},
        {"qmrestore", QT_TR_NOOP("Restore")},       {"vzstart", QT_TR_NOOP("Start")},
        {"vzstop", QT_TR_NOOP("Stop")},             {"vzshutdown", QT_TR_NOOP("Shutdown")},
        {"vzreboot", QT_TR_NOOP("Reboot")},         {"vzsuspend", QT_TR_NOOP("Suspend")},
        {"vzresume", QT_TR_NOOP("Resume")},         {"vzcreate", QT_TR_NOOP("Create")},
        {"vzdestroy", QT_TR_NOOP("Destroy")},       {"vzmigrate", QT_TR_NOOP("Migrate")},
        {"vztemplate", QT_TR_NOOP("Convert to template")}, {"vzsnapshot", QT_TR_NOOP("Snapshot")},
        {"vzrollback", QT_TR_NOOP("Rollback")},     {"vzdelsnapshot", QT_TR_NOOP("Delete Snapshot")},
        {"vzrestore", QT_TR_NOOP("Restore")},       {"vzmount", QT_TR_NOOP("Mount")},
        {"vzumount", QT_TR_NOOP("Unmount")},        {"vzdump", QT_TR_NOOP("Backup")},
        {"vncproxy", QT_TR_NOOP("Console")},        {"spiceproxy", QT_TR_NOOP("Console (Spice)")},
        {"vncshell", QT_TR_NOOP("Shell")},          {"resize", QT_TR_NOOP("Resize")},
        {"move_volume", QT_TR_NOOP("Move Volume")}, {"imgcopy", QT_TR_NOOP("Copy data")},
    };
    const auto it = names.find(type);
    const QString what = it == names.end() ? type : tr(it.value());
    return id.isEmpty() ? what : QStringLiteral("%1 %2 - %3").arg(container ? tr("CT") : tr("VM"), id, what);
}

ProxmoxTasks::ProxmoxTasks(ProxmoxClient* client, proxmox::Guest guest, QWidget* parent)
    : QWidget(parent), client_(client), guest_(std::move(guest))
{
    view_ = new QPushButton(tr("&View"));
    view_->setAutoDefault(false);
    connect(view_, &QPushButton::clicked, this, &ProxmoxTasks::view);
    auto* bar = new QHBoxLayout;
    bar->addWidget(view_);
    bar->addStretch();

    list_ = new QTreeWidget;
    list_->setHeaderLabels({tr("Start Time"), tr("End Time"), tr("Node"), tr("User name"), tr("Description"), tr("Status")});
    list_->setRootIsDecorated(false);
    list_->setUniformRowHeights(true);
    list_->setAllColumnsShowFocus(true);
    list_->header()->setStretchLastSection(true);
    connect(list_, &QTreeWidget::itemSelectionChanged, this, [this] { view_->setEnabled(list_->currentItem()); });
    connect(list_, &QTreeWidget::itemActivated, this, &ProxmoxTasks::view);
    note_ = new QLabel;
    note_->setWordWrap(true);
    note_->hide();
    view_->setEnabled(false);

    timer_ = new QTimer(this); // as the web UI's, it follows new tasks
    timer_->setInterval(5000);
    connect(timer_, &QTimer::timeout, this, &ProxmoxTasks::load);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addLayout(bar);
    layout->addWidget(list_, 1);
    layout->addWidget(note_);
}

void ProxmoxTasks::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    load();
    timer_->start();
}

void ProxmoxTasks::hideEvent(QHideEvent* event)
{
    QWidget::hideEvent(event);
    timer_->stop();
}

void ProxmoxTasks::load()
{
    if (!client_) return;
    const QPointer<ProxmoxTasks> self = this;
    const QString node = QString::fromStdString(guest_.node);
    const QString path = node.isEmpty()            ? QStringLiteral("/cluster/tasks") // the datacenter's
                         : guest_.type.empty() ? QStringLiteral("/nodes/%1/tasks?limit=500").arg(node)
                                               : QStringLiteral("/nodes/%1/tasks?vmid=%2&limit=500").arg(node).arg(guest_.vmid);
    client_->call("GET", path, {}, [self](const QByteArray& body) {
        if (!self) return;
        const QString was = self->list_->currentItem() ? self->list_->currentItem()->data(0, Qt::UserRole).toString() : QString();
        self->list_->clear();
        for (const QJsonValue& v : dataOf(body).toArray()) {
            const QJsonObject t = v.toObject();
            const QString type = t.value(QLatin1String("type")).toString();
            const bool container = self->guest_.type == "lxc" || (type.startsWith(QLatin1String("vz")) && type != QLatin1String("vzdump")); // vzdump: both kinds
            const QString status = t.value(QLatin1String("status")).toString();
            const qint64 end = t.value(QLatin1String("endtime")).toInteger();
            auto* row = new QTreeWidgetItem(self->list_, {when(t.value(QLatin1String("starttime")).toInteger()), when(end),
                                                          t.value(QLatin1String("node")).toString(), t.value(QLatin1String("user")).toString(),
                                                          describe(t.value(QLatin1String("type")).toString(), t.value(QLatin1String("id")).toString(), container),
                                                          end ? status : tr("running")});
            row->setData(0, Qt::UserRole, t.value(QLatin1String("upid")).toString());
            row->setData(0, Qt::UserRole + 1, t.value(QLatin1String("node")).toString());
            if (end && status != QLatin1String("OK") && !status.startsWith(QLatin1String("WARNINGS"))) row->setForeground(5, QColor(0xd9, 0x3f, 0x3f));
            if (row->data(0, Qt::UserRole).toString() == was) self->list_->setCurrentItem(row);
        }
        for (int c = 0; c < 5; ++c) self->list_->resizeColumnToContents(c);
        self->note_->setText(self->list_->topLevelItemCount() ? QString() : self->guest_.type.empty() ? tr("No tasks.") : tr("No tasks of it on %1.").arg(QString::fromStdString(self->guest_.node)));
        self->note_->setVisible(!self->list_->topLevelItemCount());
    }, [self](const QString& error) {
        if (!self) return;
        self->note_->setText(error);
        self->note_->show();
    });
}

void ProxmoxTasks::view()
{
    const QTreeWidgetItem* row = list_->currentItem();
    if (!row || !client_) return;
    showTask(client_, row->data(0, Qt::UserRole + 1).toString(), row->data(0, Qt::UserRole).toString(), row->text(4), this);
}

void showTask(ProxmoxClient* client, const QString& node, const QString& upid, const QString& title, QWidget* parent)
{
    auto* d = new QDialog(parent);
    d->setAttribute(Qt::WA_DeleteOnClose);
    d->setWindowTitle(ProxmoxTasks::tr("Task viewer: %1").arg(title));
    auto* output = new QPlainTextEdit;
    output->setReadOnly(true);
    output->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    auto* status = new QTreeWidget;
    status->setHeaderLabels({ProxmoxTasks::tr("Name"), ProxmoxTasks::tr("Value")});
    status->setRootIsDecorated(false);
    auto* tabs = new QTabWidget;
    tabs->addTab(output, ProxmoxTasks::tr("Output"));
    tabs->addTab(status, ProxmoxTasks::tr("Status"));
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    QPushButton* stop = buttons->addButton(ProxmoxTasks::tr("&Stop"), QDialogButtonBox::ActionRole);
    stop->setAutoDefault(false);
    stop->setEnabled(false);
    QObject::connect(buttons, &QDialogButtonBox::rejected, d, &QDialog::reject);
    auto* layout = new QVBoxLayout(d);
    layout->addWidget(tabs);
    layout->addWidget(buttons);
    d->resize(760, 480);

    const QPointer<ProxmoxClient> c = client;
    const QPointer<QDialog> self = d;
    const QString at = QStringLiteral("/nodes/%1/tasks/%2").arg(node, upid);
    QObject::connect(stop, &QPushButton::clicked, d, [c, self, at, stop] {
        if (!c) return;
        stop->setEnabled(false);
        c->call("DELETE", at, {}, [](const QByteArray&) {}, [self](const QString& error) {
            if (self) QMessageBox::warning(self, self->windowTitle(), error);
        });
    });
    auto* timer = new QTimer(d);
    timer->setInterval(1000);
    auto poll = [c, self, at, output, status, stop, timer] {
        if (!c) return;
        c->call("GET", at + QStringLiteral("/status"), {}, [self, output, status, stop, timer](const QByteArray& body) {
            if (!self) return;
            const QJsonObject s = dataOf(body).toObject();
            const bool running = s.value(QLatin1String("status")).toString() == QLatin1String("running");
            stop->setEnabled(running);
            if (!running) timer->stop();
            status->clear();
            const std::pair<const char*, QString> rows[] = {
                {QT_TRANSLATE_NOOP("ProxmoxTasks", "Status"), s.value(QLatin1String("status")).toString()},
                {QT_TRANSLATE_NOOP("ProxmoxTasks", "Task type"), s.value(QLatin1String("type")).toString()},
                {QT_TRANSLATE_NOOP("ProxmoxTasks", "User name"), s.value(QLatin1String("user")).toString()},
                {QT_TRANSLATE_NOOP("ProxmoxTasks", "Node"), s.value(QLatin1String("node")).toString()},
                {QT_TRANSLATE_NOOP("ProxmoxTasks", "Process ID"), QString::number(s.value(QLatin1String("pid")).toInteger())},
                {QT_TRANSLATE_NOOP("ProxmoxTasks", "Start Time"), when(s.value(QLatin1String("starttime")).toInteger())},
                {QT_TRANSLATE_NOOP("ProxmoxTasks", "Exit Status"), s.value(QLatin1String("exitstatus")).toString()},
                {QT_TRANSLATE_NOOP("ProxmoxTasks", "Unique task ID"), s.value(QLatin1String("upid")).toString()}};
            for (const auto& [name, value] : rows)
                if (!value.isEmpty()) new QTreeWidgetItem(status, {ProxmoxTasks::tr(name), value});
            status->resizeColumnToContents(0);
        }, [self, timer](const QString&) {
            if (self) timer->stop(); // a reply after the dialog closed
        });
        c->call("GET", at + QStringLiteral("/log?start=0&limit=50000"), {}, [self, output](const QByteArray& body) {
            if (!self) return;
            QStringList lines;
            for (const QJsonValue& v : dataOf(body).toArray()) lines << v.toObject().value(QLatin1String("t")).toString();
            const QString text = lines.join(QLatin1Char('\n'));
            if (text == output->toPlainText()) return;
            const bool atEnd = output->verticalScrollBar()->value() == output->verticalScrollBar()->maximum();
            output->setPlainText(text);
            if (atEnd) output->verticalScrollBar()->setValue(output->verticalScrollBar()->maximum());
        }, [self, output](const QString& error) {
            if (self) output->setPlainText(error);
        });
    };
    QObject::connect(timer, &QTimer::timeout, d, poll);
    poll();
    timer->start();
    d->open();
}
