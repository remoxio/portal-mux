#include "app/ProxmoxPermissions.h"
#include "app/Prompts.h"
#include "app/ProxmoxClient.h"
#include "app/ProxmoxForm.h"

#include <QCheckBox>
#include <QComboBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QTreeWidget>
#include <QUrlQuery>
#include <QVBoxLayout>

using namespace proxmox::form;

static QJsonArray listOf(const QByteArray& body) { return QJsonDocument::fromJson(body).object().value(QLatin1String("data")).toArray(); }

static QString field(const QJsonValue& v, const char* key) { return v.toObject().value(QLatin1String(key)).toString(); }

static const char* paramOf(const QString& type) { return type == QLatin1String("group") ? "groups" : type == QLatin1String("token") ? "tokens" : "users"; }

ProxmoxPermissions::ProxmoxPermissions(ProxmoxClient* client, proxmox::Guest guest, QWidget* parent)
    : QWidget(parent), client_(client), guest_(std::move(guest))
{
    auto* add = new QPushButton(tr("&Add"));
    auto* menu = new QMenu(add);
    menu->addAction(tr("Group Permission"), this, [this] { this->add(Kind::Group); });
    menu->addAction(tr("User Permission"), this, [this] { this->add(Kind::User); });
    menu->addAction(tr("API Token Permission"), this, [this] { this->add(Kind::Token); });
    add->setMenu(menu);
    remove_ = new QPushButton(tr("Re&move"));
    connect(remove_, &QPushButton::clicked, this, &ProxmoxPermissions::remove);
    auto* bar = new QHBoxLayout;
    for (QPushButton* b : {add, remove_}) {
        b->setAutoDefault(false);
        bar->addWidget(b);
    }
    bar->addStretch();

    list_ = new QTreeWidget;
    list_->setHeaderLabels({tr("User/Group/API Token"), tr("Role"), tr("Propagate")});
    list_->setRootIsDecorated(false);
    list_->setUniformRowHeights(true);
    list_->setAllColumnsShowFocus(true);
    list_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    list_->header()->setStretchLastSection(false);
    connect(list_, &QTreeWidget::itemSelectionChanged, this, [this] { remove_->setEnabled(list_->currentItem()); });
    note_ = new QLabel;
    note_->setWordWrap(true);
    note_->hide();
    remove_->setEnabled(false);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addLayout(bar);
    layout->addWidget(list_, 1);
    layout->addWidget(note_);
}

void ProxmoxPermissions::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    load();
}

void ProxmoxPermissions::load()
{
    if (!client_) return;
    const QPointer<ProxmoxPermissions> self = this;
    client_->call("GET", QStringLiteral("/access/acl"), {}, [self](const QByteArray& body) {
        if (!self) return;
        self->list_->clear();
        for (const QJsonValue& v : listOf(body)) {
            if (field(v, "path") != self->path()) continue;
            const QString type = field(v, "type"), who = field(v, "ugid");
            auto* row = new QTreeWidgetItem(self->list_, {type == QLatin1String("group") ? tr("@%1").arg(who) : who, field(v, "roleid"),
                                                          v.toObject().value(QLatin1String("propagate")).toInt() ? tr("Yes") : tr("No")});
            row->setData(0, Qt::UserRole, type);
            row->setData(0, Qt::UserRole + 1, who);
            row->setToolTip(0, type == QLatin1String("group") ? tr("Group") : type == QLatin1String("token") ? tr("API Token") : tr("User"));
        }
        self->remove_->setEnabled(self->list_->currentItem());
        self->list_->resizeColumnToContents(1);
        self->list_->resizeColumnToContents(2);
        const bool none = !self->list_->topLevelItemCount();
        self->note_->setText(none ? tr("Nobody has a role on %1 itself; roles given higher up, as on /vms or /, apply too.").arg(self->path()) : QString());
        self->note_->setVisible(none);
    }, [self](const QString& error) {
        if (!self) return;
        self->note_->setText(error);
        self->note_->show();
    });
}

void ProxmoxPermissions::change(const QUrlQuery& form)
{
    if (!client_) return;
    const QPointer<ProxmoxPermissions> self = this;
    client_->call("PUT", QStringLiteral("/access/acl"), proxmox::formBody(form), [self](const QByteArray&) {
        if (self) self->load();
    }, [self](const QString& error) {
        if (!self) return;
        QMessageBox::warning(self, self->window()->windowTitle(), error);
        self->load();
    });
}

void ProxmoxPermissions::add(Kind kind)
{
    if (!client_) return;
    // what can be picked: the server's groups, users or tokens, and its roles
    const QString whoPath = kind == Kind::Group ? QStringLiteral("/access/groups") : kind == Kind::User ? QStringLiteral("/access/users") : QStringLiteral("/access/users?full=1");
    const QPointer<ProxmoxPermissions> self = this;
    client_->call("GET", whoPath, {}, [self, kind](const QByteArray& whoBody) {
        if (!self || !self->client_) return;
        Items who;
        for (const QJsonValue& v : listOf(whoBody)) {
            if (kind == Kind::Group) who << std::pair(field(v, "groupid"), field(v, "groupid"));
            else if (kind == Kind::User) who << std::pair(field(v, "userid"), field(v, "userid"));
            else
                for (const QJsonValue& t : v.toObject().value(QLatin1String("tokens")).toArray()) {
                    const QString id = field(v, "userid") + QLatin1Char('!') + field(t, "tokenid");
                    who << std::pair(id, id);
                }
        }
        self->client_->call("GET", QStringLiteral("/access/roles"), {}, [self, kind, who](const QByteArray& rolesBody) {
            if (!self) return;
            Items roles;
            for (const QJsonValue& v : listOf(rolesBody)) roles << std::pair(field(v, "roleid"), field(v, "roleid"));
            std::sort(roles.begin(), roles.end());
            const QString title = kind == Kind::Group ? tr("Add: Group Permission") : kind == Kind::User ? tr("Add: User Permission") : tr("Add: API Token Permission");
            Window w(self, title);
            QComboBox* whom = choice(who, who.isEmpty() ? QString() : who.first().first, true);
            QComboBox* role = choice(roles, QStringLiteral("PVEVMUser"), true);
            QCheckBox* propagate = check({}, true);
            whom->setMinimumWidth(240);
            w.add(Window::Wide, tr("Path:"), new QLabel(self->path()));
            w.add(Window::Wide, kind == Kind::Group ? tr("Group:") : kind == Kind::User ? tr("User:") : tr("API Token:"), whom);
            w.add(Window::Wide, tr("Role:"), role);
            w.add(Window::Wide, tr("Propagate:"), propagate, tr("To what is below it"));
            if (!w.run() || picked(whom).isEmpty() || picked(role).isEmpty()) return;
            QUrlQuery form;
            form.addQueryItem(QStringLiteral("path"), self->path());
            form.addQueryItem(QStringLiteral("roles"), picked(role));
            form.addQueryItem(QLatin1String(kind == Kind::Group ? "groups" : kind == Kind::User ? "users" : "tokens"), picked(whom));
            form.addQueryItem(QStringLiteral("propagate"), propagate->isChecked() ? QStringLiteral("1") : QStringLiteral("0"));
            self->change(form);
        }, [self](const QString& error) {
            if (self) QMessageBox::warning(self, self->window()->windowTitle(), error);
        });
    }, [self](const QString& error) {
        if (self) QMessageBox::warning(self, self->window()->windowTitle(), error);
    });
}

void ProxmoxPermissions::remove()
{
    const QTreeWidgetItem* row = list_->currentItem();
    if (!row) return;
    const QString type = row->data(0, Qt::UserRole).toString(), who = row->data(0, Qt::UserRole + 1).toString(), role = row->text(1);
    if (!prompts::confirm(this, tr("Remove"), tr("Are you sure you want to remove this entry: %1, %2?").arg(row->text(0), role), tr("&Remove"),
                          QStyle::SP_MessageBoxWarning))
        return;
    QUrlQuery form;
    form.addQueryItem(QStringLiteral("path"), path());
    form.addQueryItem(QStringLiteral("roles"), role);
    form.addQueryItem(QLatin1String(paramOf(type)), who);
    form.addQueryItem(QStringLiteral("delete"), QStringLiteral("1"));
    change(form);
}
