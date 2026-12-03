// WEATHER-MUSIC-SPAWN-FAIL-01 checked-in regression gate.
//
// QProcess::FailedToStart never emits finished(): a failed mpv spawn (dead or
// missing binary -> exec ENOENT) leaves m_music non-null and NotRunning, so the
// old 'if (m_music) return;' guard turned every later startMusic() into a no-op
// and background music stayed dead until the app restarted. These cases drive
// the REAL WeatherBackend against a fake `mpv` on a controlled PATH (heartbeat
// file as the spawn witness) and assert the recovery property:
//
//   failedToStartPoisonsUntilRestart (RED)  - a spawn that fails to start must
//      not poison the pointer: after a healthy fake is swapped in, a retry
//      MUST re-spawn (heartbeat appears). On the pre-fix source this FAILS;
//      on the fixed source it passes.
//   healthyFakeAtStartPlays (GREEN a)       - healthy from the start: spawns
//      and musicPlaying()==true.
//   finishedClearsPointerThenHealthySpawns (GREEN b)
//      - a fake that exits drives the finished()-path cleanup; a subsequent
//        healthy spawn works. Proves the poison is specific to FailedToStart,
//        not spawn in general.
//
// Headless: no display, no real mpv. Each case owns a fresh QTemporaryDir for
// the heartbeat, fake binaries, TMPDIR (the product derives the mpv IPC socket
// path from QDir::tempPath()) and PATH, and cleans up afterwards.
#include <QtTest/QtTest>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEvent>
#include <QFile>
#include <QFileDevice>
#include <QLocalServer>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QThread>
#include <memory>

#include "modules/weather/WeatherBackend.h"

namespace {

template <class Predicate>
bool waitFor(Predicate predicate, int ms)
{
    QElapsedTimer timer;
    timer.start();
    while (!predicate() && timer.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(5);
    }
    return predicate();
}

void pump(int ms) { waitFor([] { return false; }, ms); }

int heartbeatCount(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return 0;
    const int lines = QString::fromUtf8(f.readAll())
        .split(QLatin1Char('\n'), Qt::SkipEmptyParts).size();
    return lines;
}

// stopMusic() on the way out + let its 300 ms kill timer + deferred delete run.
struct BackendGuard {
    WeatherBackend &backend;
    ~BackendGuard() {
        backend.stopMusic();
        pump(500);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
};

} // namespace

class WeatherMusicSpawnFailTest : public QObject
{
    Q_OBJECT

private:
    std::unique_ptr<QTemporaryDir> m_dir;
    QString m_binDir;
    QString m_dataRoot;
    QString m_hbPath;
    QString m_fakeMpv;
    QString m_socketPath;
    QString m_oldPath;
    QByteArray m_oldTmpdir;

    void writeFakeMpv(const char *body)
    {
        QFile f(m_fakeMpv);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(body);
        f.close();
        QVERIFY(QFile::setPermissions(
            m_fakeMpv, QFileDevice::ReadOwner | QFileDevice::WriteOwner
                           | QFileDevice::ExeOwner));
    }

    // A script whose shebang interpreter does not exist: execve returns ENOENT,
    // so QProcess reports FailedToStart and never emits finished().
    void installFailingFake()
    {
        writeFakeMpv("#!/nonexistent/definitely-missing-interp-xyz\n"
                     "echo nope\n");
    }

    // Healthy fake: writes the heartbeat then idles long enough for the whole
    // test window. Uses $PROBE_HB so the test controls the witness path.
    void installHealthyFake()
    {
        writeFakeMpv("#!/bin/sh\n"
                     "echo started >> \"$PROBE_HB\"\n"
                     "exec sleep 300\n");
    }

    // Exits immediately -> drives the finished()-path cleanup in stopMusic().
    void installExitingFake()
    {
        writeFakeMpv("#!/bin/sh\nexit 3\n");
    }

private slots:
    void init()
    {
        m_dir.reset(new QTemporaryDir);
        QVERIFY(m_dir->isValid());
        const QString root = m_dir->path();

        // The product derives the mpv IPC path from QDir::tempPath(). Point
        // TMPDIR at this case's fresh temp dir so the socket is isolated per
        // case; drop any stale socket from a previous run first.
        m_oldTmpdir = qgetenv("TMPDIR");
        qputenv("TMPDIR", root.toLocal8Bit());
        m_socketPath = QDir::tempPath() + QStringLiteral("/240mp-weather-music.sock");
        QFile::remove(m_socketPath);

        m_binDir = root + QStringLiteral("/bin");
        QVERIFY(QDir().mkpath(m_binDir));
        m_fakeMpv = m_binDir + QStringLiteral("/mpv");

        // Control resolution: locate() checks <appDir>/mpv first, then PATH.
        // The test binary's app dir has no sibling mpv, so PATH wins. Prepend
        // our fake dir so findExecutable("mpv") picks the fake deterministically.
        m_oldPath = QString::fromLocal8Bit(qgetenv("PATH"));
        qputenv("PATH", (m_binDir + QStringLiteral(":") + m_oldPath).toLocal8Bit());

        m_dataRoot = root + QStringLiteral("/data");
        QVERIFY(QDir().mkpath(m_dataRoot));
        QFile f(m_dataRoot + QStringLiteral("/config.json"));
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("{\"modules\":{\"com.240mp.weather\":{\"music\":true,\"units\":\"US\"}}}");
        f.close();
        QFile t(m_dataRoot + QStringLiteral("/weather_music.txt"));
        QVERIFY(t.open(QIODevice::WriteOnly | QIODevice::Truncate));
        t.write("track1.mp3\n");
        t.close();

        m_hbPath = root + QStringLiteral("/hb.log");
        qputenv("PROBE_HB", m_hbPath.toLocal8Bit());
    }

    void cleanup()
    {
        QFile::remove(m_socketPath);
        QFile::remove(m_hbPath);
        qputenv("PATH", m_oldPath.toLocal8Bit());
        qputenv("TMPDIR", m_oldTmpdir);
        m_dir.reset(); // QTemporaryDir removes the whole temp root
    }

    // ── RED arm ──────────────────────────────────────────────────────────
    // Fake mpv fails to start. After the poisoned attempt we swap in a healthy
    // fake and call startMusic() again. The recovery property this case asserts
    // is "the second spawn happens" (heartbeat line appears). On the unfixed
    // source m_music stays non-null + NotRunning, so the retry early-returns
    // and NO heartbeat ever appears -> this QVERIFY fails. That failure is the
    // gate discriminating on known-bad input.
    void failedToStartPoisonsUntilRestart()
    {
        installFailingFake();
        WeatherBackend wb(QString(), m_dataRoot);
        BackendGuard guard{wb};
        QSignalSpy ipcFailSpy(&wb, &WeatherBackend::musicIpcFailed);

        wb.startMusic();
        pump(600); // spawn attempt + error delivered to the event loop
        QVERIFY(!wb.musicPlaying()); // nothing can be playing; state NotRunning

        // Corroboration: the backend still arms an IPC retry loop against a
        // socket that can never exist, so it eventually misreports "no_server"
        // even though the media process failed to start. This pins that the
        // musicIpcExhausted path stays true after a FailedToStart (the sibling
        // verify gate asserts the same contract after the fix).
        QVERIFY2(waitFor([&] { return wb.musicIpcExhausted(); }, 12000),
                 "FailedToStart still burns the IPC retry budget to exhaustion");
        pump(100);
        QCOMPARE(ipcFailSpy.count(), 1);
        QVERIFY2(ipcFailSpy.at(0).at(0).toString() == QStringLiteral("no_server"),
                 qPrintable(QStringLiteral("reason=%1, expected no_server")
                                .arg(ipcFailSpy.at(0).at(0).toString())));

        // Now the mpv binary is "fixed" (healthy fake). A correct backend must
        // release the stale non-running process and spawn fresh.
        installHealthyFake();
        wb.startMusic();
        const bool recovered = waitFor([&] { return heartbeatCount(m_hbPath) >= 1; }, 4000);

        // gate assertion — FAILS on the poisoned snapshot (RED discriminates)
        QVERIFY2(recovered, "RECOVERY FAILED: healthy fake mpv never re-spawned "
                            "after a FailedToStart — m_music is poisoned");

        // If recovery works, music must report playing and the witness exact.
        if (recovered) {
            QVERIFY(wb.musicPlaying());
            QCOMPARE(heartbeatCount(m_hbPath), 1);
        }
    }

    // ── GREEN arm (a): healthy from the start ────────────────────────────
    void healthyFakeAtStartPlays()
    {
        installHealthyFake();
        WeatherBackend wb(QString(), m_dataRoot);
        BackendGuard guard{wb};
        wb.startMusic();
        QVERIFY2(waitFor([&] { return heartbeatCount(m_hbPath) >= 1; }, 4000),
                 "healthy fake never spawned");
        QVERIFY(wb.musicPlaying());
        QCOMPARE(heartbeatCount(m_hbPath), 1);
    }

    // ── GREEN arm (b): finished()-path cleanup works ─────────────────────
    // A fake that exits triggers finished -> stopMusic -> m_music cleared; a
    // subsequent healthy spawn then succeeds. Proves the poison is specific to
    // FailedToStart (which never emits finished).
    void finishedClearsPointerThenHealthySpawns()
    {
        installExitingFake();
        WeatherBackend wb(QString(), m_dataRoot);
        BackendGuard guard{wb};
        wb.startMusic();
        QVERIFY(waitFor([&] { return !wb.musicPlaying(); }, 6000));

        installHealthyFake();
        wb.startMusic();
        QVERIFY2(waitFor([&] { return heartbeatCount(m_hbPath) >= 1; }, 4000),
                 "healthy fake after a finished-exit never spawned");
        QCOMPARE(heartbeatCount(m_hbPath), 1);
    }
};

QTEST_MAIN(WeatherMusicSpawnFailTest)
#include "WeatherMusicSpawnFailTest.moc"
