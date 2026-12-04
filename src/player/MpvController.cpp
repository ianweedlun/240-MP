#include "MpvController.h"
#include "../AppCore.h"
#include "../util/MpvLocator.h"
#include "../util/MpvBasicOptions.h"
#include "../util/MpvInstancePaths.h"
#include "../util/AutoFit.h"
#include "../util/DisplayHandoff.h"
#include "../util/FontconfigOverride.h"
#include <QCoreApplication>
#include <QGuiApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QProcessEnvironment>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QDateTime>
#include <QRegularExpression>
#include <QDebug>
#include <atomic>

// Per-process construction sequence for the instance token (T2, issue #111):
// the pid separates app processes; the sequence separates multiple controllers
// inside one process (test rigs construct several). Starts at 1.
static std::atomic_int g_mpvInstanceSeq{0};

// Held-key repeat cadence (#124) — mirrors InputManager's kRepeatDelayMs /
// kRepeatIntervalMs so the synthesized gamepad/remap path and the raw remote
// path produce the identical tick stream the SeekHoldPolicy coalescing was
// tuned for (one accumulated seek per 4 ticks @ 100 ms = 400 ms).
static constexpr int kHoldRepeatDelayMs    = 400;
static constexpr int kHoldRepeatIntervalMs = 100;
// Auto Fit: the per-file content-aspect read races a cold network stream (Plex
// transcode answers "property unavailable" until a frame decodes). Poll it until
// it answers, then stop: 10 s of headroom at 150 ms, far past the 2-3 s a cold
// transcode start measures on the Pi, and two orders of magnitude cheaper than
// one frame of decode.
static constexpr int kFitAspectRetries     = 66;
static constexpr int kFitAspectRetryMs     = 150;
static constexpr int kHoldEndGraceMs       = 250;   // #133: max gap between a release and the next press

// MPV-IPC-READLINE-UNBOUNDED: mpv event lines are small. 64 KiB is ample
// headroom while bounding QIODevice's read buffer against an unterminated peer
// line, which otherwise grows 1:1 with the bytes written.
static constexpr qint64 kMaxIpcLineBytes = 64 * 1024;

MpvController::MpvController(const QString &appRoot, const QString &dataRoot,
                             AppCore *appCore, DisplayHandoff *handoff,
                             QObject *parent)
    : QObject(parent)
    , m_appCore(appCore)
    , m_handoff(handoff)
    , m_appRoot(appRoot)
    , m_dataRoot(dataRoot)
{
    // Per-instance temp paths — never the old fixed names: two concurrent
    // instances (or lab harnesses) used to collide on the shared socket, and
    // mpv unlinks+rebinds an existing path, stealing the other instance's IPC.
    const mpvipc::InstancePaths paths = mpvipc::makeInstancePaths(
        QDir::tempPath(), QCoreApplication::applicationPid(),
        g_mpvInstanceSeq.fetch_add(1) + 1);
    m_socketPath    = paths.socket;
    m_inputConfPath = paths.inputConf;
    m_logFilePath   = paths.log;
    m_subInfoPath   = paths.subInfo;

    // Discovery contract: one unconditional line per instance. Harnesses and
    // tooling parse this instead of guessing a shared path.
    qInfo("[MpvController] instance paths: socket=%s log=%s ipc=%s",
          qPrintable(paths.ipcUsable ? m_socketPath : QStringLiteral("disabled")),
          qPrintable(m_logFilePath),
          paths.ipcUsable ? "enabled" : "disabled");
    if (!paths.ipcUsable) {
        // Fail safe, never relocate: a shorter-directory fallback would break
        // discovery and silently change the padded-TMPDIR regression arm.
        // Playback continues without IPC; quit goes through forceStop.
        qWarning("[MpvController] IPC socket path exceeds sun_path limit "
                 "(%d > %d bytes): %s — running without IPC",
                 paths.rejectedLen, mpvipc::sunPathLimit(),
                 qPrintable(paths.rejectedSocket));
    }

    m_videoProfile = detectVideoProfile();
    qInfo("[MpvController] video profile: %s",
          m_videoProfile == VideoProfile::Pi4       ? "Pi 4 — drm + drm-copy,v4l2m2m-copy"
        : m_videoProfile == VideoProfile::Pi3       ? "Pi 3 — gpu/drm + v4l2m2m (zero-copy)"
        : m_videoProfile == VideoProfile::PiFullKms ? "Pi 5 (Full KMS) — drm + auto-safe"
                                                    : "generic");

    QFile f(m_inputConfPath);
    if (f.open(QFile::WriteOnly | QFile::Text)) {
        f.write("ESC quit\n");
        f.write("BS quit\n");
        f.write("ENTER cycle pause\n");
        // Horizontal seek steps for the native/physical-keyboard path. The
        // app's own key paths (QML and direct IPC) shape seeks through
        // SeekHoldPolicy with the same steps; held directions never reach mpv
        // as repeated keypresses. UP/DOWN stay UNBOUND here: the lua forced
        // bindings (mpv_osc/open_menu_up|down) own them on every path — #128
        // restored the OSC menu after an unrequested ±60 s repurposing.
        f.write("RIGHT seek 10 relative+exact\n");
        f.write("LEFT seek -10 relative+exact\n");
        f.close();
    }

    m_hasMpvOscScript     = QFile::exists(m_appRoot + "/scripts/mpv-osc.lua");
    m_hasAmbientOscScript = QFile::exists(m_appRoot + "/scripts/mpv-osc-ambient.lua");
    m_hasMediaKeysScript  = QFile::exists(m_appRoot + "/scripts/mpv-media-keys.lua");
    m_hasChannelOsdScript = QFile::exists(m_appRoot + "/scripts/mpv-osd-channel.lua");
    qDebug("[MpvController] channel banner script: %s",
           m_hasChannelOsdScript ? "found" : "NOT FOUND");

    m_ipc = new QLocalSocket(this);
    // Bound the read side: without this, a peer that never sends a newline
    // grows the socket buffer without limit and starves the GUI thread on the
    // eventual parse. Oversize input is rejected in onIpcReadyRead().
    m_ipc->setReadBufferSize(kMaxIpcLineBytes);
    connect(m_ipc, &QLocalSocket::connected, this, [this] {
        m_connectTimer->stop();
        m_lastIpcEventMs = QDateTime::currentMSecsSinceEpoch();
        m_watchdogTimer->start();
        sendCommand({"observe_property", 1, "time-pos"});
        sendCommand({"observe_property", 2, "duration"});
        sendCommand({"observe_property", 3, "playlist-pos"});
        sendCommand({"observe_property", 4, "pause"});
        sendCommand({"observe_property", 5, "volume"});
        // Auto Fit: the content aspect MUST be observed, not just read once.
        // The one-shot get_property below (request_id 9003, fired at
        // video-reconfig) can answer "property unavailable" when a network
        // stream has not decoded its first frame yet — every cold Plex
        // transcode start does exactly that. Without this observer the
        // property-change handler for video-params/aspect (onIpcReadyRead) was
        // never triggered by anything, so a failed read left the whole file
        // unfitted: mpv's un-zoomed geometry (720x404 centred as 720x360 with
        // bars, DAR 2.0) instead of the fitted crop, until the user backed out
        // and played the title again, which started a warm session. Observed
        // on the Pi 2026-12-03 on S1E3 of a show, 12 times in one evening.
        sendCommand({"observe_property", 6, "video-params/aspect"});
        // mpv is pinned at 100 on purpose (#34): the system mixer is the single
        // loudness authority, so writing mpv's own volume as well would attenuate
        // twice (50% app x 50% mpv = 25% out). The bar is drawn from the app's
        // number via showVolumeOsd(), never from this property.
        sendCommand({"set_property", "volume", 100});

        // Auto Fit watch wires: one-shot reads for the output DISPLAY size
        // (get_property + top-level integer request_id; request_id is an echo
        // field, and display-width/display-height are the only properties that
        // report the target area — width/height are the source decode size),
        // plus the per-file content-aspect read, which lives in onIpcReadyRead's
        // playback-restart handler (see there for why). Replies carry
        // error:"success" on OK (mpv 0.38+).
        if (autoFitEnabled()) {
            // Fit target. The DRM path (vo=drm, the Pi) has NO windowing backend:
            // mpv's display-width/display-height IPC read answers 'property
            // unavailable' there, so seed from the app's startup display
            // enumeration (QScreen = the KMS plane vo=drm draws to); the mpv
            // read is kept only as the desktop-VO fallback.
            const QSize geo = m_appCore ? m_appCore->displayGeometry() : QSize();
            if (geo.width() > 0 && geo.height() > 0) {
                m_windowW = geo.width(); m_windowH = geo.height();
                m_windowAspect = m_windowW / m_windowH;
                qInfo("[MpvController] auto-fit: display size from app (%dx%d px, aspect %.3f)",
                      geo.width(), geo.height(), m_windowAspect);
            } else {
                sendCommand({"get_property", "display-width"}, 9001);
                sendCommand({"get_property", "display-height"}, 9002);
            }
        }

        const QString num  = m_pendingOsd.value("number").toString();
        const QString name = m_pendingOsd.value("name").toString();
        if ((!num.isEmpty() || !name.isEmpty()) && m_hasChannelOsdScript) {
            qDebug("[MpvController] channel banner sent: %s %s",
                   qPrintable(num), qPrintable(name));
            sendCommand({"script-message", "240mp-osd-channel", num, name,
                         QString::number(m_pendingOsd.value("seconds", 1.5).toDouble(), 'f', 2),
                         QString::number(m_pendingOsd.value("offsetX", 0.0).toDouble(), 'f', 4),
                         QString::number(m_pendingOsd.value("offsetY", 0.0).toDouble(), 'f', 4),
                         m_pendingOsd.value("font").toString(),
                         m_pendingOsd.value("color").toString()});
            m_pendingOsd.clear();
        }
    });
    connect(m_ipc, &QLocalSocket::readyRead, this, &MpvController::onIpcReadyRead);

    m_seekFlushTimer = new QTimer(this);
    m_seekFlushTimer->setSingleShot(true);
    m_seekFlushTimer->setInterval(SeekHoldPolicy::kCoalesceFlushMs);
    connect(m_seekFlushTimer, &QTimer::timeout, this, &MpvController::onSeekFlush);
    // Auto Fit fast path: if the per-file aspect read answers "property
    // unavailable" (a cold transcode has decoded nothing yet) re-ask on this
    // timer; observe_property 6 covers anything slower than the retry budget.
    m_fitAspectRetryTimer = new QTimer(this);
    m_fitAspectRetryTimer->setSingleShot(true);
    m_fitAspectRetryTimer->setInterval(kFitAspectRetryMs);
    connect(m_fitAspectRetryTimer, &QTimer::timeout, this, [this]() {
        sendCommand({"get_property", "video-params/aspect"}, 9003);
    });
    // Held-key repeat synthesis (#124): one single-shot timer per shaped
    // direction, restarted at the tick interval after every fire. Created
    // stopped; sendKey arms them on the first keydown of a hold.
    m_rightHoldTimer = new QTimer(this);
    m_rightHoldTimer->setSingleShot(true);
    connect(m_rightHoldTimer, &QTimer::timeout, this, &MpvController::onHoldRepeatTick);
    m_leftHoldTimer = new QTimer(this);
    m_leftHoldTimer->setSingleShot(true);
    connect(m_leftHoldTimer, &QTimer::timeout, this, &MpvController::onHoldRepeatTick);
    // #133: the owner's remote autorepeats as discrete press/release PAIRS,
    // not one sustained keydown. A release between every repeat was ending the
    // hold (sendKeyUp cleared m_*Held + stopped the timer), so each pair
    // rebuilt it and the ramp reset to 1x -> the 1x<->2x flap, never 4x. A
    // release now only arms a short grace window; a keydown arriving within it
    // continues the hold instead of restarting it, and the grace fires the real
    // release only after the pair stream has genuinely stopped.
    m_holdEndGraceTimer = new QTimer(this);
    m_holdEndGraceTimer->setSingleShot(true);
    m_holdEndGraceTimer->setInterval(kHoldEndGraceMs);
    connect(m_holdEndGraceTimer, &QTimer::timeout, this, &MpvController::onHoldEndGrace);
    m_connectTimer = new QTimer(this);
    m_connectTimer->setInterval(100);
    connect(m_connectTimer, &QTimer::timeout, this, &MpvController::tryConnectIpc);

    // Watchdog: fires every 10 s; logs a warning if no IPC time-pos event has
    // arrived for 30 s while connected — strong indicator of a playback freeze.
    // Exempt while paused: time-pos is legitimately silent then (a long pause is
    // a normal state now that the screen saver runs over it), and the unpause
    // property-change event refreshes m_lastIpcEventMs so the 30 s window
    // restarts fresh on resume.
    m_watchdogTimer = new QTimer(this);
    m_watchdogTimer->setInterval(10000);
    connect(m_watchdogTimer, &QTimer::timeout, this, [this] {
        if (m_ipc->state() != QLocalSocket::ConnectedState || m_paused) return;
        qint64 silenceMs = QDateTime::currentMSecsSinceEpoch() - m_lastIpcEventMs;
        if (silenceMs > 30000) {
            qWarning("[MpvController] WATCHDOG: no IPC time-pos event for %lld s — possible freeze",
                     silenceMs / 1000);
            emit playbackStalled(int(silenceMs / 1000));
        }
    });
}

MpvController::~MpvController() {
    if (m_process && m_process->state() != QProcess::NotRunning) {
        m_process->terminate();
        if (!m_process->waitForFinished(2000)) {
            m_process->kill();
            m_process->waitForFinished(500);
        }
    }
    // Quitting mid-playback on a headless Pi used to leave the VT switched away
    // and DRM master dropped — a black screen or a stray text console. Restore
    // synchronously here: terminate() above has already released mpv's hold on
    // the device, and we're exiting, so there's no point deferring 200 ms.
    // A no-op if mpv wasn't holding the screen (any platform, any mode).
    if (m_handoff)
        m_handoff->releaseNow(QLatin1String(kHandoffOwner));
}

void MpvController::setOscRanges(const QString &ranges)
{
    m_oscRanges = ranges;
}

QStringList MpvController::extraArgsForLocalHls(const QString &url)
{
    // A local HLS master written by the YouTube resolver references https
    // variants. ffmpeg's whitelist for a file:// top-level URL is only
    // file,crypto,data, so every variant is rejected and mpv reports
    // "No video or audio streams selected" -> Player.qml shows launch-failed.
    // mpv's key/value parser needs the list bracketed (mpv issue #9912).
    if (!url.startsWith(QLatin1Char('/')) || !url.endsWith(QLatin1String(".m3u8")))
        return {};
    return { QStringLiteral("--demuxer-lavf-o=protocol_whitelist=[file,crypto,data,http,https,tcp,tls]") };
}

void MpvController::loadAndPlay(const QString &url, float startSeconds,
                                 int audioTrack, int subTrack,
                                 const QStringList &subFiles,
                                 const QStringList &subLangs, bool loop,
                                 int playlistStart, float transcodeOffsetSec,
                                 const QString &plexToken, bool muteAudio,
                                 const QString &oscMode, bool shuffle,
                                 const QStringList &subTitles, float imageDurationSec,
                                 bool imageContent, const QStringList &extraArgs, const QString &jellyfinToken,
                                 const QStringList &extraUrls) {
    // Consume the SponsorBlock hint here (not deeper in the body) so an early
    // return can never leak it into the next, non-YouTube launch.
    const QString sbRanges = m_oscRanges;
    m_oscRanges.clear();
    // A new launch starts with no hold state carried over.
    resetSeekHold();
    // RES-01: a quit intent belongs to exactly one playback session. Clear it
    // here so a stale flag can't clear a saved marker on the NEXT video.
    if (m_userStopIntent) {
        m_userStopIntent = false;
        emit userStopIntentChanged();
    }
    if (m_process) {
        m_process->disconnect();
        if (m_process->state() != QProcess::NotRunning) {
            m_process->terminate();
            if (!m_process->waitForFinished(1000)) {
                m_process->kill();
                m_process->waitForFinished(500);
            }
        }
        m_process->deleteLater();
        m_process = nullptr;
    }
    m_watchdogTimer->stop();
    m_ipc->abort();
    if (!m_socketPath.isEmpty())
        QFile::remove(m_socketPath);
    m_position    = 0;
    m_duration    = 0;
    m_playlistPos = -1;
    m_paused      = false;
    m_lastEndFileReason.clear();
    m_pendingStartClear = false;

    // Bundled sibling first, then PATH — see util/MpvLocator.h. Shared with the
    // audio-only spawners so a bundled-mpv or user-drop-in change lands in one
    // place.
    const QString bin = mpvbin::locate();
    if (bin.isEmpty()) {
        qWarning("[MpvController] mpv not found (no bundled sibling, none on PATH)");
        QTimer::singleShot(0, this, [this]() {
            emit playbackEnded(0, 0, QStringLiteral("stopped"));
        });
        return;
    }

    const bool hasOscScript = (oscMode == "ambient") ? m_hasAmbientOscScript : m_hasMpvOscScript;
    const QString oscScript = m_appRoot + "/scripts/" + ((oscMode == "ambient") ? "mpv-osc-ambient.lua" : "mpv-osc.lua");

    // Stamp the log file so each session is identifiable when tailing over SSH.
    // Owner-only perms: mpv logs its command line (incl. auth headers) at verbose
    // level into --log-file, and it truncates rather than recreates the file — so
    // permissions set here survive the mpv session.
    {
        QFile lf(m_logFilePath);
        if (lf.open(QFile::Append | QFile::Text)) {
            lf.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
            QString safeUrl = url;
            safeUrl.replace(QRegularExpression("Api[_-]?Key=[^&\\s]+", QRegularExpression::CaseInsensitiveOption), "ApiKey=REDACTED");
            safeUrl.replace(QRegularExpression("X-Plex-Token[=:][^&\\s]+"), "X-Plex-Token=REDACTED");
            safeUrl.replace(QRegularExpression("Token=\"[^\"]+\""), "Token=\"REDACTED\"");
            lf.write(QString("\n=== 240-MP session start %1 ===\n    url: %2\n\n")
                         .arg(QDateTime::currentDateTime().toString(Qt::ISODate))
                         .arg(safeUrl)
                         .toUtf8());
        }
    }

    QStringList args;
    args << url;
    // Local HLS masters (YouTube live/post_live) carry remote variants. Without
    // this the ffmpeg demuxer rejects every variant and the player reports
    // launch-failed — the exact CRT failure this gate reproduces.
    args << extraArgsForLocalHls(url);
    // Additional playlist entries, straight after the primary url — mpv builds its
    // playlist from every non-option argument. These must be absolute paths or URLs
    // (so they can't be mistaken for flags); pass mpv options via extraArgs instead.
    args << extraUrls;
    // IPC is omitted entirely when the per-instance socket path exceeded
    // sun_path (T2): mpv plays on without a socket, quit goes through forceStop.
    if (!m_socketPath.isEmpty())
        args << QString("--input-ipc-server=%1").arg(m_socketPath);
    args << QString("--log-file=%1").arg(m_logFilePath)
         << (hasOscScript ? "--osc=no" : "--osc=yes")
         << "--osd-level=0"
         // mpv 0.40 renamed --stats to --load-stats-overlay and flipped its
         // default from no to yes: without this the playback-stats overlay
         // (frame timings, A-V drift, cache state) paints on the CRT and
         // spams the relayed log with a line per second. Release truth = off;
         // a lab harness that wants the stats signal passes the flag itself.
         << "--load-stats-overlay=no";

    // 240mp-level basic mpv knobs (see MpvBasicOptions.h): appended as CLI
    // options, so they win over the user's ~/.config/mpv/mpv.conf by mpv's own
    // The four basic knobs now live in the user's mpv.conf itself: the Settings
    // menu reads and writes that file directly (mpvopts), so there is nothing
    // to append here — the file is read fresh by mpv at each spawn.

    if (hasOscScript)
        args << QString("--script=%1").arg(oscScript);

    // Media-key handling + themed volume bar — loaded for every mode so HID
    // media keys work anytime mpv is playing, not just inside a given module.
    if (m_hasMediaKeysScript)
        args << QString("--script=%1").arg(m_appRoot + "/scripts/mpv-media-keys.lua");

    if (m_hasChannelOsdScript)
        args << QString("--script=%1").arg(m_appRoot + "/scripts/mpv-osd-channel.lua");

    {
        const QString fontsDir = m_appRoot + "/assets/fonts";
        if (QFileInfo::exists(fontsDir))
            args << QString("--sub-fonts-dir=%1").arg(fontsDir);
    }

    // Screen saver Lua script — only loaded when the user has opted in via the
    // screensaver_timeout setting (a positive number of seconds; "OFF" parses
    // to 0 and disables). The timeout reaches the script via scriptOpts below.
    int screensaverTimeout = 0;
    if (m_appCore) {
        const int n = m_appCore->get_setting(QString(), "screensaver_timeout").toString().toInt();
        const QString ssScript = m_appRoot + "/scripts/mpv-screensaver.lua";
        if (n > 0 && QFile::exists(ssScript)) {
            screensaverTimeout = n;
            args << QString("--script=%1").arg(ssScript);
        }
    }

    // Still-image playback only: mpv's KMS output (--vo=drm) won't repaint the
    // primary plane between two consecutive same-size/format stills, so a photo
    // playlist freezes on the first frame while the clock advances. This script
    // nudges a render-affecting property on each playlist advance to force a
    // page-flip. Loaded only for image content, so video playback is untouched.
    if (imageContent) {
        const QString slideshowScript = m_appRoot + "/scripts/mpv-slideshow-redraw.lua";
        if (QFile::exists(slideshowScript))
            args << QString("--script=%1").arg(slideshowScript);
    }

    if (playlistStart >= 0)
        args << QString("--playlist-start=%1").arg(playlistStart);
    if (startSeconds > 0.5f) {
        args << QString("--start=%1").arg(double(startSeconds), 0, 'f', 3);
        m_pendingStartClear = true;
    }
    if (audioTrack > 0)
        args << QString("--aid=%1").arg(audioTrack);
    for (const QString &sf : subFiles)
        args << QString("--sub-file=%1").arg(sf);
    if (subTrack > 0)
        args << QString("--sid=%1").arg(subTrack);
    else if (subTrack < -1)
        // subs disabled or provided via transcode
        args << QStringLiteral("--sid=no");
    else if (subTrack == -1)
        // forced subs only
        args << QStringLiteral("--subs-with-matching-audio=forced") << QStringLiteral("--subs-fallback-forced=always");
    else if (subTrack == 0) {
        // Always display subs, even if the audio and subtitle languages match
        args << QStringLiteral("--subs-with-matching-audio=yes") << QStringLiteral("--subs-fallback=yes");
        if (subFiles.isEmpty())
            // use embedded or auto-matched sub
            args << QStringLiteral("--sid=auto");
    }
    // else: external sub(s) loaded, subTrack==0 → mpv auto-selects first loaded sub
    if (!subLangs.isEmpty())
        args << QString("--slang=%1").arg(subLangs.join(QStringLiteral(",")));

    // mpv's ytdl_hook (when a caller explicitly opts in via --ytdl in
    // extraArgs) uses whatever yt-dlp is on the global PATH; the app no longer
    // manages or locates a yt-dlp copy of its own (NEG-01 removed every
    // yt-dlp dependency). The hook stays default-off below so Plex/Jellyfin
    // HTTP playback is never intercepted.
    bool ytdlEnabled = false;
    for (const QString &a : extraArgs) {
        if (a == QLatin1String("--ytdl") || a.startsWith(QLatin1String("--ytdl=")))
            ytdlEnabled = true;
    }

    QStringList scriptOpts;
    if (transcodeOffsetSec > 0.5f)
        scriptOpts << QString("transcode-offset=%1").arg(double(transcodeOffsetSec), 0, 'f', 3);
    if (screensaverTimeout > 0)
        scriptOpts << QString("screensaver_timeout=%1").arg(screensaverTimeout);
    // Tell the OSC scripts to hide their FILL button on decode paths where
    // --panscan would blank the video (Pi 3 overlay path, 1080p Playback ON).
    if (cropUnavailable())
        scriptOpts << QStringLiteral("hide-crop=1");

    // Hand the OSC a map of external sub-file URL -> friendly track name so it can show
    // the real subtitle name. mpv otherwise titles an external sub from its URL basename
    // (e.g. "Stream.srt" for Jellyfin sidecars). Purely cosmetic — it does not affect
    // which sub mpv loads or selects.
    QFile::remove(m_subInfoPath);
    if (!subTitles.isEmpty() && subTitles.size() == subFiles.size()) {
        QJsonObject info;
        for (int i = 0; i < subFiles.size(); ++i) {
            if (!subTitles[i].isEmpty())
                info.insert(subFiles[i], subTitles[i]);
        }
        QFile sf(m_subInfoPath);
        if (!info.isEmpty() && sf.open(QFile::WriteOnly | QFile::Truncate)) {
            sf.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
            sf.write(QJsonDocument(info).toJson(QJsonDocument::Compact));
            sf.close();
            // Path is comma- and space-free, so it is safe in the script-opts list.
            scriptOpts << QString("subinfo-file=%1").arg(m_subInfoPath);
        }
    }
    // SponsorBlock segment hints for the OSC (set by the YouTube Player right
    // before this launch; consumed once so other modules never inherit them).
    if (!sbRanges.isEmpty() && !sbRanges.contains(QLatin1Char(',')))
        scriptOpts << QStringLiteral("sb-ranges=%1").arg(sbRanges);
    if (!scriptOpts.isEmpty())
        args << QString("--script-opts=%1").arg(scriptOpts.join(QStringLiteral(",")));

    if (loop)
        args << QStringLiteral("--loop-playlist=inf");
    if (shuffle)
        args << QStringLiteral("--shuffle");
    // How long a still image is shown before mpv advances (or EOFs back to the
    // menu). Global for the launch, so it covers every image in a mixed playlist;
    // mpv ignores it for video and animated formats.
    if (imageDurationSec > 0.0f)
        args << QString("--image-display-duration=%1").arg(double(imageDurationSec), 0, 'f', 1);
    if (muteAudio)
        args << QStringLiteral("--no-audio");
    // See ytdlEnabled above: default the hook off unless the caller opted in.
    if (!ytdlEnabled)
        args << QStringLiteral("--ytdl=no");
    args << extraArgs;
    if (!plexToken.isEmpty()) {
        args << QString("--http-header-fields=X-Plex-Token:%1").arg(plexToken);
    }
    if (!jellyfinToken.isEmpty()) {
        args << QString("--http-header-fields=Authorization:MediaBrowser Token=\"%1\"").arg(jellyfinToken);
    }

    // plex.direct certs are Let's Encrypt-signed but ffmpeg's bundled CA bundle
    // may not trust the full chain (same reason Qt needs ignoreSslErrors for these
    // hosts). Disable TLS verification only for plex.direct playback URLs.
    if (QUrl(url).host().endsWith(QStringLiteral(".plex.direct")))
        args << QStringLiteral("--tls-verify=no");

    // Auto Fit is NOT decided here: stream geometry (YouTube, Plex, Jellyfin)
    // is unknown at launch, so the fit is applied per load through IPC once mpv
    // reports window + content geometry — see the "video-params/aspect"
    // observer in onIpcReadyRead and applyAutoFit(). The OSC FILL button still
    // toggles live, and hide-crop=1 (set below) hides it on crop-incapable
    // decode paths.

    // Video Levels: the RGB range mpv converts YUV into. Emitted only when the
    // user has overridden it, so "Auto" leaves both mpv's own default and
    // anything in their mpv.conf untouched. Sits before appendVideoArgs so an
    // explicit --video-output-levels inside the mpv_video_args override still
    // wins (later on the command line).
    const QString outputLevels = videoOutputLevels();
    if (!outputLevels.isEmpty())
        args << QStringLiteral("--video-output-levels=%1").arg(outputLevels);

    m_process = new QProcess(this);
    m_process->setProcessChannelMode(QProcess::MergedChannels);
    connect(m_process,
            QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, &MpvController::onProcessFinished);
    connect(m_process, &QProcess::readyRead, this, [this]() {
        const QByteArray out = m_process->readAll();
        if (!out.isEmpty())
            qWarning("[mpv] %s", out.trimmed().constData());
    });
    // FailedToStart is the one process error Qt does NOT follow with finished():
    // locate() succeeded but the spawn itself failed (exec-format error, missing
    // libs, ENOENT race, non-executable file). Without this handler the Player
    // view waits for a playbackEnded that never comes (issue #110). Mirror the
    // missing-bin / handoff-refusal bail-outs above: tear down, then a deferred
    // synthetic end with reason "failed" — the views already branch on it.
    // Other error kinds (Crashed, ...) still deliver finished() and stay on the
    // normal onProcessFinished path.
    connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError err) {
        if (err != QProcess::FailedToStart) return;
        qWarning("[MpvController] mpv failed to start: %s — synthetic playbackEnded(failed)",
                 qPrintable(m_process->errorString()));
        m_connectTimer->stop();
        m_watchdogTimer->stop();
        m_ipc->abort();
        QFile::remove(m_socketPath);
        if (m_headlessMode) {
            // acquire() may have handed us the display before start() failed.
            // mpv never ran, so there is no pending KMS commit to defer for —
            // releaseNow is a no-op when we don't hold the screen.
            if (m_handoff) m_handoff->releaseNow(QLatin1String(kHandoffOwner));
            m_headlessMode = false;
        }
        m_process->deleteLater();
        m_process = nullptr;
        QTimer::singleShot(0, this, [this]() {
            emit playbackEnded(0, 0, QStringLiteral("failed"));
        });
    });

    m_headlessMode = DisplayHandoff::isHeadless();
    if (m_headlessMode) {
        {
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert("APP_ROOT", m_appRoot);
#ifdef Q_OS_LINUX
            const QString fcConf = fcoverride::write(m_appRoot + "/assets/fonts");
            if (!fcConf.isEmpty())
                env.insert("FONTCONFIG_FILE", fcConf);
#endif
            m_process->setProcessEnvironment(env);
        }

        if (m_handoff && m_handoff->isHeldBy(QLatin1String(kHandoffOwner))) {
            // loadAndPlay called while already in headless mode (e.g. rapid
            // double call from Plex Player). The hand-off already holds Qt's
            // real VT — do NOT acquire again, which would overwrite it with the
            // free VT we are currently on. The old mpv was terminated above;
            // just launch the replacement directly.
            args << QString("--input-conf=%1").arg(m_inputConfPath)
                 << "--video-sync=audio";
            appendVideoArgs(args);
            args << "--no-input-terminal";
            m_process->start(bin, args);
            m_connectTimer->start();
            return;
        }

        // First entry into headless mode: hand the display to mpv. The VT/DRM
        // ordering that makes this work lives in DisplayHandoff::acquire().
        //
        // mpv deliberately does not check savedStateValid() here — playback has
        // always proceeded even when the CRTC state couldn't be captured.
        //
        // A refusal (-1) means another subsystem already owns the screen — e.g. a
        // takeover script is running and an NFC tap asked for playback. Launching
        // anyway would put mpv on a display it does not own, and its later release
        // would be rejected as an owner mismatch. Bail out the same way a missing
        // mpv binary does, with a deferred synthetic end so the caller's Player
        // view doesn't sit there waiting for a signal that never comes.
        if (m_handoff && m_handoff->acquire(QLatin1String(kHandoffOwner)) < 0) {
            qWarning("[MpvController] Cannot start playback: %s has the screen",
                     qPrintable(m_handoff->currentOwner()));
            m_headlessMode = false;
            m_process->deleteLater();
            m_process = nullptr;
            QTimer::singleShot(0, this, [this]() {
                emit playbackEnded(0, 0, QStringLiteral("failed"));
            });
            return;
        }

        args << QString("--input-conf=%1").arg(m_inputConfPath)
             << "--video-sync=audio";
        appendVideoArgs(args);
        args << "--no-input-terminal";
        m_process->start(bin, args);
        m_connectTimer->start();
    } else {
        // Desktop: X11 or Wayland compositor present.
        // Prefer X11/Xwayland for mpv — the Wayland VO stalls waiting for
        // wl_surface frame-done callbacks from labwc (the Pi compositor). But
        // only strip WAYLAND_DISPLAY when there is a DISPLAY to fall back to:
        // on a pure-Wayland session with no Xwayland DISPLAY exported to us
        // (e.g. the Steam Deck's KDE session launched from the file manager),
        // removing it would leave mpv with no output at all and it exits
        // instantly. In that case keep Wayland so mpv can open a window.
        // --no-native-fs avoids macOS Space-transition delays that can
        // prevent early OSD renders from appearing.
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("APP_ROOT", m_appRoot);
        if (!qEnvironmentVariable("DISPLAY").trimmed().isEmpty())
            env.remove("WAYLAND_DISPLAY");
#ifdef Q_OS_LINUX
        const QString fcConf = fcoverride::write(m_appRoot + "/assets/fonts");
        if (!fcConf.isEmpty())
            env.insert("FONTCONFIG_FILE", fcConf);
#endif
        m_process->setProcessEnvironment(env);
        args << QString("--input-conf=%1").arg(m_inputConfPath)
             << "--video-sync=audio"
             << "--fullscreen" << "--no-native-fs";
        // Playback follows the UI's display (app-level "display_index"). Only
        // when a non-default display is configured, so the default command
        // line is untouched. Which form of the option works depends on the
        // windowing system mpv itself ends up on:
        //  - macOS: numeric --fs-screen indexes NSScreen.screens, the same
        //    ordering Qt's screen list (and display_index) already relies on.
        //  - X11 / native Wayland: --fs-screen-name matched against the RandR
        //    output / wl_output name, which is exactly QScreen::name() there.
        //    (Numeric would mean Xinerama order, not guaranteed to match Qt's.)
        //  - Qt on Wayland but DISPLAY set: the env block above stripped
        //    WAYLAND_DISPLAY, so mpv runs on Xwayland where RandR outputs are
        //    named "XWAYLAND0..." and can't match QScreen::name(). Fall back
        //    to numeric — Xwayland's screen order follows wl_output
        //    announcement order like Qt's list does. Best effort; on a
        //    mismatch mpv warns and uses the current screen.
        if (m_displayIndex > 0) {
#ifdef Q_OS_MACOS
            args << QString("--fs-screen=%1").arg(m_displayIndex);
#else
            const bool mpvOnXwayland =
                QGuiApplication::platformName() == QLatin1String("wayland")
                && !qEnvironmentVariable("DISPLAY").trimmed().isEmpty();
            if (mpvOnXwayland || m_displayScreenName.isEmpty())
                args << QString("--fs-screen=%1").arg(m_displayIndex);
            else
                args << QString("--fs-screen-name=%1").arg(m_displayScreenName);
#endif
        }
        appendVideoArgs(args);
#ifdef Q_OS_MACOS
        // mpv runs as a separate process and can't see the app-bundle font via
        // FontLoader. This will load the bundled VCR OSD Mono directly into the OSD libass
        // instance (used by the OSC scripts) so users don't need a system install.
        // macOS libass uses the coretext provider, so the Linux FONTCONFIG_FILE
        // approach doesn't apply here; --osd-fonts-dir is provider-independent.
        args << QString("--osd-fonts-dir=%1").arg(m_appRoot + "/assets/fonts");
#endif
        QString safeCmd = args.join(" ");
        // Redact all token forms in debug output
        safeCmd.replace(QRegularExpression("Api[_-]?Key=[^&\\s]+", QRegularExpression::CaseInsensitiveOption), "ApiKey=REDACTED");
        safeCmd.replace(QRegularExpression("X-Plex-Token[=:][^&\\s]+"), "X-Plex-Token=REDACTED");
        safeCmd.replace(QRegularExpression("Token=\"[^\"]+\""), "Token=\"REDACTED\"");
        qDebug("[MpvController] desktop launch: mpv %s", qPrintable(safeCmd));
        m_process->start(bin, args);
        m_connectTimer->start();
    }
}

void MpvController::stop() {
    m_pendingOsd.clear();
    resetSeekHold();
    // RES-01: an explicit stop is the only "stopped" exit that may clear a
    // saved position. Mark intent in the controller: both the QML call path
    // and the Pi's direct-IPC key path converge here.
    if (!m_userStopIntent) {
        m_userStopIntent = true;
        emit userStopIntentChanged();
    }

    if (m_ipc->state() == QLocalSocket::ConnectedState) {
        sendCommand({"quit"});
    } else if (m_process && m_process->state() != QProcess::NotRunning) {
        m_process->terminate();
    }
}

void MpvController::forceStop() {
    m_pendingOsd.clear();
    resetSeekHold();
    if (!m_userStopIntent) {
        m_userStopIntent = true;
        emit userStopIntentChanged();
    }
    if (!m_process || m_process->state() == QProcess::NotRunning) return;
    m_process->terminate();
    QPointer<QProcess> proc = m_process;
    QTimer::singleShot(2000, this, [proc] {
        if (proc && proc->state() != QProcess::NotRunning) proc->kill();
    });
}

void MpvController::seekTo(int positionMs) {
    sendCommand({"seek", positionMs / 1000.0, "absolute+exact"});
}

void MpvController::sendKey(const QString &key, bool autoRepeat) {
    // R-2 quit-intent keys are guaranteed-delivery: before the IPC socket reaches
    // ConnectedState, ESC/BS/STOP route straight to forceStop() (terminate +
    // QPointer-guarded SIGKILL escalation), reaping the child and emitting
    // playbackEnded("stopped") so an early Back never orphans the spawned mpv
    // (forever under --loop-playlist=inf). Post-connect they fall through to the
    // policy below, which passes non-directional keys as a byte-identical
    // "keypress", preserving the lua menu-esc/screensaver dismiss semantics.
    if (key == QLatin1String("ESC") || key == QLatin1String("BS")
        || key == QLatin1String("STOP")) {
        if (m_ipc->state() != QLocalSocket::ConnectedState) {
            forceStop();
            return;
        }
    }
    // Both key paths converge here: QML (window active) and the direct-IPC
    // connect in main.cpp (mpv owns the screen). SeekHoldPolicy shapes taps
    // into single exact seeks and holds into coalesced seeks,
    // so a 10 presses/s held key can never backlog the demuxer again.
    //
    // #124: the remote's default directional keys reach QML with whatever
    // autorepeat the OS/EGLFS supplies — absent on some remotes, mislabeled
    // as fresh presses on others, variable-rate where present. Trusting that
    // flag made the seek shaping engage inconsistently (a seek machine-gun, or
    // a coalesce cadence that tracked the OS rate). MpvController now
    // owns the hold: the FIRST keydown of a LEFT/RIGHT hold feeds the policy
    // as before, and a private timer synthesizes every repeat tick at the
    // InputManager cadence. Any further keydown for a key already held —
    // repeat-flagged or mislabeled as fresh — is ignored, so the tick stream
    // is deterministic on every key path. sendKeyUp ends the hold.
    if (key ==QLatin1String("RIGHT") || key ==QLatin1String("LEFT")) {
        const bool right = (key ==QLatin1String("RIGHT"));
        bool &held = right ? m_rightHeld : m_leftHeld;
        if (held)
            return;   // the internal timer is the sole repeat source
        // #133: a keydown arriving within the grace window after a release is
        // the next pair of the SAME hold — continue it, do not restart (a
        // restart would drop the accumulated seek and re-arm the 400 ms delay).
        if (m_holdEndGraceTimer->isActive())
            m_holdEndGraceTimer->stop();
        held = true;
        m_lastHeldKey = key;
        executePolicyCommand(m_seekPolicy.press(key, autoRepeat));
        syncSeekFlushTimer();
        QTimer *t = right ? m_rightHoldTimer : m_leftHoldTimer;
        // A first event already flagged as a repeat means the initial down
        // was missed (e.g. the view gained focus mid-hold): the hold is in
        // progress, so skip the initial delay.
        t->start(autoRepeat ? kHoldRepeatIntervalMs : kHoldRepeatDelayMs);
        return;
    }
    executePolicyCommand(m_seekPolicy.press(key, autoRepeat));
    syncSeekFlushTimer();
}

void MpvController::sendKeyUp(const QString &key) {
    // #133: the remote's autorepeat is press/release PAIRS, so a release is not
    // proof the key is up — it may be the first half of the next pair. Defer the
    // real release behind a short grace; a keydown within it continues the hold
    // (sendKey stops the grace there), and the grace fires the release only
    // after the pair stream has genuinely stopped. A release for a key that is
    // not held is a spurious/stale event: ignore it rather than clearing state.
    if (key ==QLatin1String("RIGHT")) {
        if (!m_rightHeld) return;
        m_rightHeld = false;
        m_rightHoldTimer->stop();
        m_holdEndGraceTimer->start();
        return;
    } else if (key ==QLatin1String("LEFT")) {
        if (!m_leftHeld) return;
        m_leftHeld = false;
        m_leftHoldTimer->stop();
        m_holdEndGraceTimer->start();
        return;
    }
    executePolicyCommand(m_seekPolicy.release(key));
    syncSeekFlushTimer();
}

void MpvController::onHoldEndGrace() {
    // The pair stream stopped; the key is genuinely up. End the hold for real.
    executePolicyCommand(m_seekPolicy.release(m_lastHeldKey));
    syncSeekFlushTimer();
}

void MpvController::onHoldRepeatTick() {
    auto *t = qobject_cast<QTimer *>(sender());
    if (!t) return;
    const bool right = (t == m_rightHoldTimer);
    const bool held  = right ? m_rightHeld : m_leftHeld;
    if (!held) {
        t->stop();
        return;
    }
    const QString key = right ? QStringLiteral("RIGHT") : QStringLiteral("LEFT");
    executePolicyCommand(m_seekPolicy.press(key, true));
    syncSeekFlushTimer();
    t->start(kHoldRepeatIntervalMs);
}

void MpvController::onSeekFlush() {
    executePolicyCommand(m_seekPolicy.flush());
    syncSeekFlushTimer();
}

void MpvController::syncSeekFlushTimer() {
    if (m_seekPolicy.flushTimerWanted()) {
        if (!m_seekFlushTimer->isActive())
            m_seekFlushTimer->start();
    } else {
        m_seekFlushTimer->stop();
    }
}

void MpvController::resetSeekHold() {
    m_seekPolicy.reset();
    m_seekFlushTimer->stop();
    // A stop/forceStop mid-hold must also end the physical-hold state, or the
    // next keydown would be swallowed as a repeat of a hold that no longer
    // exists (and a stranded timer would keep ticking into a dead session).
    m_rightHeld = false;
    m_leftHeld  = false;
    m_lastHeldKey.clear();
    m_holdEndGraceTimer->stop();
    m_rightHoldTimer->stop();
    m_leftHoldTimer->stop();
}

void MpvController::executePolicyCommand(const SeekHoldPolicy::Command &cmd) {
    switch (cmd.kind) {
    case SeekHoldPolicy::Command::Seek:
        sendCommand({"seek", cmd.value, "relative+exact"});
        break;
    case SeekHoldPolicy::Command::Key:
        sendCommand({"keypress", cmd.key});
        break;
    case SeekHoldPolicy::Command::None:
        break;
    }
}

void MpvController::showOscMenu() {
    if (m_ipc->state() != QLocalSocket::ConnectedState)
        return;   // no child owns the screen; nothing to surface
    sendCommand({"script-message", "240mp-osd-menu-show"});
}

void MpvController::showOsdSkipPrompt() {
    sendCommand({"script-message", "skip-overlay-state", "1"});
    sendCommand({"keypress", "DOWN"});
}

void MpvController::showChannelOsd(const QVariantMap &options) {
    if (!m_hasChannelOsdScript) {
        qWarning("[MpvController] channel banner requested but the script is missing");
        return;
    }

    //
    m_pendingOsd = options;
    qDebug("[MpvController] channel banner queued: %s",
           qPrintable(options.value("number").toString()));
}

void MpvController::showVolumeOsd(int level, bool muted) {
    // Draw-only on purpose (#34): the level already lives in the system mixer and
    // mpv plays through it, so writing mpv's own `volume` as well would attenuate
    // twice (50% app x 50% mpv = 25% out). mpv keeps its volume; this renders the
    // app's number while mpv owns the screen.
    if (!m_hasMediaKeysScript)
        return;
    if (!m_ipc || m_ipc->state() != QLocalSocket::ConnectedState)
        return;   // no child owns the screen: the QML bar is doing the drawing
    sendCommand({"script-message", "240mp-volume-osd",
                 QString::number(level), muted ? QStringLiteral("true") : QStringLiteral("false")});
}

void MpvController::clearOsdPrompt() {
    sendCommand({"script-message", "skip-overlay-state", "0"});
}

void MpvController::tryConnectIpc() {
    if (m_socketPath.isEmpty())   // IPC disabled: over-limit sun_path (T2)
        return;
    if (m_ipc->state() == QLocalSocket::ConnectedState
        || m_ipc->state() == QLocalSocket::ConnectingState) {
        return;
    }
    m_ipc->connectToServer(m_socketPath);
}

void MpvController::onIpcReadyRead() {
    // A buffer full of unterminated data can never become a line: drop the peer
    // instead of retaining it. canReadLine() is false for this case, so the
    // loop below would otherwise never get a chance to reject it.
    if (!m_ipc->canReadLine() && m_ipc->bytesAvailable() >= kMaxIpcLineBytes) {
        qWarning("[MpvController] IPC line exceeds %lld bytes — closing socket",
                 static_cast<long long>(kMaxIpcLineBytes));
        m_ipc->close();
        return;
    }
    while (m_ipc->canReadLine()) {
        QByteArray rawLine = m_ipc->readLine(kMaxIpcLineBytes + 1);
        if (rawLine.size() > kMaxIpcLineBytes || !rawLine.endsWith('\n')) {
            qWarning("[MpvController] IPC line exceeds %lld bytes — closing socket",
                     static_cast<long long>(kMaxIpcLineBytes));
            m_ipc->close();
            return;
        }
        const QByteArray line = rawLine.trimmed();
        const QJsonObject obj = QJsonDocument::fromJson(line).object();
        if (obj.isEmpty()) continue;
        // Window-size replies (Auto Fit display reads) echo our integer
        // request_id and carry error:"success" on OK — only a real error string
        // means unavailable. Compute the window aspect once both halves are in,
        // then flush any content aspect that arrived out of order.
        // NOTE: obj[key] / value() on Qt 6 returns a NON-NULL default for absent
        // keys (empirically: isNull() is false for a missing "request_id"), so
        // membership MUST be probed with contains() — isNull()-guards let every
        // event line fall into this branch and swallow all event handling.
        if (obj.contains(QStringLiteral("request_id"))) {
            const int ridI = obj.value(QStringLiteral("request_id")).toInt();
            if (ridI == 9001 || ridI == 9002) {
                const QString err = obj["error"].toString();
                if (!err.isEmpty() && err != QLatin1String("success")) {
                    qWarning("[MpvController] auto-fit: display-size read failed: %s — fit stays off",
                             qPrintable(err));
                } else {
                    const double v = obj["data"].toDouble();
                    if (v > 0.0) {
                        if (ridI == 9001) m_windowW = v; else m_windowH = v;
                        if (m_windowW > 0.0 && m_windowH > 0.0 && m_windowAspect <= 0.0) {
                            m_windowAspect = m_windowW / m_windowH;
                            qInfo("[MpvController] auto-fit: display size known (%ux%u px, aspect %.3f)",
                                  uint(m_windowW), uint(m_windowH), m_windowAspect);
                            if (m_pendingContentAspect > 0.0) {
                                applyAutoFit(m_pendingContentAspect);
                                m_pendingContentAspect = 0.0;
                            }
                        }
                    }
                }
            } else if (ridI == 9003) {
                // per-file content aspect, sent at each playback-restart (see there)
                const QString err = obj["error"].toString();
                if (!err.isEmpty() && err != QLatin1String("success")) {
                    // A cold network stream answers "property unavailable" here
                    // because no frame has decoded yet. Retry a few times before
                    // giving up; observe_property 6 is the backstop for anything
                    // slower than the retry budget, so this is only the fast path.
                    if (m_fitAspectRetriesLeft > 0) {
                        --m_fitAspectRetriesLeft;
                        if (m_fitAspectRetryTimer) m_fitAspectRetryTimer->start();
                    } else {
                        qWarning("[MpvController] auto-fit: content aspect read failed for this file: %s — waiting for the observer",
                                 qPrintable(err));
                    }
                } else {
                    m_fitAspectRetriesLeft = 0;
                    const double v = obj["data"].toDouble();
                    if (v > 0.0) {
                        if (m_windowAspect > 0.0)
                            applyAutoFit(v);
                        else
                            m_pendingContentAspect = v;
                    }
                }
            }
            continue;
        }
        const QString event = obj["event"].toString();
        // property-change is the hot path (fires many times per second), so test
        // it first; only other events pay for the end-file check below.
        if (event != "property-change") {
            // mpv reports why playback ended: "eof" (played to the end),
            // "quit"/"stop" (user exited), "error", etc. Remember the last one
            // so onProcessFinished can distinguish a natural finish from a quit.
            if (event == QLatin1String("end-file")) {
                m_lastEndFileReason = obj[QStringLiteral("reason")].toString();
                // A post-connect Back/ESC that actually quits mpv arrives as
                // end-file reason "quit"/"stop". Record it here rather than on
                // every ESC keypress: the same key also dismisses the OSC menu,
                // and a menu dismiss must not later clear a saved marker.
                // Pre-connect Back goes through forceStop(), which sets intent
                // directly; both converge on the same flag.
                if (m_lastEndFileReason == QLatin1String("quit")
                    || m_lastEndFileReason == QLatin1String("stop")) {
                    if (!m_userStopIntent) {
                        m_userStopIntent = true;
                        emit userStopIntentChanged();
                    }
                }
            } else if (event == QLatin1String("video-reconfig")) {
                // Fires at the output (re)configuration point of each file load —
                // observed live in this app's session (event stream: file-loaded,
                // property registrations, video-reconfig, playback-restart).
                // Params are ready here and no frame has decoded yet, so the
                // aspect read + static fit land before frame one, per file.
                if (autoFitEnabled()) {
                    m_fitAspectRetriesLeft = kFitAspectRetries;
                    sendCommand({"get_property", "video-params/aspect"}, 9003);
                }
            } else if (event == "playback-restart" && m_pendingStartClear) {
                // --start is a global option that mpv re-applies on *every* file load,
                // and --loop-playlist reloads its entries on wrap. Left set, a resumed
                // file would restart at the resume offset on every loop lap (and every
                // later playlist entry would start there too) instead of at the
                // beginning. mpv only reads `start` when it loads a file, and
                // playback-restart means the initial seek is already done — so clearing
                // it here leaves the current playback alone while every subsequent load
                // begins at 0. Guarded so it fires once per session, not on every seek.
                m_pendingStartClear = false;
                sendCommand({"set_property", "start", "none"});
            } else if (event == "client-message") {
                const QJsonArray args = obj["args"].toArray();
                if (args.size() > 0) {
                    const QString msg = args[0].toString();
                    if (msg == "skip-segment")
                        emit skipRequested();
                    else if (msg == "cycle-sub")
                        emit subtitleCycleRequested();
                    else if (msg == "cycle-audio")
                        emit audioCycleRequested();
                }
            }
            continue;
        }

        m_lastIpcEventMs = QDateTime::currentMSecsSinceEpoch();

        const QString     name = obj["name"].toString();
        if (!obj.contains(QStringLiteral("data")))
            continue; // registration line (property announced, no value yet)
        const QJsonValue  data = obj.value(QStringLiteral("data"));
        if (data.isNull() || data.isUndefined()) continue; // property unavailable during shutdown
        if (name == "pause") {
            m_paused = data.toBool();
            continue;
        }
        const double val = data.toDouble();
        if (name == "time-pos") {
            m_position = int(val * 1000.0);
            emit positionChanged(m_position);
        } else if (name == "duration") {
            m_duration = int(val * 1000.0);
            emit durationChanged(m_duration);
        } else if (name == "playlist-pos") {
            m_playlistPos = int(val);
            emit playlistPosChanged(m_playlistPos);
        } else if (name == "video-params/aspect") {
            // Auto Fit: fires once per file load (and on every aspect-changing
            // property update). Defer if the window size hasn't reported yet.
            if (val > 0.0) {
                if (m_windowAspect > 0.0)
                    applyAutoFit(val);
                else
                    m_pendingContentAspect = val;
            }
        } else if (name == "volume") {
            const int v = qBound(0, int(qRound(val)), 100);
            if (v != m_volume) {
                m_volume = v;
                emit volumeChanged(v);
            }
        }
    }
}

void MpvController::onProcessFinished() {
    resetSeekHold();
    int exitCode = m_process ? m_process->exitCode() : -1;
    if (m_process) {
        const QByteArray remaining = m_process->readAll();
        if (!remaining.isEmpty())
            qWarning("[mpv] %s", remaining.trimmed().constData());
    }
    if (exitCode != 0)
        qWarning("[MpvController] mpv exited with code %d", exitCode);
    m_connectTimer->stop();
    m_watchdogTimer->stop();
    // Drain any buffered-but-unread IPC data before tearing the socket down.
    // readyRead and QProcess::finished are independent event-loop signals with
    // no ordering guarantee, so mpv's final "end-file" event may still be sitting
    // in the socket buffer here. Flushing it now ensures m_lastEndFileReason is
    // accurate, so a natural EOF reliably triggers autoplay-next.
    if (m_ipc->state() == QLocalSocket::ConnectedState)
        onIpcReadyRead();
    m_ipc->abort();
    if (!m_socketPath.isEmpty())
        QFile::remove(m_socketPath);
    const int pos = m_position;
    const int dur = m_duration;
    m_position = 0;
    m_duration = 0;

    // Classify why mpv exited, once, so both the headless and desktop paths emit
    // the same playbackEnded reason:
    //   exit code 2          -> "failed"  (file could not be played; up to the module as to what to do. As an example: Plex attemps a retry in this case)
    //   end-file reason "eof"-> "eof"     (natural end; up to the module as to what to do. As an example: Plex autoplays next)
    //   anything else        -> "stopped" (user quit/stop, crash, or kill; a safe default)
    QString reason;
    if (exitCode == 2)                    reason = QStringLiteral("failed");
    else if (m_lastEndFileReason == "eof") reason = QStringLiteral("eof");
    else                                   reason = QStringLiteral("stopped");

    if (m_headlessMode && m_handoff) {
        // DisplayHandoff defers the DRM restore and VT switch (200 ms by
        // default) because mpv's last KMS atomic commit may still be pending in
        // the vc4 driver at the moment the process exits.
        QPointer<MpvController> self = this;
        m_handoff->releaseDeferred(QLatin1String(kHandoffOwner),
                                   [self, pos, dur, reason]() {
            if (!self) return;
            self->m_headlessMode = false;
            emit self->playbackEnded(pos, dur, reason);
        });
    } else {
        emit playbackEnded(pos, dur, reason);
    }
}

void MpvController::sendCommand(const QJsonArray &args)
{
    if (m_ipc->state() != QLocalSocket::ConnectedState) {
        qWarning("[MpvController] IPC not connected, dropping: %s",
                 QJsonDocument(QJsonObject{{"command", args}}).toJson(QJsonDocument::Compact).constData());
        return;
    }
    QJsonObject cmd;
    cmd["command"] = args;
    m_ipc->write(QJsonDocument(cmd).toJson(QJsonDocument::Compact) + "\n");
}

void MpvController::sendCommand(const QJsonArray &args, int requestId)
{
    // request_id is a TOP-LEVEL integer echo field (mpv 0.38+); it is not a
    // command argument. Replies echo it verbatim; strings are deprecated.
    if (m_ipc->state() != QLocalSocket::ConnectedState) {
        qWarning("[MpvController] IPC not connected, dropping: %s",
                 QJsonDocument(QJsonObject{{"command", args}}).toJson(QJsonDocument::Compact).constData());
        return;
    }
    QJsonObject cmd;
    cmd["command"] = args;
    cmd["request_id"] = requestId;
    m_ipc->write(QJsonDocument(cmd).toJson(QJsonDocument::Compact) + "\n");
}

MpvController::VideoProfile MpvController::detectVideoProfile() const {
#ifdef Q_OS_LINUX
    // The Raspberry Pi model string (e.g. "Raspberry Pi 4 Model B Rev 1.5") is
    // exposed NUL-terminated at /proc/device-tree/model. Pi 3 and Pi 4 both boot
    // Fake KMS but have different CPU budgets, so they get different decode paths;
    // Pi 5 boots Full KMS and direct-renders with --vo=drm.
    QFile f("/proc/device-tree/model");
    if (f.open(QIODevice::ReadOnly)) {
        const QString model =
            QString::fromLatin1(f.readAll()).remove(QChar('\0')).trimmed();
        if (model.startsWith("Raspberry Pi 5"))
            return VideoProfile::PiFullKms;
        if (model.startsWith("Raspberry Pi 4"))
            return VideoProfile::Pi4;
        if (model.startsWith("Raspberry Pi 3"))
            return VideoProfile::Pi3;
    }
#endif
    return VideoProfile::Generic;
}

void MpvController::appendVideoArgs(QStringList &args) const {
    // App-level "mpv_video_args" override replaces the auto-detected vo/hwdec
    // flags verbatim. Read here (not cached) so edits to config.json take effect
    // on the next playback without a rebuild — handy for per-device HW tuning.
    if (m_appCore) {
        const QString override =
            m_appCore->get_setting(QString(), "mpv_video_args").toString().trimmed();
        if (!override.isEmpty()) {
            args << override.split(' ', Qt::SkipEmptyParts);
            return;
        }
    }

    if (m_headlessMode) {
        if (m_videoProfile == VideoProfile::Pi4) {
            // Pi 4B: native --vo=drm draws on the primary plane with precise KMS
            // page-flip timing (smooth cadence). v4l2m2m-copy keeps decode on the
            // hardware block but copies frames back to RAM so they land on that
            // primary plane instead of the drmprime *overlay* plane — the overlay
            // path (vo=gpu zero-copy) decodes just as cheaply but its presentation
            // jitters into visible 24p judder. The copy + zimg downscale costs more
            // CPU (~50-70% across 4 cores) but the Pi4 has the headroom, and crop
            // (--panscan) works because frames go through the normal scaler.
            args << "--vo=drm" << "--hwdec=drm-copy,v4l2m2m-copy";
        } else if (m_videoProfile == VideoProfile::Pi3) {
            // Pi 3B/3B+: too weak for the copy + software-scale path above (it pegs
            // all four cores and gets choppy). Zero-copy v4l2m2m hands decoded frames
            // straight to a DRM overlay plane for the lowest possible CPU (~15%) with
            // smooth playback. The one trade-off: the overlay plane can't zoom/crop,
            // so mpv's --panscan (the OSC crop button) blanks the video on this path.
            // The "smooth_playback" setting (default ON) lets the user opt out: when
            // OFF we fall back to the crop-capable scaler path (--vo=drm) at the cost
            // of higher CPU and less smooth cadence.
            if (smoothPlaybackEnabled())
                args << "--vo=gpu" << "--gpu-context=drm" << "--hwdec=v4l2m2m";
            else
                args << "--vo=drm" << "--hwdec=v4l2m2m-copy";
        } else {
            // Pi 5 (Full KMS) and a safe fallback for unknown headless Linux for now.
            // Note: Sometimes on Pi5+composite CRTs the Pi5 reports its composite raster
            // inconsistently (sometimes a narrow 704×432 instead of the standard 720×480i)
            // this can be accomodated for in mpv.conf via a monitorpixelaspect property or
            // in cmdline.txt/config.txt at the OS level vs hardcoding something here.
            args << "--vo=drm" << "--hwdec=auto-safe";
        }
    } else {
#if defined(Q_OS_MACOS)
        // Apple Silicon: enable VideoToolbox HW decode (mpv's default is none).
        args << "--hwdec=videotoolbox";
#elif defined(Q_OS_LINUX)
        // Desktop compositor (SteamDeck gamescope / KDE, x86_64 Intel/AMD): mpv
        // sets no hwdec by default, so decode falls back to software. This is an
        // explicit priority list rather than auto-safe because auto-safe also
        // considers Vulkan video decode, and on a host where neither NVDEC nor
        // VA-API can initialise it walks all the way down to that: on Batocera
        // with an NVIDIA GPU (no usable nvidia_drv_video.so, "Could not create
        // device" for cuda) mpv picked h264-vulkan, presented exactly one frame
        // and then deadlocked with the demuxer still buffering — a hard freeze
        // needing SIGKILL. The Vulkan *output* path is fine and stays in use; only
        // Vulkan decoding is excluded. VA-API still wins on the Deck's AMD APU and
        // on Intel/AMD, NVDEC covers NVIDIA where it actually initialises, the
        // -copy variants catch hosts whose VO interop is unavailable, and the
        // trailing "no" degrades to software instead of hanging.
        // Fully overridable via the mpv_video_args setting handled above.
        args << "--hwdec=vaapi,nvdec,vaapi-copy,nvdec-copy,no";
#endif
        // Any other desktop: leave mpv's defaults untouched.
    }
}

bool MpvController::smoothPlaybackEnabled() const {
    // Default ON: only an explicit "Off" opts out. Stored by Settings as a string
    // ("On"/"Off") via the list_single row, so compare on the string form.
    if (!m_appCore)
        return true;
    const QVariant v = m_appCore->get_setting(QString(), "smooth_playback");
    if (!v.isValid() || v.toString().isEmpty())
        return true;
    return v.toString().compare(QStringLiteral("Off"), Qt::CaseInsensitive) != 0;
}

void MpvController::setTargetDisplay(int index, const QString &screenName) {
    m_displayIndex      = index;
    m_displayScreenName = screenName;
}

bool MpvController::autoFitEnabled() const {
    // Default OFF: only an explicit "On" opts in. Stored by Settings as a string
    // ("On"/"Off") via the list_single row, so compare on the string form.
    if (!m_appCore)
        return false;
    const QVariant v = m_appCore->get_setting(QString(), "auto_fit");
    return v.toString().compare(QStringLiteral("On"), Qt::CaseInsensitive) == 0;
}

void MpvController::applyAutoFit(const double contentAspect)
{
    // The per-load fit decision (maintainer-refined): with AUTO FIT ON,
    // a video with known geometry ALWAYS FILLS the display (panscan = 1) —
    // bars are never produced, applied once at playback start; wider content is
    // centered with its side columns permanently cropped, narrower content is
    // scaled up and its vertical overflow center-cropped. No continuous re-framing.
    // Pure fit verdict math lives in mpvfit (AutoFit.h); here we only wire the
    // verdict to mpv. Nothing here is module-specific: Plex,
    // Jellyfin/Emby, YouTube, and Local Files all inherit identical treatment
    // through this one entry point. Suppressed on decode paths where panscan
    // blanks the picture (same gate as the old auto-crop), and while geometry
    // is unknown.
    if (!autoFitEnabled() || cropUnavailable() || contentAspect <= 0.0 || m_windowAspect <= 0.0)
        return;
    const double panscan = mpvfit::fitPanscanTarget(contentAspect, m_windowAspect);
    sendCommand({"set_property", "panscan", panscan});
    // Reset pan so a previous file's sweep position (or a manual pan) cannot
    // leak into this load's geometry decision.
    sendCommand({"set_property", "video-pan-x", "0"});
    // Static fill by design (maintainer decision): auto-fit right-sizes the frame
    // ONCE at playback start (video-reconfig point, before frame one) and the
    // frame stays still — no continuous re-framing, no pan sweep. Wider content
    // is centered, its side columns permanently cropped.
    // The verdict is the ground truth for this feature — visible, greppable.
    qInfo("[MpvController] auto-fit verdict: content aspect %.3f vs display %.3f -> panscan %.2f, static centered fill",
          contentAspect, m_windowAspect, panscan);
}

QString MpvController::videoOutputLevels() const {
    // Default "Auto" → no flag at all, leaving mpv's own default (full-range RGB
    // out) and anything the user set in mpv.conf in place. Stored by Settings as
    // a string ("Auto"/"Limited"/"Full") via the list_single row, so compare on
    // the string form.
    if (!m_appCore)
        return {};
    const QString v = m_appCore->get_setting(QString(), "video_output_levels").toString();
    if (v.compare(QStringLiteral("Limited"), Qt::CaseInsensitive) == 0)
        return QStringLiteral("limited");
    if (v.compare(QStringLiteral("Full"), Qt::CaseInsensitive) == 0)
        return QStringLiteral("full");
    return {};
}

bool MpvController::cropUnavailable() const {
    // The Pi 3 smooth (overlay-plane) path is the one decode path that can't
    // crop/zoom: --panscan blanks the video there. (Ignores the mpv_video_args
    // override, same as the auto-crop gate — the setting still reflects intent.)
    return m_videoProfile == VideoProfile::Pi3 && smoothPlaybackEnabled();
}

bool MpvController::hasSmoothPlaybackTradeoff() const {
    // Only the Pi 3 overlay path sacrifices crop/zoom for smoothness. Every other
    // profile (Pi 4 copy path, Pi 5/generic --vo=drm, desktop) can already crop, so
    // the toggle would be a no-op there and is hidden.
    return m_videoProfile == VideoProfile::Pi3;
}
