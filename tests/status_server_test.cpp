#include "status_server.hpp"

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QHostAddress>
#include <QNetworkProxy>
#include <QSemaphore>
#include <QTcpServer>
#include <QTcpSocket>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <source_location>
#include <utility>

namespace {
using peregon::StatusServer;

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "status_server_test.cpp:%d: %s\n", __LINE__, #condition); \
    std::exit(EXIT_FAILURE); \
} } while (false)

const QByteArray partial = "GET /api/v1/status HTTP/1.1\r\nHost: localhost\r\n";
const QByteArray get = partial + "\r\n";
const QByteArray first = R"({"revision":1,"age_ms":85})";
const QByteArray second = R"({"revision":2,"age_ms":1510})";

void until(auto done, int timeoutMs = 3000,
           std::source_location site = std::source_location::current())
{
    QDeadlineTimer deadline(timeoutMs);
    while (!done() && !deadline.hasExpired()) {
        QCoreApplication::processEvents();
        QThread::msleep(1);
    }
    if (!done()) {
        std::fprintf(stderr, "Timeout after %d ms at status_server_test.cpp:%u in %s\n",
                     timeoutMs, unsigned(site.line()), site.function_name());
        std::exit(EXIT_FAILURE);
    }
}

void sendRequest(QTcpSocket &socket, quint16 port, const QByteArray &request)
{
    socket.setProxy(QNetworkProxy{QNetworkProxy::NoProxy});
    socket.connectToHost(QHostAddress::LocalHost, port);
    CHECK(socket.write(request) == request.size());
}

QByteArray finish(QTcpSocket &socket)
{
    until([&] { return socket.state() == QAbstractSocket::UnconnectedState; });
    return socket.bytesAvailable() ? socket.readAll() : QByteArray{};
}

QByteArray exchange(quint16 port, const QByteArray &request)
{
    QTcpSocket socket;
    sendRequest(socket, port, request);
    return finish(socket);
}

void checkBody(const QByteArray &response, const QByteArray &expected)
{
    const auto end = response.indexOf("\r\n\r\n");
    CHECK(end > 0 && response.startsWith("HTTP/1.1 200 OK\r\n"));
    CHECK(response.contains("\r\nContent-Type: application/json\r\n"));
    CHECK(response.contains("\r\nContent-Length: " + QByteArray::number(expected.size()) + "\r\n"));
    CHECK(response.mid(end + 4) == expected);
}

struct Fixture {
    quint16 port{};
    int clients{};
    int partials{};
    bool finished{};
    StatusServer server;

    explicit Fixture(quint16 requested = 0) : server(requested)
    {
        QObject::connect(&server, &StatusServer::listening, &server, [this](quint16 actual, QString error) {
            CHECK(error.isEmpty() && actual != 0);
            port = actual;
        });
        QObject::connect(&server, &StatusServer::clientsChanged, &server, [this](int count) {
            CHECK(count >= 0 && count <= 8);
            clients = count;
        });
        QObject::connect(&server, &StatusServer::partialRequest, &server, [this] { ++partials; });
        QObject::connect(&server, &QThread::finished, &server, [this] { finished = true; });
        server.start();
        until([&] { return port != 0; });
        CHECK(!requested || port == requested);
    }

    void hold(QTcpSocket &socket)
    {
        const int count = clients;
        const int received = partials;
        sendRequest(socket, port, partial);
        until([&] {
            return clients == count + 1 && partials == received + 1
                && socket.state() == QAbstractSocket::ConnectedState && socket.bytesToWrite() == 0;
        });
        CHECK(!socket.bytesAvailable());
    }
};

void protocol()
{
    Fixture f;
    CHECK(exchange(f.port, get).startsWith("HTTP/1.1 503 "));
    const QByteArray quality = "GET /api/v1/quality HTTP/1.1\r\nHost: localhost\r\n\r\n";
    CHECK(exchange(f.port, quality).startsWith("HTTP/1.1 503 "));
    CHECK(exchange(f.port, "POST /api/v1/quality HTTP/1.0\r\n\r\n").startsWith("HTTP/1.1 405 "));
    const QByteArray extended = R"({"revision":1,"age_ms":85,"quality":{"intervals":2}})";
    f.server.publish(first, extended);
    checkBody(exchange(f.port, quality), extended);
    const auto response = exchange(f.port, get);
    checkBody(response, first);
    CHECK(exchange(f.port, "GET /history HTTP/1.0\r\n\r\n").startsWith("HTTP/1.1 404 "));
    const auto post = exchange(f.port, "POST /api/v1/status HTTP/1.1\r\nHost: localhost\r\n\r\n");
    CHECK(post.startsWith("HTTP/1.1 405 ") && post.contains("\r\nAllow: GET\r\n"));
    CHECK(exchange(f.port, "bad\r\n\r\n").startsWith("HTTP/1.1 400 "));
    const auto prefix = partial + "X-Test: ";
    const auto header = prefix + QByteArray(8192 - prefix.size() - 4, 'x');
    CHECK(exchange(f.port, header + "\r\n\r\n") == response);
    CHECK(exchange(f.port, header + "xxxx").startsWith("HTTP/1.1 431 "));
    CHECK(exchange(f.port, get + get) == response);
    CHECK(exchange(f.port, get) == response);

    QTcpSocket split;
    until([&] { return f.clients == 0; });
    f.hold(split);
    f.server.publish(second);
    CHECK(split.write("\r\n") == 2);
    checkBody(finish(split), second);
    CHECK(exchange(f.port, quality).startsWith("HTTP/1.1 503 "));
}

void simultaneousRevisions()
{
    QSemaphore acquired, resume;
    bool pause = true;
    Fixture f;
    QObject::connect(&f.server, &StatusServer::snapshotAcquired, &f.server, [&] {
        CHECK(QThread::currentThread() == &f.server);
        if (std::exchange(pause, false)) {
            acquired.release();
            CHECK(resume.tryAcquire(1, 5000));
        }
    }, Qt::DirectConnection);

    f.server.publish(first);
    QTcpSocket before, after;
    sendRequest(before, f.port, get);
    until([&] { return acquired.available() != 0; });
    f.server.publish(second);
    sendRequest(after, f.port, get);
    until([&] {
        return after.state() == QAbstractSocket::ConnectedState && after.bytesToWrite() == 0;
    });
    resume.release();
    checkBody(finish(before), first);
    checkBody(finish(after), second);
}

void shutdown(int count)
{
    Fixture f;
    f.server.publish(first);
    std::array<QTcpSocket, 8> sockets;
    for (int i = 0; i < count; ++i)
        f.hold(sockets[i]);
    if (count == 8) {
        QTcpSocket ninth;
        bool connected = false;
        QObject::connect(&ninth, &QTcpSocket::connected, &ninth, [&] { connected = true; });
        sendRequest(ninth, f.port, get);
        CHECK(finish(ninth).isEmpty() && connected && f.clients == 8);
        sockets[0].abort();
        until([&] { return f.clients == 7; });
        checkBody(exchange(f.port, get), first);
        until([&] { return f.clients == 7; });
        f.hold(sockets[0]);
    }
    for (int i = 0; i < count; ++i)
        CHECK(sockets[i].state() == QAbstractSocket::ConnectedState);
    f.server.stop();
    CHECK(f.server.wait(2000));
    until([&] { return f.finished && f.clients == 0; });
    for (int i = 0; i < count; ++i)
        CHECK(finish(sockets[i]).isEmpty());
    QTcpSocket probe;
    probe.setProxy(QNetworkProxy{QNetworkProxy::NoProxy});
    probe.connectToHost(QHostAddress::LocalHost, f.port);
    // Windows can retry a refused connection. This is a separate OS probe
    // after the bounded server shutdown and all client disconnects.
    until([&] { return probe.state() == QAbstractSocket::UnconnectedState; }, 8000);
    CHECK(probe.error() == QAbstractSocket::ConnectionRefusedError);
}

void timeout()
{
    Fixture f;
    QTcpSocket socket;
    f.hold(socket);
    until([&] { return f.clients == 0; }, 8000);
    CHECK(finish(socket).isEmpty());
}

void conflict()
{
    QTcpServer occupied;
    occupied.setProxy(QNetworkProxy{QNetworkProxy::NoProxy});
    CHECK(occupied.listen(QHostAddress::LocalHost, 0));
    const auto port = occupied.serverPort();
    bool failed = false;
    StatusServer server(port);
    QObject::connect(&server, &StatusServer::listening, &server, [&](quint16 actual, QString error) {
        CHECK(actual == port && error.contains(QStringLiteral("127.0.0.1:%1").arg(port)));
        failed = true;
    });
    server.start();
    until([&] { return failed; });
    CHECK(server.wait(2000));
    occupied.close();
    Fixture rebound(port);
}

void earlyStop()
{
    StatusServer cancelled(0);
    cancelled.stop();
    cancelled.start();
    CHECK(cancelled.wait(2000));
    StatusServer starting(0);
    starting.start();
    starting.stop();
    CHECK(starting.wait(2000));
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    earlyStop();
    conflict();
    protocol();
    simultaneousRevisions();
    shutdown(1);
    shutdown(8);
    timeout();
}
