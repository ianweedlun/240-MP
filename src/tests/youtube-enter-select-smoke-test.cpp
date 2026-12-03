// End-to-end offscreen gate for the keypad-Enter select path.
//
// A keypad Enter key arrives as Qt::Key_Enter, a different Qt key from
// Qt::Key_Return. The YouTube list views bind QML's convenience handler
// `Keys.onReturnPressed`, which fires for Return only, so the press was
// logged by InputManager as a delivered select and then silently ignored:
// the Player never loaded and the state log never grew a `yt-play` row.
//
// This drives the REAL module router (modules/youtube/views/Root.qml), the
// REAL Subscriptions list view, the REAL Player view and the REAL
// InputManager event filter, over a stub backend whose list load is pending
// ("warm chain active") exactly like the field repro. A real keypad-Enter
// key event goes to the window; the gate asserts the Player is reached
// (`yt-play` in the state log AND the router's Loader sitting on Player.qml,
// with mpv launched exactly once).
//
// Known-bad input is the pre-fix InputManager: with no Enter->Return
// normalization the same keystroke leaves the Loader on Subscriptions.qml,
// writes no `yt-play` row and never calls loadAndPlay.
//
// Arms:
//   1. keypad Enter (Qt::Key_Enter)  -> red before the fix, green after
//   2. main Return (Qt::Key_Return)  -> green on both sides (harness control)
//   3. keypad Enter into a focused TextInput -> no navigation on both sides
#include <QColor>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickView>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <cstdio>

#include "AppCore.h"
#include "input/InputManager.h"

namespace {

constexpr auto kStateLogEnv = "240MP_STATE_LOG";

int g_errors = 0;
void check(bool ok, const char *what)
{
    if (ok)
        std::printf("  ok    %s\n", what);
    else {
        std::printf("  FAIL  %s\n", what);
        ++g_errors;
    }
}

QString g_logPath;

QStringList logLines()
{
    QFile f(g_logPath);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return {};
    return QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
}

int countRows(const QString &prefix)
{
    int n = 0;
    for (const QString &line : logLines())
        if (line.contains(QLatin1Char(' ') + prefix + QLatin1Char(' '))
            || line.endsWith(QLatin1Char(' ') + prefix))
            ++n;
    return n;
}

void spin(int ms)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(2);
    }
    QCoreApplication::processEvents();
}

template <typename Pred>
bool spinUntil(Pred pred, int timeoutMs = 3000)
{
    QElapsedTimer t;
    t.start();
    while (!pred() && t.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(2);
    }
    QCoreApplication::processEvents();
    return pred();
}

// ---- stub backend: pending list load, warm chain in flight, late resolve ----
class StubYoutube : public QObject {
    Q_OBJECT
public:
    bool warmListRequested = false;
    QStringList warmIds;
    int resolveCalls = 0;
    int playerUrlReadyCount = 0;
    QString resolvedVideoId;   // set when the background resolve lands a pair

    Q_INVOKABLE QVariantMap check_subscriptions() { QVariantMap m; m["ok"] = true; m["fileExists"] = true; return m; }
    Q_INVOKABLE QVariantMap check_playlists() { QVariantMap m; m["ok"] = true; m["fileExists"] = true; return m; }
    Q_INVOKABLE QVariantMap check_signin() { QVariantMap m; m["signedIn"] = false; m["hasRefresh"] = false; return m; }

    // The list request lands asynchronously (the real feed is a network/yt-dlp
    // pass), so the gate can press while the list surface is live.
    Q_INVOKABLE void load_subscriptions_feed() {
        QTimer::singleShot(0, this, [this] {
            QVariantList videos;
            QVariantMap v;
            v["videoId"] = QStringLiteral("warmVid1");
            v["url"] = QStringLiteral("https://www.youtube.com/watch?v=warmVid1");
            v["title"] = QStringLiteral("Warm Row One");
            v["channelName"] = QStringLiteral("Warm Channel");
            v["isShort"] = false;
            videos << v;
            emit subscriptionsFeedLoaded(videos);
        });
    }
    Q_INVOKABLE void load_channel_videos(const QString &, bool = false) {}
    Q_INVOKABLE void load_playlist_videos(const QString &, bool = false) {}
    Q_INVOKABLE void loadAccountList(const QString &) {}
    Q_INVOKABLE void loadAccountPlaylistVideos(const QString &) {}

    // The speculative warm pass owns the single in-process resolve. Record the
    // request and leave the pair uncached: the press lands inside the window
    // where Player has to wait for playbackUrlReady.
    Q_INVOKABLE void warmListPlayback(const QStringList &ids, const QString &) {
        warmListRequested = true;
        warmIds = ids;
    }
    Q_INVOKABLE void warmResumePlayback(const QString &) {}
    Q_INVOKABLE void resolvePlayback(const QString &videoId, const QString &) {
        ++resolveCalls;
        // Resolves are ~hundreds of ms in the field; a 250 ms stub keeps the
        // press demonstrably inside the window instead of after it settles.
        QTimer::singleShot(250, this, [this, videoId] {
            ++playerUrlReadyCount;
            resolvedVideoId = videoId;   // the pair is now on hand
            emit playbackUrlReady(videoId);
        });
    }
    Q_INVOKABLE QString cachedPlaybackUrl(const QString &videoId, const QString &) {
        return videoId == resolvedVideoId ? QStringLiteral("https://warm.example/video") : QString();
    }
    Q_INVOKABLE QString cachedPlaybackAudioUrl(const QString &videoId, const QString &) {
        return videoId == resolvedVideoId ? QStringLiteral("https://warm.example/audio") : QString();
    }
    Q_INVOKABLE bool cachedPlaybackSingle(const QString &, const QString &) { return false; }
    Q_INVOKABLE void invalidateCachedUrl(const QString &, const QString &, bool = false) {}
    Q_INVOKABLE void requestSponsorSegments(const QString &) {}
    Q_INVOKABLE bool hasSponsorSegments(const QString &) { return false; }
    Q_INVOKABLE bool sponsorFetchInFlight(const QString &) { return false; }
    Q_INVOKABLE QVariantMap buildPlaybackEdl(const QString &, const QString &, const QVariantMap &) { return {}; }
    Q_INVOKABLE QString ytdlFormatForResolution(const QString &) { return QStringLiteral("best"); }
    Q_INVOKABLE QVariantMap getSavedPosition(const QString &) { QVariantMap m; m["pos"] = 0; return m; }
    Q_INVOKABLE void savePosition(const QString &, int, const QString &, const QString &) {}

    Q_INVOKABLE QVariantList getHistory() const { return {}; }
    Q_INVOKABLE QVariantList getWatchLater() const { return {}; }
    Q_INVOKABLE bool isInWatchLater(const QString &) const { return false; }
    Q_INVOKABLE void addToWatchLater(const QString &, const QString &, const QString &) {}
    Q_INVOKABLE void removeFromWatchLater(const QString &) {}

signals:
    void subscriptionsFeedLoaded(const QVariantList &videos);
    void channelVideosLoaded(const QString &channelId, const QVariantList &videos);
    void playlistVideosLoaded(const QString &playlistId, const QVariantList &videos);
    void accountFeedLoaded(const QVariantList &videos);
    void accountHistoryLoaded(const QVariantList &videos);
    void accountWatchLaterLoaded(const QVariantList &videos);
    void errorOccurred(const QString &message);
    void playbackUrlReady(const QString &videoId);
    void playbackResolveFailed(const QString &videoId, const QString &reason);
    void sponsorReady(const QString &videoId);
};

// ---- stub mpv: records the launch ----
class StubMpv : public QObject {
    Q_OBJECT
public:
    int loadCalls = 0;
    QString lastUrl;
    QStringList keys;

    Q_INVOKABLE void loadAndPlay(const QString &url, float, int, int, const QStringList &,
                     const QStringList &, bool, int, float, const QString &, bool,
                     const QString &, bool, const QStringList &, float, bool,
                     const QStringList &) {
        ++loadCalls;
        lastUrl = url;
    }
    Q_INVOKABLE void sendKey(const QString &key) { keys.append(key); }
    Q_INVOKABLE void sendKeyUp(const QString &) {}
    Q_INVOKABLE void setOscRanges(const QString &) {}

signals:
    void positionChanged(int);
    void durationChanged(int);
    void playbackEnded(int, int, const QString &);
};

class StubRoot : public QObject {
    Q_OBJECT
    Q_PROPERTY(double sh READ sh CONSTANT)
    Q_PROPERTY(double sw READ sw CONSTANT)
    Q_PROPERTY(QString globalFont READ globalFont CONSTANT)
    Q_PROPERTY(QColor surfaceColor READ surfaceColor CONSTANT)
    Q_PROPERTY(QColor primaryColor READ primaryColor CONSTANT)
    Q_PROPERTY(QColor secondaryColor READ secondaryColor CONSTANT)
    Q_PROPERTY(QColor tertiaryColor READ tertiaryColor CONSTANT)
    Q_PROPERTY(QColor accentColor READ accentColor CONSTANT)
    Q_PROPERTY(QVariantMap hints READ hints CONSTANT)
public:
    double sh() const { return 480; }
    double sw() const { return 640; }
    QString globalFont() const { return QStringLiteral("VCR OSD Mono"); }
    QColor surfaceColor() const { return QColor("#101018"); }
    QColor primaryColor() const { return QColor("#e6e6e6"); }
    QColor secondaryColor() const { return QColor("#8a8a9a"); }
    QColor tertiaryColor() const { return QColor("#5a5a6a"); }
    QColor accentColor() const { return QColor("#ffcc00"); }
    QVariantMap hints() const {
        QVariantMap m;
        m["back"] = QStringLiteral("BACK");
        m["navigate"] = QStringLiteral("NAV");
        m["select"] = QStringLiteral("SELECT");
        return m;
    }
};

class StubModule : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString moduleId READ moduleId CONSTANT)
public:
    QString moduleId() const { return QStringLiteral("com.240mp.youtube"); }
};

// The router's Loader is the only child item carrying a `source` property.
QQuickItem *routerLoader(QQuickItem *rootItem)
{
    if (!rootItem)
        return nullptr;
    const auto children = rootItem->findChildren<QQuickItem *>();
    for (QQuickItem *c : children) {
        const QString cls = QString::fromLatin1(c->metaObject()->className());
        if (cls.contains(QLatin1String("Loader")))
            return c;
    }
    return nullptr;
}

QString activeViewFile(QQuickItem *rootItem)
{
    QQuickItem *loader = routerLoader(rootItem);
    if (!loader)
        return QString();
    return loader->property("source").toUrl().fileName();
}

struct Fixture {
    QTemporaryDir dir;
    AppCore core;
    StubYoutube yt;
    StubMpv mpv;
    StubRoot root;
    StubModule module;
    QQuickView view;
    InputManager input;
    QQuickItem *rootItem = nullptr;

    Fixture()
        : core(QString::fromUtf8(MP240_REPO_ROOT), dir.path())
        , input(dir.path(), &core)
    {
        const QString repoRoot = QString::fromUtf8(MP240_REPO_ROOT);
        view.engine()->addImportPath(repoRoot + QStringLiteral("/views"));
        QQmlContext *ctx = view.rootContext();
        ctx->setContextProperty("appCore", QVariant::fromValue(&core));
        ctx->setContextProperty("youtubeBackend", QVariant::fromValue(&yt));
        ctx->setContextProperty("mpvController", QVariant::fromValue(&mpv));
        ctx->setContextProperty("root", QVariant::fromValue(&root));
        ctx->setContextProperty("moduleRoot", QVariant::fromValue(&module));
        ctx->setContextProperty("inputManager", QVariant::fromValue(&input));

        view.setResizeMode(QQuickView::SizeRootObjectToView);
        view.resize(640, 480);
        view.setSource(QUrl::fromLocalFile(repoRoot
                                           + QStringLiteral("/modules/youtube/views/Root.qml")));
        if (view.status() == QQuickView::Error) {
            for (const auto &e : view.errors())
                std::printf("  ERR  Root.qml: %s\n", e.description().toLocal8Bit().constData());
            return;
        }
        view.show();
        view.requestActivate();
        spinUntil([&] { return view.isActive(); }, 1000);
        QCoreApplication::processEvents();
        rootItem = view.rootObject();
        input.setTargetWindow(&view);
    }

    // Walk the real router from the module menu into the video list, the same
    // call the menu's Return handler makes.
    bool openFeed()
    {
        if (!rootItem)
            return false;
        QVariantMap params;
        params["mode"] = QStringLiteral("feed");
        QMetaObject::invokeMethod(rootItem, "navigateTo",
                                  Q_ARG(QVariant, QVariant(QStringLiteral("Subscriptions.qml"))),
                                  Q_ARG(QVariant, QVariant(params)),
                                  Q_ARG(QVariant, QVariant(QVariantMap{})));
        spin(20);
        return activeViewFile(rootItem) == QLatin1String("Subscriptions.qml");
    }

    // Press the way the kernel delivers it: a real key event to the window,
    // which the real app-level InputManager filter sees first.
    void press(Qt::Key key)
    {
        // nativeScanCode 104 = KEY_KPENTER, 36 = KEY_ENTER on a Linux evdev
        // keymap — the same raw codes the field repro saw.
        const quint32 scan = key == Qt::Key_Enter ? 104u : 36u;
        QKeyEvent pressEvent(QEvent::KeyPress, key, Qt::NoModifier, scan, 0, 0, QString(), false);
        QCoreApplication::sendEvent(&view, &pressEvent);
        QCoreApplication::processEvents();
        QKeyEvent releaseEvent(QEvent::KeyRelease, key, Qt::NoModifier, scan, 0, 0, QString(), false);
        QCoreApplication::sendEvent(&view, &releaseEvent);
        QCoreApplication::processEvents();
    }
};

// One arm: boot the module, land on the feed list, press `key` while the warm
// chain is still in flight, then report what the router and the state log saw.
struct ArmResult {
    bool listOpen = false;
    bool warmActiveAtPress = false;
    bool playerLoaded = false;
    bool ytPlayLogged = false;
    int ytPlayRows = 0;
    int selectRows = 0;
    int mpvLoads = 0;
};

ArmResult runArm(Qt::Key key)
{
    ArmResult r;
    Fixture f;
    if (!f.rootItem) {
        std::printf("  ERR  fixture failed to load Root.qml\n");
        return r;
    }
    spin(30);
    r.listOpen = f.openFeed();
    if (!r.listOpen)
        return r;
    // Wait for the feed rows to arrive and the speculative warm pass to start.
    if (!spinUntil([&] { return f.yt.warmListRequested; }))
        return r;
    // The warm chain is live: the list requested the pass and the highlighted
    // row's resolve is still in flight (no pair cached, Player not reached).
    r.warmActiveAtPress = f.yt.warmListRequested && f.yt.resolveCalls > 0
                          && f.yt.playerUrlReadyCount == 0 && f.mpv.loadCalls == 0;
    std::printf("    [warm probe] listPass=%d resolveCalls=%d readyCount=%d mpv=%d\n",
                int(f.yt.warmListRequested), f.yt.resolveCalls, f.yt.playerUrlReadyCount,
                f.mpv.loadCalls);

    const int selectBefore = countRows(QStringLiteral("key"));
    f.press(key);
    spin(700);   // resolve (250 ms) -> ready -> Player's 50 ms start timer

    r.playerLoaded = activeViewFile(f.rootItem) == QLatin1String("Player.qml");
    r.ytPlayRows = countRows(QStringLiteral("yt-play"));
    r.ytPlayLogged = r.ytPlayRows > 0;
    r.mpvLoads = f.mpv.loadCalls;
    // Only the physical press may be logged; the re-delivered Return is
    // app-synthetic and must not add a second decision row.
    r.selectRows = countRows(QStringLiteral("key")) - selectBefore;

    std::printf("    [arm key=0x%x] list=%d warmActive=%d player=%d yt-play=%d mpvLoads=%d selectRows=%d\n",
                int(key), r.listOpen, r.warmActiveAtPress, r.playerLoaded, r.ytPlayRows,
                r.mpvLoads, r.selectRows);
    return r;
}

// Control arm: a focused editable text field keeps the keypad key untouched,
// so the list must not navigate.
void textFieldControl()
{
    Fixture f;
    if (!f.rootItem) {
        check(false, "text-control: fixture loads");
        return;
    }
    spin(30);
    check(f.openFeed(), "text-control: feed list open");
    check(spinUntil([&] { return f.yt.warmListRequested; }), "text-control: list warming");

    QQmlComponent fieldComp(f.view.engine());
    fieldComp.setData("import QtQuick\nTextInput { objectName: \"probeText\"; width: 200; height: 40 }",
                      QUrl(QStringLiteral("qrc:/probeTextInput.qml")));
    QObject *field = fieldComp.create(f.view.rootContext());
    check(field != nullptr, "text-control: TextInput built");
    if (!field)
        return;
    auto *fieldItem = qobject_cast<QQuickItem *>(field);
    if (fieldItem) {
        fieldItem->setParentItem(f.view.contentItem());
        fieldItem->setFocus(true);
        fieldItem->forceActiveFocus();
    }
    spin(30);
    if (!fieldItem || !fieldItem->hasActiveFocus()) {
        // The control's verdict only means something when the field really
        // owns focus; on a platform that refuses activation the unit-level
        // control in input-manager-telemetry still covers this arm.
        std::printf("  skip  text-control: platform did not grant active focus\n");
        delete field;
        return;
    }
    check(QGuiApplication::focusObject() == field, "text-control: TextInput owns focus");

    f.press(Qt::Key_Enter);
    spin(150);

    check(activeViewFile(f.rootItem) == QLatin1String("Subscriptions.qml"),
          "text-control: keypad Enter does not navigate out of the list");
    check(countRows(QStringLiteral("yt-play")) == 0, "text-control: no yt-play row");
    check(f.mpv.loadCalls == 0, "text-control: mpv never launched");
    delete field;
}

} // namespace

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QTemporaryDir logDir;
    g_logPath = logDir.path() + QStringLiteral("/state.log");
    qputenv(kStateLogEnv, g_logPath.toUtf8());

    QGuiApplication app(argc, argv);

    std::printf("== ARM 1: keypad Enter while the warm chain is active ==\n");
    {
        const ArmResult r = runArm(Qt::Key_Enter);
        check(r.listOpen, "keypad: feed list rendered");
        check(r.warmActiveAtPress, "keypad: press lands inside the warm window");
        check(r.ytPlayLogged, "keypad: state log gained a yt-play row");
        check(r.ytPlayRows == 1, "keypad: exactly one yt-play row (no double activation)");
        check(r.playerLoaded, "keypad: router Loader reached Player.qml");
        check(r.mpvLoads == 1, "keypad: mpv launched exactly once");
        check(r.selectRows == 1, "keypad: exactly one delivered-select row for one press");
    }

    std::printf("== ARM 2: main Return (harness control, green on both sides) ==\n");
    {
        QFile::remove(g_logPath);
        const ArmResult r = runArm(Qt::Key_Return);
        check(r.listOpen, "return: feed list rendered");
        check(r.ytPlayLogged, "return: state log gained a yt-play row");
        check(r.playerLoaded, "return: router Loader reached Player.qml");
        check(r.mpvLoads == 1, "return: mpv launched exactly once");
    }

    std::printf("== ARM 3: keypad Enter with a focused TextInput (control) ==\n");
    {
        QFile::remove(g_logPath);
        textFieldControl();
    }

    std::printf("%s (%d failure(s))\n",
                g_errors == 0 ? "YOUTUBE ENTER-SELECT OK" : "YOUTUBE ENTER-SELECT FAILED",
                g_errors);
    return g_errors == 0 ? 0 : 1;
}

#include "youtube-enter-select-smoke-test.moc"
