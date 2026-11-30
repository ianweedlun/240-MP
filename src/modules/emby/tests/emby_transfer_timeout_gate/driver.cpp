// Two-sided gate driver for EMBY-SIGNIN-TIMEOUT-01.
// The shim, loopback fixture and four pinned request/handler blocks are
// derived from the lab harness that confirmed the defect at 7703a5e.
// Prologue for the EMBY-JELLYFIN-SIGNIN-HANG-01 two-sided harness.
// The EmbyBackend member functions between the SLICE markers below are
// byte-for-byte extracted from the pinned product source
// (git show 7703a5e:src/modules/emby/EmbyBackend.cpp). Everything outside the
// markers is harness scaffolding: a shim class supplying the same member
// names, a loopback HTTP fixture, and an env-configurable base URL seam.
#include <QCoreApplication>
#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QNetworkReply>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QUrlQuery>
#include <QVariantList>
#include <QVariantMap>
#include <QElapsedTimer>
#include <QPointer>
#include <QDebug>
#include <QSysInfo>
#include <QStringList>
#include <cstdio>
#include <cstdlib>

// Harness seam: the product hardcodes https://connect.emby.media/service.
static QString kConnectBaseUrl = QStringLiteral("http://127.0.0.1:1/service");
static int gTransferTimeoutMs = 600; // GREEN arm only; see generated green.cpp
static QStringList gEvents;
static QList<qint64> gEventTimes;
static QElapsedTimer gEventClock;
static int gRequests = 0;

// Timestamped so the gate can assert the timeout fired inside its bound
// instead of measuring the driver's deliberately longer observation window.
static void noteEvent(const QString &event) {
    gEvents.append(event);
    gEventTimes.append(gEventClock.elapsed());
}

class CountingNam : public QNetworkAccessManager {
public:
    explicit CountingNam(QObject *parent = nullptr) : QNetworkAccessManager(parent) {}
    int created = 0;
    int destroyed = 0;
    QList<QPointer<QNetworkReply>> live;

protected:
    QNetworkReply *createRequest(Operation op, const QNetworkRequest &req,
                                 QIODevice *outgoingData = nullptr) override {
        QNetworkReply *reply = QNetworkAccessManager::createRequest(op, req, outgoingData);
        ++created;
        live.append(reply);
        connect(reply, &QObject::destroyed, this, [this]() { ++destroyed; });
        return reply;
    }
};

// Minimal stand-in for the product backend: same member names, same helper
// signatures, plain methods for signals (emit is a no-op macro). No product
// behaviour is implemented here beyond the pinned slice.
class EmbyBackend : public QObject {
public:
    explicit EmbyBackend(QObject *parent = nullptr)
        : QObject(parent), m_nam(new CountingNam(this)), m_deviceId(QStringLiteral("lab-device")) {}

    CountingNam *m_nam;
    QString m_serverUrl;
    QString m_accessToken;
    QString m_userId;
    QString m_userName;
    QString m_serverName;
    QString m_connectUserId;
    QString m_connectAccessToken;
    QString m_deviceId;
    QString m_lastAuthState;

    // Signal sinks. Kept as ordinary methods: no Q_OBJECT is needed because
    // the pinned slice only calls them and uses them as connect() contexts.
    void errorOccurred(const QString &message) { noteEvent("errorOccurred:" + message); }
    void connectFailed(const QString &message) { noteEvent("connectFailed:" + message); }
    void authStateChanged() { noteEvent("authStateChanged"); }
    void connectServersReady(const QVariantList &servers) {
        noteEvent("connectServersReady:" + QString::number(servers.size()));
    }
    // Explicit terminal leg added only by the GREEN (scratch-fix) arm.
    void requestTimedOut(const QString &op) { noteEvent("requestTimedOut:" + op); }

    static QString normalizeServerUrl(const QString &url) {
        QString u = url.trimmed();
        while (u.endsWith('/'))
            u.chop(1);
        return u;
    }

    QNetworkReply *embyGet(const QUrl &url) {
        // Mirrors the product embyRequest()/embyGet() helper shape, which is
        // outside the pinned slice and already carries its own timeout.
        QNetworkRequest req(url);
        req.setRawHeader("Accept", "application/json");
        req.setTransferTimeout(5000);
        return m_nam->get(req);
    }

    void ignoreSslErrors(QNetworkReply *) const {}
    void saveAuthenticatedState() { noteEvent("saved"); }
    void persistConnectAuthAndFinish() { saveAuthenticatedState(); notifyAuthState(); }
    void notifyAuthState() {
        const QString state = m_accessToken + QLatin1Char('|') + m_userId;
        if (state == m_lastAuthState)
            return;
        m_lastAuthState = state;
        noteEvent("authStateChanged");
    }

    // Out-of-class definitions are supplied by the pinned slice below.
    void authenticate(const QString &serverUrl, const QString &username, const QString &password);
    void connect_authenticate(const QString &usernameOrEmail, const QString &password);
    void fetchConnectServers();
    void connect_select_server(const QString &serverUrl, const QString &accessKey);
};

static QString authHeaderValue(const QString &token, const QString &deviceId) {
    return QStringLiteral("MediaBrowser Client=lab, Device=lab, DeviceId=%1, Version=lab%2")
        .arg(deviceId, token.isEmpty() ? QString() : (QLatin1String(", Token=\"") + token + QLatin1Char('"')));
}

static QString connectAppHeader() { return QStringLiteral("240-MP/lab"); }

// ---- SLICE BEGIN (pinned product source; generated file must match byte-for-byte) ----

#include "emby_ops.h"

// ---- SLICE END ----
// Epilogue: loopback HTTP fixture + deterministic driver for the harness.

#include <QHash>
#include <QSet>
#include <QHostAddress>
#include <QJsonValue>

class LoopServer : public QObject {
public:
    QTcpServer srv;
    QString mode;
    int status = 200;
    QString baseUrl;
    QHash<QTcpSocket *, QByteArray> buffers;
    QSet<QTcpSocket *> counted;

    void start(const QString &m, int st) {
        mode = m;
        status = st;
        if (!srv.listen(QHostAddress::LocalHost, 0)) {
            qCritical() << "loopback listen failed" << srv.errorString();
            std::exit(2);
        }
        baseUrl = QStringLiteral("http://127.0.0.1:%1").arg(srv.serverPort());
        connect(&srv, &QTcpServer::newConnection, this, [this]() {
            while (srv.hasPendingConnections()) {
                QTcpSocket *s = srv.nextPendingConnection();
                buffers[s] = QByteArray();
                connect(s, &QTcpSocket::readyRead, this, [this, s]() { onReady(s); });
                connect(s, &QTcpSocket::disconnected, this, [this, s]() {
                    buffers.remove(s);
                    counted.remove(s);
                    s->deleteLater();
                });
            }
        });
    }

    void setMode(const QString &m) { mode = m; }

    // Called from main BEFORE this object goes out of scope. Sockets are
    // children of srv, so their destructors would otherwise emit disconnected
    // into lambdas that reference an already-destroyed LoopServer.
    void cleanup() {
        disconnect(&srv, nullptr, nullptr, nullptr);
        srv.close();
        const QList<QTcpSocket *> sockets = buffers.keys();
        for (QTcpSocket *s : sockets) {
            s->disconnect();
            s->abort();
            delete s;
        }
        buffers.clear();
        counted.clear();
    }

    QString bodyFor(const QString &path) const {
        if (path.contains(QStringLiteral("AuthenticateByName")))
            return QStringLiteral("{\"AccessToken\":\"lab-token\",\"User\":{\"Id\":\"uid\",\"Name\":\"Lab User\"}}");
        if (path.contains(QStringLiteral("/System/Info/Public")))
            return QStringLiteral("{\"ServerName\":\"Lab Server\"}");
        if (path.contains(QStringLiteral("/user/authenticate")))
            return QStringLiteral("{\"AccessToken\":\"***\",\"User\":{\"Id\":\"cuid\"}}");
        if (path.contains(QStringLiteral("/servers")))
            return QStringLiteral("[{\"Name\":\"Lab\",\"LocalAddress\":\"%1\",\"Url\":\"%1\",\"AccessKey\": \"***\",\"SystemId\":\"sid\"}]")
                .arg(baseUrl);
        if (path.contains(QStringLiteral("/Connect/Exchange")))
            return QStringLiteral("{\"LocalUserId\":\"luid\",\"AccessToken\":\"***\"}");
        if (path.contains(QStringLiteral("/Users/")))
            return QStringLiteral("{\"Name\":\"Lab User\"}");
        return QStringLiteral("{}");
    }

    void onReady(QTcpSocket *s) {
        auto it = buffers.find(s);
        if (it == buffers.end())
            return;
        QByteArray &buf = *it;
        buf += s->readAll();
        const int end = buf.indexOf("\r\n\r\n");
        if (end < 0)
            return;
        const QByteArray head = buf.left(end);
        if (!head.startsWith("POST ") && !head.startsWith("GET "))
            return;
        if (!counted.contains(s)) {
            counted.insert(s);
            ++gRequests;
        }
        if (mode == QStringLiteral("stall"))
            return; // accepted, but never a byte of response
        const QString firstLine = QString::fromLatin1(head.split('\n').first());
        const QString path = firstLine.split(' ').value(1);
        QByteArray body;
        if (mode == QStringLiteral("malformed"))
            body = "not-json";
        else if (mode == QStringLiteral("empty"))
            body = "";
        else
            body = bodyFor(path).toUtf8();
        QByteArray reason = "OK";
        if (status == 401) reason = "Unauthorized";
        else if (status == 403) reason = "Forbidden";
        else if (status == 500) reason = "Internal Server Error";
        QByteArray resp = "HTTP/1.1 " + QByteArray::number(status) + " " + reason +
                          "\r\nContent-Type: application/json\r\nContent-Length: " +
                          QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        s->write(resp);
        s->flush();
        s->disconnectFromHost();
    }
};

static void spin(int ms) {
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}

static QString gUser = QStringLiteral("__DEFAULT__");
static QString gPassword = QStringLiteral("pass");
static QString gServerOverride = QStringLiteral("__BASE__");
static QString gAccessKey = QStringLiteral("access-key");

static void invokeOp(EmbyBackend &backend, const QString &op, const QString &base) {
    const QString server = (gServerOverride == QStringLiteral("__BASE__")) ? base : gServerOverride;
    if (op == QStringLiteral("authenticate"))
        backend.authenticate(server,
                             gUser == QStringLiteral("__DEFAULT__") ? QStringLiteral("user") : gUser,
                             gPassword);
    else if (op == QStringLiteral("connect_authenticate"))
        backend.connect_authenticate(
            gUser == QStringLiteral("__DEFAULT__") ? QStringLiteral("user@example.com") : gUser,
            gPassword);
    else if (op == QStringLiteral("fetchConnectServers"))
        backend.fetchConnectServers();
    else if (op == QStringLiteral("connect_select_server"))
        backend.connect_select_server(server, gAccessKey);
    else
        qCritical() << "unknown op" << op;
}

static QJsonObject snapshot(const QString &arm, const QString &op, const QString &mode,
                            const EmbyBackend &backend, int eventStart, qint64 elapsedMs) {
    QJsonArray events;
    QJsonArray eventTimes;
    for (int i = eventStart; i < gEvents.size(); ++i) {
        events.append(gEvents.at(i));
        eventTimes.append(gEventTimes.at(i));
    }
    QJsonObject out;
    out[QStringLiteral("arm")] = arm;
    out[QStringLiteral("op")] = op;
    out[QStringLiteral("mode")] = mode;
    out[QStringLiteral("requests")] = gRequests;
    out[QStringLiteral("events")] = events;
    out[QStringLiteral("event_times_ms")] = eventTimes;
    out[QStringLiteral("elapsed_ms")] = elapsedMs;
    out[QStringLiteral("created")] = backend.m_nam->created;
    out[QStringLiteral("destroyed")] = backend.m_nam->destroyed;
    out[QStringLiteral("leaked")] = backend.m_nam->created - backend.m_nam->destroyed;
    out[QStringLiteral("access_token_set")] = !backend.m_accessToken.isEmpty();
    out[QStringLiteral("user_id_set")] = !backend.m_userId.isEmpty();
    out[QStringLiteral("connect_user_set")] = !backend.m_connectUserId.isEmpty();
    return out;
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    QMap<QString, QString> opt;
    for (int i = 1; i < argc; ++i) {
        const QString a = QString::fromLocal8Bit(argv[i]);
        if (!a.startsWith(QStringLiteral("--")))
            continue;
        const int eq = a.indexOf(QLatin1Char('='));
        if (eq > 0) {
            opt.insert(a.mid(2, eq - 2), a.mid(eq + 1));
            continue;
        }
        if (i + 1 < argc &&
            !QString::fromLocal8Bit(argv[i + 1]).startsWith(QStringLiteral("--"))) {
            opt.insert(a.mid(2), QString::fromLocal8Bit(argv[++i]));
        }
    }
    const QString arm = opt.value(QStringLiteral("arm"), QStringLiteral("red"));
    const QString caseName = opt.value(QStringLiteral("case"), QStringLiteral("unnamed"));
    const QString op = opt.value(QStringLiteral("op"), QStringLiteral("authenticate"));
    const QString mode = opt.value(QStringLiteral("mode"), QStringLiteral("stall"));
    const int status = opt.value(QStringLiteral("status"), QStringLiteral("200")).toInt();
    const int waitMs = opt.value(QStringLiteral("wait-ms"), QStringLiteral("7000")).toInt();
    gTransferTimeoutMs = opt.value(QStringLiteral("timeout-ms"), QStringLiteral("5000")).toInt();
    gUser = opt.value(QStringLiteral("user"), QStringLiteral("__DEFAULT__"));
    gPassword = opt.value(QStringLiteral("password"), QStringLiteral("lab-password"));
    gServerOverride = opt.value(QStringLiteral("server"), QStringLiteral("__BASE__"));
    gAccessKey = opt.value(QStringLiteral("key"), QStringLiteral("lab-access-key"));
    gEventClock.start();

    QElapsedTimer elapsed;
    elapsed.start();
    LoopServer server;
    QString base;
    if (mode == QStringLiteral("refused")) {
        QTcpServer probe;
        if (!probe.listen(QHostAddress::LocalHost, 0))
            return 2;
        base = QStringLiteral("http://127.0.0.1:%1").arg(probe.serverPort());
        probe.close();
    } else {
        server.start(mode, status);
        base = server.baseUrl;
    }
    kConnectBaseUrl = base + QStringLiteral("/service");

    EmbyBackend backend;
    if (op == QStringLiteral("fetchConnectServers") ||
        op == QStringLiteral("connect_select_server")) {
        backend.m_connectUserId = QStringLiteral("cuid");
        backend.m_connectAccessToken = QStringLiteral("connect-token");
    }

    invokeOp(backend, op, base);
    spin(waitMs);
    QJsonObject out = snapshot(arm, op, mode, backend, 0, elapsed.elapsed());
    out[QStringLiteral("case")] = caseName;
    out[QStringLiteral("wait_ms")] = waitMs;
    out[QStringLiteral("http_status")] = status;
    int lastError = -1;
    for (const QPointer<QNetworkReply> &r : backend.m_nam->live) {
        if (r)
            lastError = r->error();
    }
    out[QStringLiteral("last_error")] = lastError;

    // Snapshot FIRST: aborting a stalled reply fires its finished handler and
    // would otherwise append events that never occurred in the observed window.
    for (const QPointer<QNetworkReply> &r : backend.m_nam->live) {
        if (r) {
            r->abort();
            r->deleteLater();
        }
    }
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCoreApplication::processEvents();
    int liveAfter = 0;
    for (const QPointer<QNetworkReply> &r : backend.m_nam->live) {
        if (r)
            ++liveAfter;
    }
    out[QStringLiteral("live_replies_after_cleanup")] = liveAfter;
    server.cleanup();

    std::printf("RESULT %s\n",
                QJsonDocument(out).toJson(QJsonDocument::Compact).constData());
    return 0;
}
