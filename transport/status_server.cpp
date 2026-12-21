#include "status_server.hpp"

#include <QHostAddress>
#include <QNetworkProxy>
#include <QSet>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QVariant>

namespace peregon {
namespace {

constexpr int maxClients = 8;
constexpr int headerLimit = 8192;
constexpr int connectionTimeoutMs = 5000;

void respond(QTcpSocket *client, const QByteArray &status, const QByteArray &body = {})
{
    QByteArray header = "HTTP/1.1 " + status + "\r\nConnection: close\r\nCache-Control: no-store\r\n";
    if (status.startsWith("405 "))
        header += "Allow: GET\r\n";
    if (!body.isEmpty())
        header += "Content-Type: application/json\r\n";
    header += "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n";
    if (client->write(header) != header.size() ||
        (!body.isEmpty() && client->write(body) != body.size())) {
        client->abort();
        return;
    }
    client->disconnectFromHost();
}

} // namespace

StatusServer::StatusServer(quint16 port) : port_(port)
{
}

StatusServer::~StatusServer()
{
    stop();
    wait();
}

void StatusServer::stop()
{
    stopping_ = true;
    quit();
}

void StatusServer::publish(QByteArray compactJson, QByteArray qualityJson)
{
    std::lock_guard lock(mutex_);
    latest_.swap(compactJson);
    quality_.swap(qualityJson);
    if (trace_)
        trace_(true);
}

void StatusServer::readRequest(QTcpSocket *client)
{
    if (stopping_ || client->state() != QAbstractSocket::ConnectedState)
        return;
    const auto request = client->peek(headerLimit);
    if (!request.contains("\r\n\r\n")) {
        if (request.size() == headerLimit) {
            respond(client, "431 Request Header Fields Too Large");
        } else if (!request.isEmpty() && !client->property("partial").toBool()) {
            client->setProperty("partial", true);
            emit partialRequest();
        }
        return;
    }
    const auto line = request.left(request.indexOf("\r\n")).split(' ');
    if (line.size() != 3 || line[0].isEmpty() || !line[1].startsWith('/') ||
        (line[2] != "HTTP/1.1" && line[2] != "HTTP/1.0"))
        return respond(client, "400 Bad Request");
    const bool quality = line[1] == "/api/v1/quality";
    if (!quality && line[1] != "/api/v1/status")
        return respond(client, "404 Not Found");
    if (line[0] != "GET")
        return respond(client, "405 Method Not Allowed");

    QByteArray body;
    {
        // Implicit sharing keeps this revision alive across concurrent publications.
        std::lock_guard lock(mutex_);
        body = quality ? quality_ : latest_;
        if (trace_)
            trace_(false);
    }
    if (body.isEmpty())
        return respond(client, "503 Service Unavailable");
    emit snapshotAcquired();
    respond(client, "200 OK", body);
}

void StatusServer::run()
{
    if (stopping_)
        return;
    QSet<QTcpSocket *> clients;
    QTcpServer server;
    server.setProxy(QNetworkProxy{QNetworkProxy::NoProxy});
    server.setMaxPendingConnections(maxClients);
    if (!server.listen(QHostAddress::LocalHost, port_)) {
        emit listening(port_, QStringLiteral("127.0.0.1:%1 — %2").arg(port_).arg(server.errorString()));
        return;
    }

    // Queue accepts in bounded batches so that stop, timers and reads also get a turn.
    connect(&server, &QTcpServer::newConnection, &server, [&] {
        auto *client = server.nextPendingConnection();
        if (!client)
            return;
        if (stopping_ || clients.size() >= maxClients ||
            client->state() != QAbstractSocket::ConnectedState) {
            client->abort();
            client->deleteLater();
            return;
        }
        clients.insert(client);
        client->setReadBufferSize(headerLimit);
        auto *deadline = new QTimer(client);
        deadline->setSingleShot(true);
        connect(deadline, &QTimer::timeout, client, &QTcpSocket::abort);
        deadline->start(connectionTimeoutMs);
        connect(client, &QTcpSocket::disconnected, &server, [&, client] {
            clients.remove(client);
            client->deleteLater();
            emit clientsChanged(static_cast<int>(clients.size()));
        });
        connect(client, &QTcpSocket::readyRead, &server, [this, client] { readRequest(client); });
        emit clientsChanged(static_cast<int>(clients.size()));
        if (client->bytesAvailable())
            readRequest(client);
    }, Qt::QueuedConnection);
    emit listening(server.serverPort(), {});
    if (!stopping_)
        exec();

    server.close();
    // abort() can synchronously emit disconnected and remove the client.
    const auto active = clients;
    for (auto *client : active)
        client->abort();
}

} // namespace peregon
