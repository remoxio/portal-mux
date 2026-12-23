#include "app/ProxmoxClient.h"

#include <QHttpMultiPart>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>

using proxmox::Guest;

ProxmoxClient::ProxmoxClient(proxmox::Server server, QObject* parent) : QObject(parent), server_(std::move(server)) {}

void ProxmoxClient::setServer(proxmox::Server server)
{
    server_ = std::move(server);
    ticket_.clear();
    csrf_.clear();
    challenge_.clear();
    asked_ = false;
    rejected_ = false;
}

void ProxmoxClient::setSecret(const QString& secret)
{
    secret_ = secret;
    ticket_.clear();
    challenge_.clear();
    rejected_ = false;
}

void ProxmoxClient::fail(Problem problem, const QString& message, const Fail& onFail)
{
    lastError_ = message;
    problem_ = problem;
    loaded_ = false;
    emit failed(message);
    if (onFail) onFail(message);
}

void ProxmoxClient::send(const QByteArray& method, const QString& path, const QByteArray& form, Done done, Fail onFail, bool retried)
{
    const bool token = proxmox::isApiToken(server_.user);
    if (secret_.isEmpty()) return fail(Problem::NoSecret, tr("No password stored for %1.").arg(QString::fromStdString(server_.name)), onFail);
    if (rejected_ && path != QLatin1String("/cluster/resources") && path != QLatin1String("/access/ticket")) { // the open pages don't try it again
        if (onFail) onFail(lastError_);                                                                     // every 5 s: fail2ban
        return;
    }
    if (!token && ticket_.isEmpty() && path != QLatin1String("/access/ticket"))
        return login([=, this] { send(method, path, form, done, onFail, true); }, onFail);

    QNetworkRequest request = this->request(QStringLiteral("https"), path, {}, method != "GET");
    if (!form.isEmpty()) request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/x-www-form-urlencoded"));
    QNetworkReply* reply = network_.sendCustomRequest(request, method, form);

    auto unknown = std::make_shared<QString>();
    connect(reply, &QNetworkReply::sslErrors, this, [this, reply, unknown](const QList<QSslError>&) {
        const QSslCertificate cert = reply->sslConfiguration().peerCertificate();
        if (trusts(cert)) reply->ignoreSslErrors();
        else *unknown = QString::fromLatin1(cert.digest(QCryptographicHash::Sha256).toHex()) + QLatin1Char('\n') + cert.subjectDisplayName();
    });
    connect(reply, &QNetworkReply::finished, this, [=, this] {
        reply->deleteLater();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (!unknown->isEmpty()) {
            fail(Problem::Certificate, tr("Its certificate is not trusted."), onFail);
            if (!asked_) {
                asked_ = true;
                emit certificateUnknown(unknown->section(QLatin1Char('\n'), 0, 0), unknown->section(QLatin1Char('\n'), 1));
            }
            return;
        }
        if (status == 401 && !token && !retried && path != QLatin1String("/access/ticket")) { // ticket expired
            ticket_.clear();
            return send(method, path, form, done, onFail, true);
        }
        if (reply->error() != QNetworkReply::NoError && status == 0) return fail(Problem::Unreachable, reply->errorString(), onFail);
        const QByteArray body = reply->readAll(); // not before: a timed-out reply is closed
        if (status < 200 || status >= 300) {
            const QString text = proxmox::errorText(body);
            const QString reason = reply->attribute(QNetworkRequest::HttpReasonPhraseAttribute).toString();
            const QString message = text.isEmpty() ? QStringLiteral("%1 %2").arg(status).arg(reason) : text;
            rejected_ = rejected_ || status == 401;
            if (status == 401 || !onFail || path == QLatin1String("/access/ticket"))
                return fail(status == 401 ? Problem::Refused : Problem::Other, message, onFail);
            return onFail(message);
        }
        done(body);
    });
}

QNetworkReply* ProxmoxClient::upload(const QString& path, QHttpMultiPart* parts, std::function<void(QByteArray json)> done, Fail onFail)
{
    QNetworkRequest request = this->request(QStringLiteral("https"), path, {}, true);
    request.setTransferTimeout(120000); // the server stores the file before it answers
    QNetworkReply* reply = network_.post(request, parts);
    parts->setParent(reply);
    connect(reply, &QNetworkReply::sslErrors, this, [this, reply](const QList<QSslError>&) {
        if (trusts(reply->sslConfiguration().peerCertificate())) reply->ignoreSslErrors();
    });
    connect(reply, &QNetworkReply::finished, this, [reply, done, onFail] {
        reply->deleteLater();
        if (reply->error() == QNetworkReply::OperationCanceledError) return;
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray body = reply->readAll();
        if (status >= 200 && status < 300) return done(body);
        const QString text = proxmox::errorText(body);
        onFail(!text.isEmpty() ? text : status ? QStringLiteral("%1 %2").arg(status).arg(reply->attribute(QNetworkRequest::HttpReasonPhraseAttribute).toString())
                                              : reply->errorString());
    });
    return reply;
}

QNetworkRequest ProxmoxClient::request(const QString& scheme, const QString& path, const QUrlQuery& query, bool write) const
{
    QUrl url;
    url.setScheme(scheme);
    url.setHost(QString::fromStdString(server_.host));
    url.setPort(server_.port);
    const qsizetype mark = path.indexOf(QLatin1Char('?')); // a GET's parameters, in the path
    url.setPath(QStringLiteral("/api2/json") + path.left(mark));
    url.setQuery(mark < 0 ? query : QUrlQuery(path.mid(mark + 1)));
    QNetworkRequest request(url);
    request.setTransferTimeout(15000);
    if (proxmox::isApiToken(server_.user)) {
        request.setRawHeader("Authorization", "PVEAPIToken=" + QByteArray::fromStdString(server_.user) + '=' + secret_.toUtf8());
    } else if (!ticket_.isEmpty()) {
        request.setRawHeader("Cookie", "PVEAuthCookie=" + QUrl::toPercentEncoding(ticket_));
        if (write) request.setRawHeader("CSRFPreventionToken", csrf_.toUtf8());
    }
    return request;
}

bool ProxmoxClient::trusts(const QSslCertificate& certificate) const
{
    return !server_.fingerprint.empty() && !certificate.isNull() &&
           certificate.digest(QCryptographicHash::Sha256).toHex() == QByteArray::fromStdString(server_.fingerprint);
}

void ProxmoxClient::login(std::function<void()> then, Fail onFail)
{
    QUrlQuery form;
    form.addQueryItem(QStringLiteral("username"), QString::fromStdString(server_.user));
    proxmox::addItem(form, QStringLiteral("password"), secret_);
    send("POST", QStringLiteral("/access/ticket"), proxmox::formBody(form), [this, then, onFail](const QByteArray& body) {
        const QJsonObject d = QJsonDocument::fromJson(body).object().value(QLatin1String("data")).toObject();
        if (d.contains(QLatin1String("NeedTFA"))) {
            rejected_ = true;
            challenge_ = d.value(QLatin1String("ticket")).toString();
            return fail(Problem::SecondFactor, tr("This account asks for the code of its second factor."), onFail);
        }
        ticket_ = d.value(QLatin1String("ticket")).toString();
        csrf_ = d.value(QLatin1String("CSRFPreventionToken")).toString();
        if (ticket_.isEmpty()) return fail(Problem::Other, tr("Proxmox accepted the login but sent no ticket."), onFail);
        then();
    }, onFail);
}

void ProxmoxClient::secondFactor(const QString& code)
{
    if (challenge_.isEmpty()) // the challenge was used: the password first
        return login([this] { refresh(); }, [this, code](const QString&) {
            if (!challenge_.isEmpty()) secondFactor(code);
        });
    QUrlQuery form;
    form.addQueryItem(QStringLiteral("username"), QString::fromStdString(server_.user));
    proxmox::addItem(form, QStringLiteral("tfa-challenge"), challenge_);
    const QString c = code.trimmed();
    const bool totp = !c.isEmpty() && std::all_of(c.begin(), c.end(), [](QChar ch) { return ch.isDigit(); });
    proxmox::addItem(form, QStringLiteral("password"), (totp ? QStringLiteral("totp:") : QStringLiteral("recovery:")) + c);
    challenge_.clear();
    send("POST", QStringLiteral("/access/ticket"), proxmox::formBody(form), [this](const QByteArray& body) {
        const QJsonObject d = QJsonDocument::fromJson(body).object().value(QLatin1String("data")).toObject();
        ticket_ = d.value(QLatin1String("ticket")).toString();
        csrf_ = d.value(QLatin1String("CSRFPreventionToken")).toString();
        if (ticket_.isEmpty()) return fail(Problem::Other, tr("Proxmox accepted the login but sent no ticket."));
        rejected_ = false;
        if (!renew_) {
            renew_ = new QTimer(this);
            renew_->setInterval(60 * 60 * 1000);
            connect(renew_, &QTimer::timeout, this, [this] { // a valid ticket renews itself without the second factor
                if (ticket_.isEmpty() || rejected_) return;
                QUrlQuery renew;
                renew.addQueryItem(QStringLiteral("username"), QString::fromStdString(server_.user));
                proxmox::addItem(renew, QStringLiteral("password"), ticket_);
                send("POST", QStringLiteral("/access/ticket"), proxmox::formBody(renew), [this](const QByteArray& body) {
                    const QJsonObject d = QJsonDocument::fromJson(body).object().value(QLatin1String("data")).toObject();
                    if (const QString t = d.value(QLatin1String("ticket")).toString(); !t.isEmpty()) {
                        ticket_ = t;
                        csrf_ = d.value(QLatin1String("CSRFPreventionToken")).toString();
                    }
                }, [](const QString&) {});
            });
        }
        renew_->start();
        refresh();
    }, [this](const QString&) {
        rejected_ = true;
        fail(Problem::SecondFactor, tr("The code was refused. Double-click to try another."));
    });
}

void ProxmoxClient::refresh()
{
    send("GET", QStringLiteral("/cluster/resources"), {}, [this](const QByteArray& body) {
        QString error;
        auto r = proxmox::parseResources(body, &error);
        if (!r) return fail(Problem::Other, error);
        resources_ = std::move(*r);
        lastError_.clear();
        problem_ = Problem::None;
        loaded_ = true;
        rejected_ = false;
        emit resourcesChanged();
    });
}

void ProxmoxClient::retry()
{
    asked_ = false;
    refresh();
}

void ProxmoxClient::control(const Guest& guest, const QString& action, Fail onFail, const QByteArray& body)
{
    const QString path = QStringLiteral("/nodes/%1/%2/%3/status/%4")
                             .arg(QString::fromStdString(guest.node), QString::fromStdString(guest.type))
                             .arg(guest.vmid)
                             .arg(action);
    send("POST", path, body, [this](const QByteArray&) {
        QTimer::singleShot(1500, this, &ProxmoxClient::refresh);
    }, std::move(onFail));
}

void ProxmoxClient::requestSpice(const Guest& guest, std::function<void(QByteArray json)> done, Fail onFail)
{
    QUrlQuery form;
    form.addQueryItem(QStringLiteral("proxy"), QString::fromStdString(server_.host));
    const QString path = QStringLiteral("/nodes/%1/qemu/%2/spiceproxy").arg(QString::fromStdString(guest.node)).arg(guest.vmid);
    send("POST", path, proxmox::formBody(form), std::move(done), std::move(onFail));
}

QString ProxmoxClient::guestPath(const Guest& guest, const QString& rest)
{
    if (guest.type.empty()) return QStringLiteral("/nodes/%1/%2").arg(QString::fromStdString(guest.node), rest); // the node itself
    return QStringLiteral("/nodes/%1/%2/%3/%4").arg(QString::fromStdString(guest.node), QString::fromStdString(guest.type)).arg(guest.vmid).arg(rest);
}

void ProxmoxClient::checkSpice(const Guest& guest, std::function<void(bool spice)> done, Fail onFail)
{
    send("GET", guestPath(guest, QStringLiteral("status/current")), {}, [done](const QByteArray& body) { done(proxmox::usesSpice(body)); }, std::move(onFail));
}

void ProxmoxClient::requestVnc(const Guest& guest, std::function<void(QByteArray json)> done, Fail onFail)
{
    send("POST", guestPath(guest, QStringLiteral("vncproxy")), "websocket=1", std::move(done), std::move(onFail));
}

void ProxmoxClient::requestTerminal(const Guest& guest, const QString& serial, std::function<void(QByteArray json)> done, Fail onFail)
{
    send("POST", guestPath(guest, QStringLiteral("termproxy")), serial.isEmpty() ? QByteArray() : "serial=" + serial.toLatin1(), std::move(done),
         std::move(onFail));
}

QNetworkRequest ProxmoxClient::vncWebSocket(const Guest& guest, int port, const QString& ticket) const
{
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("port"), QString::number(port));
    query.addQueryItem(QStringLiteral("vncticket"), QString::fromLatin1(QUrl::toPercentEncoding(ticket)));
    return request(QStringLiteral("wss"), guestPath(guest, QStringLiteral("vncwebsocket")), query, false);
}

void ProxmoxClient::call(const QByteArray& method, const QString& path, const QByteArray& form, std::function<void(QByteArray json)> done,
                         Fail onFail)
{
    send(method, path, form, std::move(done), std::move(onFail));
}

void ProxmoxClient::waitTask(const std::string& node, const QByteArray& startedJson, std::function<void(const QString& error)> done)
{
    const QString upid = QJsonDocument::fromJson(startedJson).object().value(QLatin1String("data")).toString();
    if (upid.isEmpty()) return done({}); // it was done at once
    const QString path = QStringLiteral("/nodes/%1/tasks/%2/status").arg(QString::fromStdString(node), upid); // QUrl encodes it
    QTimer::singleShot(500, this, [this, path, done] { pollTask(path, done); });
}

void ProxmoxClient::pollTask(const QString& path, std::function<void(const QString& error)> done)
{
    send("GET", path, {}, [this, path, done](const QByteArray& body) {
        QString error;
        if (proxmox::taskEnded(body, &error)) return done(error);
        QTimer::singleShot(1000, this, [this, path, done] { pollTask(path, done); });
    }, done);
}
