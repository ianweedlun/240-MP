// Backend-level gate for the list-warm-up / user-play race (issue #226).
//
// The single in-process Innertube resolver can serve one key at a time. While
// a freshly opened list warms its rows, a user-initiated play of ANOTHER row
// used to be answered with a terminal RESOLVE_BUSY, which the Player turns
// into "PLAYBACK FAILED / THIS VIDEO IS UNAVAILABLE" with no retry. This probe
// drives the REAL YouTubeBackend (and its REAL YtInnertubeResolver) against
// the loopback fixture proxy so the resolver is busy with a genuine in-flight
// request — never a stubbed busy flag — and records every playback signal.
//
// Scenario (all one event loop, one backend):
//   1. warmListPlayback() starts the speculative pass; its first resolve
//      occupies the resolver for the fixture's visitorData delay.
//   2. a user play of a NON-queued row must not surface a terminal failure;
//      it is queued and launched when the in-flight attempt finishes.
//   3. a user play of a row that is still SITTING IN the warm queue must jump
//      the speculative pass instead of waiting behind it.
//   4. a spent key (one in-process attempt already made, cache entry evicted
//      without a retry allowance) must stay terminal: RESOLVE_BUSY per press,
//      zero further resolver attempts — the one-attempt-per-key guard holds.
//
// Output: one `result=<json>` line on stdout plus a human log on stderr.
// Exit 0 when the scenario ran to completion (assertions live in
// run_resolve_busy_case.py, which owns the fixture lifecycle and also checks
// the proxy request ORDER).
//
//   yt-resolve-busy-probe PORT CERT_PATH DATA_ROOT
//
// No live network, no mpv, no display (QCoreApplication only).
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkProxy>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QTextStream>
#include <QThread>
#include <functional>

#include "../YtInnertubeResolver.h"
#include "../YouTubeBackend.h"

static bool spinUntil(const std::function<bool()> &pred, int maxMs)
{
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < maxMs) {
        if (pred())
            return true;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(5);
    }
    return pred();
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QTextStream out(stdout);
    QTextStream err(stderr);
    const QString usage =
        QStringLiteral("usage: yt-resolve-busy-probe PORT CERT_PATH DATA_ROOT\n");
    if (argc != 4) {
        out << usage;
        return 64;
    }
    const int port = QString::fromLocal8Bit(argv[1]).toInt();
    const QString certPath = QString::fromLocal8Bit(argv[2]);
    const QString dataRoot = QString::fromLocal8Bit(argv[3]);
    if (port <= 0 || port > 65535 || certPath.isEmpty() || dataRoot.isEmpty()) {
        out << usage;
        return 64;
    }

    // Trust the ephemeral fixture cert and route every request through the
    // loopback CONNECT proxy — the resolver and the vendored library both
    // honour the application proxy, so no endpoint override seam is needed.
    const QList<QSslCertificate> certs = QSslCertificate::fromPath(certPath);
    if (certs.isEmpty()) {
        out << "certificate-load-failed\n";
        return 65;
    }
    QSslConfiguration ssl = QSslConfiguration::defaultConfiguration();
    QList<QSslCertificate> roots = ssl.caCertificates();
    roots.append(certs);
    ssl.setCaCertificates(roots);
    QSslConfiguration::setDefaultConfiguration(ssl);
    QNetworkProxy::setApplicationProxy(
        QNetworkProxy(QNetworkProxy::HttpProxy, QStringLiteral("127.0.0.1"), port));

    const QString vidOccupy  = QStringLiteral("busyoccupy1");   // warm chain owns it
    const QString vidUser    = QStringLiteral("userplay000");   // user play during warm-up
    const QString vidPromote = QStringLiteral("userpromot1");   // user play of a queued row
    const QString vidQueued  = QStringLiteral("warmqueued1");   // stays behind in the queue

    YouTubeBackend backend(QStringLiteral("."), dataRoot);

    QHash<QString, int> readyN;
    QHash<QString, int> failN;
    QHash<QString, int> attemptN;
    QJsonArray events;

    QElapsedTimer wall;
    wall.start();

    QObject::connect(&backend, &YouTubeBackend::playbackUrlReady, &app,
                     [&](const QString &vid) {
        ++readyN[vid];
        events.append(QJsonObject{{QStringLiteral("kind"), QStringLiteral("ready")},
                                  {QStringLiteral("vid"), vid},
                                  {QStringLiteral("t_ms"), wall.elapsed()}});
        err << "ready " << vid << " t=" << wall.elapsed() << "\n";
        err.flush();
    });
    QObject::connect(&backend, &YouTubeBackend::playbackResolveFailed, &app,
                     [&](const QString &vid, const QString &reason) {
        ++failN[vid];
        events.append(QJsonObject{{QStringLiteral("kind"), QStringLiteral("fail")},
                                  {QStringLiteral("vid"), vid},
                                  {QStringLiteral("reason"), reason},
                                  {QStringLiteral("t_ms"), wall.elapsed()}});
        err << "fail " << vid << " reason=" << reason << " t=" << wall.elapsed() << "\n";
        err.flush();
    });
    QObject::connect(&backend, &YouTubeBackend::resolveTelemetry, &app,
                     [&](const QString &vid, const QString &source, qint64 ms) {
        // One telemetry row per resolve ATTEMPT (the cache-hit path reports
        // "cache" and is not an attempt).
        if (source == QLatin1String("innertube")
            || source.startsWith(QLatin1String("innertube-fail")))
            ++attemptN[vid];
        events.append(QJsonObject{{QStringLiteral("kind"), QStringLiteral("telemetry")},
                                  {QStringLiteral("vid"), vid},
                                  {QStringLiteral("source"), source},
                                  {QStringLiteral("ms"), double(ms)},
                                  {QStringLiteral("t_ms"), wall.elapsed()}});
    });

    // --- phase 1+3: occupy the resolver with the warm pass, then play ------
    backend.warmListPlayback(QStringList{vidOccupy, vidQueued, vidPromote},
                             QStringLiteral("480p"));
    const qint64 warmMs = wall.elapsed();
    backend.resolvePlayback(vidUser, QStringLiteral("480p"));
    const int userSyncFailures = failN.value(vidUser);
    const qint64 userPlayMs = wall.elapsed();
    backend.resolvePlayback(vidPromote, QStringLiteral("480p"));
    const int promoteSyncFailures = failN.value(vidPromote);

    const bool allReady = spinUntil([&] {
        return readyN.value(vidOccupy) > 0 && readyN.value(vidUser) > 0
               && readyN.value(vidPromote) > 0 && readyN.value(vidQueued) > 0;
    }, 15000);
    const qint64 allReadyMs = wall.elapsed();

    // --- phase 4: a spent key must stay terminal, with no retry loop -------
    const bool occupyCached = !backend.cachedPlaybackUrl(vidOccupy,
                                                         QStringLiteral("480p")).isEmpty();
    const int occupyAttemptsBeforeSpent = attemptN.value(vidOccupy);
    // allowRetry=false: evict the cached pair AND mark the key's in-process
    // attempt spent, exactly what a spent-key press looks like to the backend.
    backend.invalidateCachedUrl(vidOccupy, QStringLiteral("480p"), false);
    const int spentBase = failN.value(vidOccupy);
    const int spentAttemptBase = attemptN.value(vidOccupy);
    // Two back-to-back presses (one tick, no event loop): the first is refused
    // by the spent marker, the second is the documented "next press re-resolves"
    // path. Neither may fan out into a loop or a second concurrent attempt.
    backend.resolvePlayback(vidOccupy, QStringLiteral("480p"));
    const int spentFirst = failN.value(vidOccupy) - spentBase;
    backend.resolvePlayback(vidOccupy, QStringLiteral("480p"));
    // Attempt telemetry lands when an attempt finishes, so count launches by
    // observing two settle windows: a bounded follow-up press resolves once,
    // and nothing retries on its own afterwards.
    spinUntil([] { return false; }, 1200);
    const int spentSettled = attemptN.value(vidOccupy) - spentAttemptBase;
    spinUntil([] { return false; }, 1200);
    const int spentFinal = attemptN.value(vidOccupy) - spentAttemptBase;

    QJsonObject result;
    result.insert(QStringLiteral("timeout_ms"), int(YtInnertubeResolver::kTimeoutMs));
    result.insert(QStringLiteral("warm_ms"), double(warmMs));
    result.insert(QStringLiteral("user_play_ms"), double(userPlayMs));
    result.insert(QStringLiteral("all_ready"), allReady);
    result.insert(QStringLiteral("all_ready_ms"), double(allReadyMs));
    result.insert(QStringLiteral("user_sync_failures"), userSyncFailures);
    result.insert(QStringLiteral("promote_sync_failures"), promoteSyncFailures);
    result.insert(QStringLiteral("occupy_cached"), occupyCached);
    result.insert(QStringLiteral("occupy_attempts_before_spent"), occupyAttemptsBeforeSpent);
    result.insert(QStringLiteral("spent_first"), spentFirst);
    result.insert(QStringLiteral("spent_settled"), spentSettled);
    result.insert(QStringLiteral("spent_final"), spentFinal);
    QJsonObject ready, failed, attempts;
    for (const QString &vid : {vidOccupy, vidUser, vidPromote, vidQueued}) {
        ready.insert(vid, readyN.value(vid));
        failed.insert(vid, failN.value(vid));
        attempts.insert(vid, attemptN.value(vid));
    }
    result.insert(QStringLiteral("ready"), ready);
    result.insert(QStringLiteral("fail"), failed);
    result.insert(QStringLiteral("attempts"), attempts);
    result.insert(QStringLiteral("events"), events);

    out << "result="
        << QString::fromUtf8(QJsonDocument(result).toJson(QJsonDocument::Compact))
        << "\n";
    out.flush();
    return 0;
}
