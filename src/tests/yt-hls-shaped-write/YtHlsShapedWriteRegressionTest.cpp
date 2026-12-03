/*
 * YT-HLS-SHAPED-WRITE-CLOBBER-01 — checked-in two-sided CTest regression.
 *
 * The legacy slots compile the sha256-pinned verbatim pre-fix write block
 * (red_write_block.inc, 8dfcf554...) inside a file-local oracle. They assert
 * that the oracle DOES hand mpv a truncated shaped playlist under a soft
 * RLIMIT_FSIZE=16, with a cache entry and zero failure telemetry. That is the
 * negative control: if the oracle stops clobbering, the gate proves nothing.
 *
 * The fixed slots drive the REAL YouTubeBackend from this checkout. A loopback
 * QTcpServer serves the master so launchHlsResolve() runs unchanged — real
 * QNetworkReply, real filterMaster(), real write, real cache file, real
 * signals. No YouTube network traffic, no display, no Pi. Every case gets its
 * own TMPDIR and data root; the RLIMIT_FSIZE/SIGXFSZ injection is restored
 * before any verification file I/O.
 *
 * Invariant under test: a shaped master that cannot be written in full must
 * return no path, leave no truncated or stale playlist, create no URL-cache
 * entry, and emit exactly one live-hls-fail + one LIVE_WAITING. Healthy and
 * stale-replaced resolves must still hand back a fully committed playlist and
 * cache it. Unlike the scratch harness there is no WILL_FAIL: the assertions
 * encode the invariant directly and both arms run as ordinary CTest cases.
 */
#include <QtTest/QtTest>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkProxy>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>

#include <csignal>
#include <cstdio>
#include <sys/resource.h>

#include "modules/youtube/YouTubeBackend.h"
#include "modules/youtube/YtInnertubeResolver.h"
#include "util/YtHlsSelect.h"
#include "util/YtUrlFresh.h"

namespace {

constexpr char kVideoId[] = "dQw4w9WgXcQ";
constexpr char kResolution[] = "720p";
constexpr int kCap = 720;

// Absolute URIs so filterMaster()'s absolutize() is a no-op and the shaped
// bytes are deterministic. kHealthyMaster is a REAL two-variant master (720p +
// 360p, both bound to the same AUDIO group); single-presentation shaping
// collapses it to the one best sub-cap variant, so the shaped output must be
// the 249-byte single-STREAM-INF master — see expectServed().
constexpr char kHealthyMaster[] =
    "#EXTM3U\n"
    "#EXT-X-VERSION:3\n"
    "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"audio\",NAME=\"English\",DEFAULT=YES,URI=\"https://example.com/live/audio/eng.m3u8\"\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=2000000,RESOLUTION=1280x720,AUDIO=\"audio\"\n"
    "https://example.com/live/video/720.m3u8\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=500000,RESOLUTION=640x360,AUDIO=\"audio\"\n"
    "https://example.com/live/video/360.m3u8\n";

constexpr char kNoHeaderMaster[] =
    "garbage\nhttps://example.com/live/video/720.m3u8\n";
constexpr char kMalformedMaster[] =
    "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-STREAM-INF:BANDWIDTH=900000,RESOLUTION=640x360\n";
// filterMaster() rejects a variant with neither a usable RESOLUTION nor a
// BANDWIDTH. On the backend path this is the same empty-shaped guard as a
// non-positive cap (which the backend derives from kResolution).
constexpr char kInvalidCapMaster[] =
    "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-STREAM-INF:BANDWIDTH=0\nvariant.m3u8\n";

QByteArray shapedFrom(const QByteArray &master)
{
    const QUrl base(QStringLiteral("https://example.com/live/master.m3u8"));
    return ythls::filterMaster(QString::fromUtf8(master), base, kCap).toUtf8();
}

QByteArray masterFor(const QString &caseName)
{
    if (caseName == QLatin1String("no-header"))
        return QByteArray(kNoHeaderMaster);
    if (caseName == QLatin1String("malformed-master"))
        return QByteArray(kMalformedMaster);
    if (caseName == QLatin1String("invalid-cap"))
        return QByteArray(kInvalidCapMaster);
    if (caseName == QLatin1String("empty-shaped"))
        return QByteArray();
    return QByteArray(kHealthyMaster);
}

// RAII for the per-case TMPDIR. QDir::tempPath() reads the environment on
// every call, so no product or Qt cache has to be primed.
class TmpDirGuard {
public:
    TmpDirGuard() : m_old(qgetenv("TMPDIR")), m_had(!qgetenv("TMPDIR").isEmpty()) {}
    explicit TmpDirGuard(const QString &path) : TmpDirGuard() { set(path); }
    ~TmpDirGuard()
    {
        if (m_had)
            qputenv("TMPDIR", m_old);
        else
            qunsetenv("TMPDIR");
    }
    void set(const QString &path) { qputenv("TMPDIR", path.toUtf8()); }

private:
    QByteArray m_old;
    bool m_had;
};

// Soft short-write seam. SIGXFSZ is ignored so EFBIG surfaces through the
// checked write/commit instead of killing the process, then BOTH the handler
// and the rlimit are restored before any evidence or cache file is read.
class FaultGuard {
public:
    FaultGuard() = default;
    ~FaultGuard() { restore(); }
    FaultGuard(const FaultGuard &) = delete;
    FaultGuard &operator=(const FaultGuard &) = delete;

    bool installShortWrite(rlim_t cap)
    {
        struct sigaction ign{};
        sigemptyset(&ign.sa_mask);
        ign.sa_handler = SIG_IGN;
        ign.sa_flags = 0;
        if (sigaction(SIGXFSZ, &ign, &m_oldXfsz) != 0)
            return false;
        m_sigSaved = true;
        if (getrlimit(RLIMIT_FSIZE, &m_oldLimit) != 0)
            return false;
        struct rlimit tight = m_oldLimit;
        tight.rlim_cur = (cap < tight.rlim_max) ? cap : tight.rlim_max;
        if (setrlimit(RLIMIT_FSIZE, &tight) != 0)
            return false;
        m_limitSaved = true;
        return true;
    }

    void restore()
    {
        if (m_limitSaved)
            setrlimit(RLIMIT_FSIZE, &m_oldLimit);
        if (m_sigSaved)
            sigaction(SIGXFSZ, &m_oldXfsz, nullptr);
        m_limitSaved = false;
        m_sigSaved = false;
    }

private:
    bool m_sigSaved = false;
    bool m_limitSaved = false;
    struct sigaction m_oldXfsz {};
    struct rlimit m_oldLimit {};
};

QByteArray readAll(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    const QByteArray bytes = f.readAll();
    f.close();
    return bytes;
}

// Model the product branch immediately after the write block: empty path ->
// live-hls-fail + LIVE_WAITING; non-empty path -> one URL-cache entry.
struct Branch {
    bool cacheEntry = false;
    int liveWaiting = 0;
    int liveHlsFail = 0;
    int liveHlsOk = 0;
};

Branch finishBranch(bool returnedPathEmpty)
{
    Branch b;
    if (returnedPathEmpty) {
        ++b.liveHlsFail;
        ++b.liveWaiting;
    } else {
        b.cacheEntry = true;
        ++b.liveHlsOk;
    }
    return b;
}

// Pinned pre-fix oracle ------------------------------------------------------

// The include is the verbatim block from git show
// 7703a5e:src/modules/youtube/YouTubeBackend.cpp lines 1649-1656 and needs
// these three locals in scope (same contract as the scratch harness).
bool writeLegacy(const QString &shaped, const QString &videoId, QString &playlistPath)
{
    playlistPath.clear();
    if (shaped.isEmpty())
        return false; // product guard at line 1648, outside the pinned block
#include "red_write_block.inc"
    return true;
}

struct LegacyResult {
    bool setupOk = false;
    QByteArray expected;
    QByteArray disk;
    bool diskIsDir = false;
    bool attempted = false;
    QString targetPath;
    QString returnedPath;
    Branch branch;
    bool validOnDisk = false;
    bool failedClean = false;
    bool invariantPass = false;
};

LegacyResult runLegacy(const QString &caseName, const QByteArray &shaped)
{
    LegacyResult r;
    r.expected = shaped;
    QTemporaryDir base;
    if (!base.isValid() || !QDir(base.path()).mkpath(QStringLiteral("case")))
        return r;
    r.setupOk = true;
    const QString caseDir = base.filePath(QStringLiteral("case"));

    TmpDirGuard tmp(caseDir);
    if (QDir::tempPath() != caseDir)
        return r;

    const QString videoId = QString::fromLatin1(kVideoId);
    r.targetPath = QDir::tempPath() + QStringLiteral("/240mp-yt-hls-") + videoId
                   + QStringLiteral(".m3u8");

    if (caseName == QLatin1String("open-fail-directory")) {
        if (!QDir().mkpath(r.targetPath))
            return r;
    } else if (caseName == QLatin1String("stale-replaced")) {
        QFile stale(r.targetPath);
        if (!stale.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return r;
        stale.write(QByteArray(4096, 'Z'));
        stale.close();
    }

    FaultGuard fault;
    if (caseName == QLatin1String("short-write-rlimit")) {
        if (!fault.installShortWrite(16))
            return r;
    }

    r.attempted = writeLegacy(QString::fromUtf8(shaped), videoId, r.returnedPath);
    fault.restore(); // before any evidence file I/O

    r.branch = finishBranch(r.returnedPath.isEmpty());

    const QFileInfo fi(r.targetPath);
    if (fi.isDir()) {
        r.diskIsDir = true;
    } else if (fi.isFile()) {
        r.disk = readAll(r.targetPath);
    }
    const bool served = !r.returnedPath.isEmpty() && r.branch.cacheEntry;
    r.validOnDisk = served && !r.disk.isEmpty() && r.disk == r.expected;
    r.failedClean = r.returnedPath.isEmpty() && !r.branch.cacheEntry
                    && r.branch.liveWaiting == 1 && r.branch.liveHlsFail == 1;
    r.invariantPass = r.validOnDisk || r.failedClean;
    return r;
}

// Real backend arm -----------------------------------------------------------

// Minimal loopback HLS origin. Serving the master over HTTP keeps the product
// GET path intact without touching the network.
class HlsOrigin final : public QTcpServer {
public:
    explicit HlsOrigin(QObject *parent = nullptr) : QTcpServer(parent) {}
    QByteArray body;

protected:
    void incomingConnection(qintptr fd) override
    {
        auto *socket = new QTcpSocket(this);
        socket->setSocketDescriptor(fd);
        connect(socket, &QTcpSocket::readyRead, socket, [this, socket]() {
            socket->readAll();
            const QByteArray head =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: application/vnd.apple.mpegurl\r\n"
                "Content-Length: " + QByteArray::number(body.size())
                + "\r\nConnection: close\r\n\r\n";
            socket->write(head + body);
            socket->flush();
            socket->disconnectFromHost();
        });
    }
};

struct ProductResult {
    bool setupOk = false;
    QByteArray expected;
    QString caseDir;
    QString dataRoot;
    QString cachePath;
    bool cacheEntry = false;
    QByteArray committedBytes;
    int urlReady = 0;
    int waitingFailures = 0;
    int liveHlsFail = 0;
    int liveHlsOk = 0;
    QList<QByteArray> playlistContents;
};

ProductResult runProduct(const QString &caseName, const QByteArray &master)
{
    ProductResult r;
    r.expected = shapedFrom(master);
    QTemporaryDir base;
    if (!base.isValid() || !QDir(base.path()).mkpath(QStringLiteral("case"))
        || !QDir(base.path()).mkpath(QStringLiteral("data")))
        return r;
    r.setupOk = true;
    r.caseDir = base.filePath(QStringLiteral("case"));
    r.dataRoot = base.filePath(QStringLiteral("data"));

    // The PID-unique target name is a product detail; force the open to fail
    // by making the temp BASE unusable (ENOTDIR) instead of guessing that name.
    QString tmpBase = r.caseDir;
    if (caseName == QLatin1String("open-fail-directory")) {
        const QString blocked = base.filePath(QStringLiteral("blocked-tmp"));
        const QByteArray marker = "not a directory";
        const bool wrote = [&]() {
            QFile f(blocked);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
                return false;
            f.write(marker);
            f.close();
            return true;
        }();
        if (!wrote)
            return r;
        tmpBase = blocked;
    }
    TmpDirGuard tmp(tmpBase);
    if (QDir::tempPath() != tmpBase)
        return r;

    if (caseName == QLatin1String("stale-replaced")) {
        // Seed both the historical fixed name and the current PID name so the
        // case stays meaningful across write-path changes.
        const QString id = QString::fromLatin1(kVideoId);
        const QString historical = tmpBase + QStringLiteral("/240mp-yt-hls-")
                                   + id + QStringLiteral(".m3u8");
        const QString pidNamed = tmpBase + QStringLiteral("/240mp-yt-hls-")
                                 + id + QStringLiteral("-")
                                 + QString::number(QCoreApplication::applicationPid())
                                 + QStringLiteral(".m3u8");
        for (const QString &path : {historical, pidNamed}) {
            QFile stale(path);
            if (stale.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                stale.write(QByteArray(4096, 'Z'));
                stale.close();
            }
        }
    }

    HlsOrigin origin;
    if (!origin.listen(QHostAddress::LocalHost, 0))
        return r;
    origin.body = master;
    const QUrl hlsUrl(QStringLiteral("http://127.0.0.1:%1/master.m3u8")
                          .arg(origin.serverPort()));

    YouTubeBackend backend(QString(), r.dataRoot);
    auto *resolver = backend.findChild<YtInnertubeResolver *>();
    if (!resolver)
        return r;

    QSignalSpy urlReady(&backend, &YouTubeBackend::playbackUrlReady);
    QSignalSpy failed(&backend, &YouTubeBackend::playbackResolveFailed);
    QSignalSpy telemetry(&backend, &YouTubeBackend::resolveTelemetry);

    YtResolveResult result;
    result.videoId = QString::fromLatin1(kVideoId);
    result.resolution = QString::fromLatin1(kResolution);
    result.key = yturl::cacheKeyFor(result.videoId, QStringLiteral("fmt"));
    result.ok = true;
    result.elapsedMs = 10;
    result.hlsManifestUrl = hlsUrl.toString();
    result.postLive = false;

    // The fault MUST be armed before the async trigger: on a fast CI runner
    // the network reply + shaped write can complete entirely in the gap
    // between emit() and a later installShortWrite(), turning the RED control
    // into a false GREEN (urlReady=1). No file I/O of consequence happens
    // between here and restore() except the checked shaped write itself.
    FaultGuard fault;
    if (caseName == QLatin1String("short-write-rlimit")) {
        if (!fault.installShortWrite(16))
            return r;
    }

    emit resolver->finished(result);

    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 5000 && urlReady.count() + failed.count() == 0)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    fault.restore(); // before cache/disk evidence I/O

    r.urlReady = urlReady.count();
    for (const QList<QVariant> &row : failed) {
        if (row.value(0).toString() == QLatin1String(kVideoId)
            && row.value(1).toString() == QLatin1String("LIVE_WAITING"))
            ++r.waitingFailures;
    }
    for (const QList<QVariant> &row : telemetry) {
        const QString source = row.value(1).toString();
        if (source == QLatin1String("live-hls-fail"))
            ++r.liveHlsFail;
        else if (source == QLatin1String("live-hls"))
            ++r.liveHlsOk;
    }

    const QString cacheFile = r.dataRoot + QStringLiteral("/youtube_url_cache.json");
    const QJsonObject cache = QJsonDocument::fromJson(readAll(cacheFile)).object();
    r.cacheEntry = cache.contains(result.key);
    if (r.cacheEntry) {
        r.cachePath = cache.value(result.key).toObject()
                          .value(QStringLiteral("url")).toString();
        // Read the committed bytes while the per-case dir is still alive.
        r.committedBytes = readAll(r.cachePath);
    }

    // Every shaped playlist left on disk in this case's temp dir.
    const QStringList names = QDir(tmpBase).entryList(
        QStringList{QStringLiteral("240mp-yt-hls-*")}, QDir::Files);
    for (const QString &name : names)
        r.playlistContents.append(readAll(QDir(tmpBase).filePath(name)));
    return r;
}

void expectFailClean(const ProductResult &r)
{
    QCOMPARE(r.urlReady, 0);
    QCOMPARE(r.waitingFailures, 1);
    QCOMPARE(r.liveHlsFail, 1);
    QCOMPARE(r.liveHlsOk, 0);
    QVERIFY(!r.cacheEntry);
    for (const QByteArray &bytes : r.playlistContents)
        QVERIFY2(bytes.isEmpty(), "a truncated/stale shaped playlist survived a failed write");
}

void expectServed(const ProductResult &r)
{
    QCOMPARE(r.urlReady, 1);
    QCOMPARE(r.waitingFailures, 0);
    QCOMPARE(r.liveHlsFail, 0);
    QCOMPARE(r.liveHlsOk, 1);
    QVERIFY(r.cacheEntry);
    QVERIFY(!r.cachePath.isEmpty());
    QCOMPARE(r.expected.size(), 249);
    // Single-presentation contract: exactly ONE STREAM-INF survives, the 720p
    // variant, and it still binds its audio group so A/V stays together.
    QCOMPARE(r.expected.count("#EXT-X-STREAM-INF:"), 1);
    QVERIFY(r.expected.contains("RESOLUTION=1280x720"));
    QVERIFY(r.expected.contains("URI=\"https://example.com/live/audio/eng.m3u8\""));
    QCOMPARE(r.committedBytes, r.expected);
}

} // namespace

class YtHlsShapedWriteRegressionTest : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void legacyShortWriteClobbersByDesign();
    void legacyOpenFailDirectoryFailsClean();
    void legacyValidationGuardsRejectEarly();
    void fixedShortWriteFailsClean();
    void fixedOpenFailFailsClean();
    void fixedHealthyServesCommittedPlaylist();
    void fixedStaleReplacedServesFreshPlaylist();
    void fixedValidationGuardsFailClean();
    void controlsHealthyAndStalePassOnBothArms();
};

void YtHlsShapedWriteRegressionTest::initTestCase()
{
    QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
    QCOMPARE(shapedFrom(QByteArray(kHealthyMaster)).size(), 249);
}

// Negative control: the pinned pre-fix block must still exhibit the defect.
void YtHlsShapedWriteRegressionTest::legacyShortWriteClobbersByDesign()
{
    const LegacyResult r = runLegacy(QStringLiteral("short-write-rlimit"),
                                     shapedFrom(QByteArray(kHealthyMaster)));
    QVERIFY(r.setupOk);
    QVERIFY(r.attempted);
    QCOMPARE(r.expected.size(), 249);
    QVERIFY2(!r.returnedPath.isEmpty(), "pre-fix oracle stopped returning the truncated path");
    QCOMPARE(r.disk.size(), 16);
    QCOMPARE(r.disk, r.expected.left(16));
    QVERIFY(r.branch.cacheEntry);
    QCOMPARE(r.branch.liveWaiting, 0);
    QCOMPARE(r.branch.liveHlsFail, 0);
    QCOMPARE(r.branch.liveHlsOk, 1);
    QVERIFY2(!r.invariantPass, "pre-fix oracle no longer demonstrates the clobber");
}

void YtHlsShapedWriteRegressionTest::legacyOpenFailDirectoryFailsClean()
{
    const LegacyResult r = runLegacy(QStringLiteral("open-fail-directory"),
                                     shapedFrom(QByteArray(kHealthyMaster)));
    QVERIFY(r.setupOk);
    QVERIFY(r.diskIsDir);
    QVERIFY(r.failedClean);
    QVERIFY(r.invariantPass);
}

void YtHlsShapedWriteRegressionTest::legacyValidationGuardsRejectEarly()
{
    const QStringList cases{QStringLiteral("empty-shaped"), QStringLiteral("invalid-cap"),
                            QStringLiteral("no-header"), QStringLiteral("malformed-master")};
    for (const QString &name : cases) {
        const QByteArray master = masterFor(name);
        const LegacyResult r = runLegacy(name, shapedFrom(master));
        QVERIFY2(r.setupOk, qPrintable(name));
        QVERIFY2(!r.attempted || r.returnedPath.isEmpty(), qPrintable(name));
        QVERIFY2(r.failedClean || (!r.attempted && r.branch.liveWaiting == 1),
                 qPrintable(name));
        QVERIFY2(!r.branch.cacheEntry, qPrintable(name));
    }
}

void YtHlsShapedWriteRegressionTest::fixedShortWriteFailsClean()
{
    const ProductResult r = runProduct(QStringLiteral("short-write-rlimit"),
                                       QByteArray(kHealthyMaster));
    QVERIFY(r.setupOk);
    QCOMPARE(r.expected.size(), 249);
    expectFailClean(r);
}

void YtHlsShapedWriteRegressionTest::fixedOpenFailFailsClean()
{
    const ProductResult r = runProduct(QStringLiteral("open-fail-directory"),
                                       QByteArray(kHealthyMaster));
    QVERIFY(r.setupOk);
    expectFailClean(r);
}

void YtHlsShapedWriteRegressionTest::fixedHealthyServesCommittedPlaylist()
{
    const ProductResult r = runProduct(QStringLiteral("healthy"),
                                       QByteArray(kHealthyMaster));
    QVERIFY(r.setupOk);
    expectServed(r);
}

void YtHlsShapedWriteRegressionTest::fixedStaleReplacedServesFreshPlaylist()
{
    const ProductResult r = runProduct(QStringLiteral("stale-replaced"),
                                       QByteArray(kHealthyMaster));
    QVERIFY(r.setupOk);
    expectServed(r);
}

void YtHlsShapedWriteRegressionTest::fixedValidationGuardsFailClean()
{
    const QStringList cases{QStringLiteral("empty-shaped"), QStringLiteral("invalid-cap"),
                            QStringLiteral("no-header"), QStringLiteral("malformed-master")};
    for (const QString &name : cases) {
        const ProductResult r = runProduct(name, masterFor(name));
        QVERIFY2(r.setupOk, qPrintable(name));
        QVERIFY2(r.expected.isEmpty(), qPrintable(name));
        expectFailClean(r);
    }
}

void YtHlsShapedWriteRegressionTest::controlsHealthyAndStalePassOnBothArms()
{
    for (const QString &name : {QStringLiteral("healthy"), QStringLiteral("stale-replaced")}) {
        const QByteArray shaped = shapedFrom(QByteArray(kHealthyMaster));
        const LegacyResult legacy = runLegacy(name, shaped);
        QVERIFY2(legacy.setupOk && legacy.invariantPass, qPrintable(name));
        const ProductResult product = runProduct(name, QByteArray(kHealthyMaster));
        QVERIFY2(product.setupOk, qPrintable(name));
        expectServed(product);
    }
}

QTEST_MAIN(YtHlsShapedWriteRegressionTest)
#include "YtHlsShapedWriteRegressionTest.moc"
