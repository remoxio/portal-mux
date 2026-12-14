#pragma once

#include <QNetworkRequest>
#include <QStringList>
#include <QTcpServer>

#include <functional>

class QSslCertificate;

class QTcpSocket;

// Local TCP connections carried over websockets: one to a fixed address (LibVNCClient → Proxmox's vncwebsocket),
// or each to an address asked for when it comes (Azure Bastion: a token each)
class WebSocketTunnel : public QTcpServer {
    Q_OBJECT

public:
    WebSocketTunnel(QNetworkRequest request, QStringList subprotocols, std::function<bool(const QSslCertificate&)> trust,
                    QObject* parent = nullptr);
    using Ask = std::function<void(QTcpSocket* client, std::function<void(QNetworkRequest)> open, std::function<void(QString)> fail)>;
    explicit WebSocketTunnel(Ask ask, QObject* parent = nullptr);

signals:
    void failed(const QString& message);

private:
    void bridge(QTcpSocket* tcp, const QNetworkRequest& request);

    QNetworkRequest request_;
    QStringList subprotocols_;
    std::function<bool(const QSslCertificate&)> trust_;
};
