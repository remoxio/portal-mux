#include "app/ProxmoxEditor.h"
#include "app/ProxmoxClient.h"
#include "app/ProxmoxConfigDialog.h"
#include "app/VmSettingsDialog.h"

#include <QCoreApplication>
#include <QMessageBox>
#include <QPointer>

#include <memory>

namespace proxmox {

static QString tr(const char* text) { return QCoreApplication::translate("ProxmoxEditor", text); }

void editSettings(ProxmoxClient* client, const Guest& guest, QWidget* parent)
{
    struct Load {
        QByteArray config;
        QStringList pending, isos;
        QString error;
        int waiting = 0;
    };
    auto load = std::make_shared<Load>();
    const QPointer<ProxmoxClient> c = client;
    const QPointer<QWidget> p = parent;
    const QString name = QString::fromStdString(guest.name);
    const bool container = guest.type == "lxc";
    auto open = [=] {
        if (--load->waiting || !c || !p) return;
        const auto node = std::find_if(c->resources().nodes.begin(), c->resources().nodes.end(), [&](const Node& n) { return n.name == guest.node; });
        QString error = load->error;
        std::optional<VmSettings> was;
        if (error.isEmpty()) was = guestSettings(load->config, container, node != c->resources().nodes.end() ? *node : Node{}, &error);
        if (!was) return (void)QMessageBox::warning(p, tr("Settings"), tr("%1: %2").arg(name, error));
        was->isos = load->isos;
        was->isos.sort();
        was->pending = load->pending;
        was->running = guest.status == "running";
        auto apply = [c, guest, was = *was, config = load->config](const VmSettings& now, VmSettingsDialog::Done done) {
            const QUrlQuery change = settingsChange(config, was, now);
            if (change.isEmpty()) return done({});
            if (!c) return done(tr("The server was removed."));
            c->call("PUT", ProxmoxClient::guestPath(guest, QStringLiteral("config")), formBody(change), [c, done](const QByteArray&) {
                done({});
                c->refresh();
            }, done);
        };
        auto* dialog = new VmSettingsDialog(name, *was, apply, p);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->open();
    };
    std::function<void(const QString&, std::function<void(const QByteArray&)>, bool)> get;
    get = [=](const QString& path, std::function<void(const QByteArray&)> got, bool needed) {
        ++load->waiting;
        client->call("GET", path, {}, [=](const QByteArray& body) {
            got(body);
            open();
        }, [=](const QString& error) {
            if (needed && load->error.isEmpty()) load->error = error;
            open();
        });
    };
    ++load->waiting; // until every request is sent
    get(ProxmoxClient::guestPath(guest, QStringLiteral("config")), [load](const QByteArray& body) { load->config = body; }, true);
    get(ProxmoxClient::guestPath(guest, QStringLiteral("pending")), [load](const QByteArray& body) { load->pending = pendingKeys(body); }, false);
    if (!container) {
        const QString node = QStringLiteral("/nodes/") + QString::fromStdString(guest.node);
        get(node + QStringLiteral("/storage?content=iso&enabled=1"), [=](const QByteArray& body) {
            for (const QString& storage : storageNames(body))
                get(node + QStringLiteral("/storage/%1/content?content=iso").arg(storage), [load](const QByteArray& body) { load->isos << volumeIds(body); }, false);
        }, false);
    }
    open();
}

void editSnapshots(ProxmoxClient* client, const Guest& guest, QWidget* parent)
{
    const QPointer<ProxmoxClient> c = client;
    auto running = [c, guest] { // its memory is saved too
        if (!c || guest.type != "qemu") return false;
        for (const Guest& g : c->resources().guests)
            if (g.key() == guest.key()) return g.status == "running";
        return false;
    };
    auto list = [c, guest](auto done) {
        if (!c) return done({}, tr("The server was removed."));
        c->call("GET", ProxmoxClient::guestPath(guest, QStringLiteral("snapshot")), {},
                [done](const QByteArray& body) { done(parseSnapshots(body), {}); }, [done](const QString& error) { done({}, error); });
    };
    auto run = [c, guest, running](SnapshotOp op, const QString& name, VmSnapshotsDialog::Done done) {
        if (!c) return done(tr("The server was removed."));
        const QString path = ProxmoxClient::guestPath(guest, QStringLiteral("snapshot"));
        QUrlQuery form;
        if (op == SnapshotOp::Take) {
            form.addQueryItem(QStringLiteral("snapname"), name);
            if (running()) form.addQueryItem(QStringLiteral("vmstate"), QStringLiteral("1"));
        }
        const QByteArray method = op == SnapshotOp::Delete ? "DELETE" : "POST";
        const QString at = op == SnapshotOp::Take ? path : op == SnapshotOp::Revert ? path + QLatin1Char('/') + name + QStringLiteral("/rollback")
                                                                                     : path + QLatin1Char('/') + name;
        c->call(method, at, formBody(form), [c, node = guest.node, done](const QByteArray& body) {
            c->waitTask(node, body, [c, done](const QString& error) {
                done(error);
                c->refresh();
            });
        }, done);
    };
    auto* dialog = new VmSnapshotsDialog(QString::fromStdString(guest.name), running, list, run, parent);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->open();
}

void editConfig(ProxmoxClient* client, const Guest& guest, bool options, QWidget* parent)
{
    auto* dialog = new ProxmoxConfigDialog(client, guest, options, parent);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->open();
}

} // namespace proxmox
