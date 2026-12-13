#include "app/ProxmoxEditor.h"
#include "app/ProxmoxClient.h"
#include "app/ProxmoxConfigDialog.h"
#include "app/VmSettingsDialog.h"

#include <QCoreApplication>
#include <QPointer>


namespace proxmox {

static QString tr(const char* text) { return QCoreApplication::translate("ProxmoxEditor", text); }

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

void editConfig(ProxmoxClient* client, const Guest& guest, QWidget* parent, const QString& page)
{
    auto* dialog = new ProxmoxConfigDialog(client, guest, page, parent);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->open();
}

} // namespace proxmox
