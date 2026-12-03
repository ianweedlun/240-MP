// Shared driver for the WEATHER-NWS-TIMEOUT-01 two-sided gate.
//
// Both arms compile THIS file unchanged. The only difference is which
// nws_request.h lands on the include path:
//   RED   - red/nws_request.h, the sha256-pinned verbatim pre-fix slice
//   GREEN - generated from the shipped WeatherBackend.cpp by
//           extract_nws_request.py (the real 5000 ms product timeout)
//
// A loopback QTcpServer accepts TCP and then withholds the response. The
// modelled call-site state mirrors the three pinned NWS sites (:1157 points,
// :1173 stations, :1220 observation stations). Counts are snapshotted BEFORE
// harness cleanup, so an abort can never fabricate a terminal event.
//
// The driver always exits 0; run_gate.py owns the pass/fail verdict.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTcpServer>
#include <QTcpSocket>
#include <QSet>
#include <QString>
#include <QUrl>

#include <cstdio>
#include <cstring>

#define APP_VERSION "gate"
const char *kNwsUserAgent = "240-MP/" APP_VERSION " (https://github.com/anthonycaccese/240-MP)";

#include "nws_request.h"

namespace {

struct Options {
    QByteArray arm = "unknown";
    int stallMs = 3000;
    int controlMs = 2500;
};

Options parseOptions(int argc, char **argv) {
    Options o;
    for (int i = 1; i + 1 < argc; i += 2) {
        const QByteArray key(argv[i]);
        const QByteArray val(argv[i + 1]);
        if (key == "--arm") o.arm = val;
        else if (key == "--stall-ms") o.stallMs = val.toInt();
        else if (key == "--control-ms") o.controlMs = val.toInt();
    }
    return o;
}

void spin(int ms) {
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
}

struct SiteState {
    int finished = 0;
    int errored = 0;
    int errorSurfaced = 0;   // terminal error leg at the call site
    int applied = 0;         // healthy body parsed and applied once
    int retryAllowed = 0;    // error leg re-arms the request
    int lastError = -1;
    int httpStatus = -1;
    bool dest = false;
};

enum class ServerMode { Withhold, Healthy, HttpError, Malformed, Refused };

QJsonObject runCase(const Options &opt, const QString &caseName, ServerMode mode,
                    int windowMs, int repeat = 1) {
    QTcpServer server;
    QList<QTcpSocket *> held;
    quint16 port = 0;
    if (mode != ServerMode::Refused) {
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QJsonObject r;
            r["case"] = caseName;
            r["fatal"] = "listen failed";
            return r;
        }
        port = server.serverPort();
        QObject::connect(&server, &QTcpServer::newConnection, [&]() {
            QTcpSocket *s = server.nextPendingConnection();
            held.append(s);
            if (mode == ServerMode::Withhold)
                return;  // accept TCP, never write a byte, never close
            QByteArray body;
            QByteArray status;
            switch (mode) {
            case ServerMode::Healthy:
                status = "200 OK";
                body = "{\"properties\":{\"temperature\":{\"value\":42.0}}}";
                break;
            case ServerMode::HttpError:
                status = "403 Forbidden";
                body = "{\"error\":\"denied\"}";
                break;
            case ServerMode::Malformed:
                status = "200 OK";
                body = "{not-json";
                break;
            default:
                break;
            }
            QByteArray resp = "HTTP/1.1 " + status + "\r\n"
                              "Content-Type: application/json\r\n"
                              "Connection: close\r\n"
                              "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body;
            s->write(resp);
            s->flush();
        });
    } else {
        // Reserve an ephemeral port, close it, then use it for a refused connect.
        QTcpServer probe;
        probe.listen(QHostAddress::LocalHost, 0);
        port = probe.serverPort();
        probe.close();
    }

    QNetworkAccessManager nam;
    nam.setProxy(QNetworkProxy(QNetworkProxy::NoProxy));

    SiteState st;
    QList<QNetworkReply *> replies;
    QSet<QNetworkReply *> alive;
    QElapsedTimer timer;
    timer.start();

    for (int i = 0; i < repeat; ++i) {
        QString urlStr = QStringLiteral("http://127.0.0.1:%1/points/40.0,-73.0").arg(port);
        if (caseName.contains("stations-list"))
            urlStr = QStringLiteral("http://127.0.0.1:%1/stations").arg(port);
        else if (caseName.contains("obs-stations"))
            urlStr = QStringLiteral("http://127.0.0.1:%1/observations/stations").arg(port);

        QNetworkReply *r = nam.get(nwsRequest(QUrl(urlStr)));
        replies.append(r);
        alive.insert(r);
        QObject::connect(r, &QNetworkReply::finished, [&, r]() {
            st.finished++;
            st.httpStatus = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const int err = int(r->error());
            st.lastError = err;
            if (err != 0) {
                // Terminal error leg modelled at each call site.
                st.errorSurfaced++;
                st.retryAllowed++;
            } else if (st.httpStatus >= 400) {
                st.errorSurfaced++;
                st.retryAllowed++;
            } else {
                QByteArray body = r->readAll();
                QJsonParseError pe;
                QJsonDocument::fromJson(body, &pe);
                if (pe.error == QJsonParseError::NoError && !body.isEmpty()) {
                    st.applied++;  // healthy JSON applied exactly once
                } else {
                    st.errorSurfaced++;
                    st.retryAllowed++;
                }
            }
        });
        QObject::connect(r, &QNetworkReply::errorOccurred, [&]() { st.errored++; });
        QObject::connect(r, &QObject::destroyed, [&, r]() {
            st.dest = true;
            alive.remove(r);
        });

        // Per-request wait, capped by the case window.
        QElapsedTimer one;
        one.start();
        while (st.finished < i + 1 && one.elapsed() < windowMs)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }

    // Snapshot the observation window BEFORE any harness abort.
    const bool natural = (st.finished > 0);
    const int wFinished = st.finished, wErrored = st.errored;
    const int wSurfaced = st.errorSurfaced, wApplied = st.applied;
    const int wRetry = st.retryAllowed, wLastError = st.lastError, wStatus = st.httpStatus;
    const qint64 elapsed = timer.elapsed();

    // Deterministic cleanup: abort anything still open, then flush deferred deletes.
    for (QNetworkReply *r : replies) {
        if (!r->isFinished())
            r->abort();
        r->deleteLater();
    }
    spin(150);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    const int liveAfter = alive.size();
    for (QTcpSocket *s : held) {
        s->abort();
        delete s;
    }
    server.close();

    QJsonObject r;
    r["case"] = caseName;
    r["arm"] = QString::fromLatin1(opt.arm.constData());
    r["repeat"] = repeat;
    r["window_ms"] = windowMs;
    r["natural_finish"] = natural;
    r["elapsed_ms"] = elapsed;
    r["finished"] = wFinished;
    r["error_occurred"] = wErrored;
    r["error_surfaced"] = wSurfaced;
    r["applied"] = wApplied;
    r["retry_allowed"] = wRetry;
    r["last_error"] = wLastError;
    r["http_status"] = wStatus;
    r["reply_destroyed"] = st.dest;
    r["live_replies_after_cleanup"] = liveAfter;
    std::printf("RESULT %s\n", QJsonDocument(r).toJson(QJsonDocument::Compact).constData());
    std::fflush(stdout);
    return r;
}

}  // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const Options opt = parseOptions(argc, argv);

    // Behavioural arms: accept-but-withhold at the three pinned call-site shapes.
    runCase(opt, "stall-current-conditions", ServerMode::Withhold, opt.stallMs);
    runCase(opt, "stall-stations-list", ServerMode::Withhold, opt.stallMs);
    runCase(opt, "stall-obs-stations", ServerMode::Withhold, opt.stallMs);

    // Controls: identical assertions on both arms.
    runCase(opt, "control-healthy-json", ServerMode::Healthy, opt.controlMs);
    runCase(opt, "control-http-403", ServerMode::HttpError, opt.controlMs);
    runCase(opt, "control-malformed-body", ServerMode::Malformed, opt.controlMs);
    runCase(opt, "control-connection-refused", ServerMode::Refused, opt.controlMs);
    runCase(opt, "control-repeat-healthy", ServerMode::Healthy, opt.controlMs, 5);

    return 0;
}
