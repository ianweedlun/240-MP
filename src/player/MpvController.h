#pragma once
#include <QObject>
#include <QProcess>
#include <QLocalSocket>
#include <QTimer>
#include <QJsonArray>
#include <QStringList>
#include "player/SeekHoldPolicy.h"

class AppCore;
class DisplayHandoff;

class MpvController : public QObject {
    Q_OBJECT
    Q_PROPERTY(int position    READ position    NOTIFY positionChanged)
    Q_PROPERTY(int duration    READ duration    NOTIFY durationChanged)
    Q_PROPERTY(int playlistPos READ playlistPos NOTIFY playlistPosChanged)
    // RES-01: true from an explicit user quit/stop until the next launch. Lives
    // in the controller because both QML key delivery and the Pi's direct-IPC
    // path converge on sendKey()/stop(); a view-side flag misses the latter.
    Q_PROPERTY(bool userStopIntent READ userStopIntent NOTIFY userStopIntentChanged)

public:
    explicit MpvController(const QString &appRoot, const QString &dataRoot,
                           AppCore *appCore = nullptr,
                           DisplayHandoff *handoff = nullptr,
                           QObject *parent = nullptr);
    ~MpvController() override;

    int position()    const { return m_position;    }
    int duration()    const { return m_duration;    }
    int playlistPos() const { return m_playlistPos; }
    bool userStopIntent() const { return m_userStopIntent; }

    // Per-instance IPC socket / mpv log paths (T2, issue #111). Published so
    // tooling and the regression harness can discover this instance's socket
    // without guessing a shared name. socketPath() is EMPTY when the path
    // would exceed sockaddr_un.sun_path and IPC was disabled for this instance
    // (see util/MpvInstancePaths.h); logFilePath() is always set.
    QString socketPath()  const { return m_socketPath;  }
    QString logFilePath() const { return m_logFilePath; }

    // ffmpeg restricts nested protocols to file,crypto,data when the top-level
    // playlist is a local file. The YouTube live resolver writes a shaped
    // local .m3u8 whose variants are https, so mpv demuxes zero streams and
    // the player reports launch-failed unless the whitelist is widened.
    // Static so the mpv regression gate can build the exact production args.
    static QStringList extraArgsForLocalHls(const QString &url);

    Q_INVOKABLE void loadAndPlay(const QString &url, float startSeconds,
                                  int audioTrack, int subTrack,
                                  const QStringList &subFiles = {},
                                  const QStringList &subLangs = {},
                                  bool loop = false,
                                  int playlistStart = -1,
                                  float transcodeOffsetSec = 0.0f,
                                  const QString &plexToken = {},
                                  bool muteAudio = false,
                                  const QString &oscMode = {},
                                  bool shuffle = false,
                                  const QStringList &subTitles = {},
                                  float imageDurationSec = 0.0f,
                                  bool imageContent = false,
                                  const QStringList &extraArgs = {},
                                  const QString &jellyfinToken = {},
                                  const QStringList &extraUrls = {});
    Q_INVOKABLE void stop();
    // Ends mpv without asking it. stop() sends "quit" over the IPC socket,
    // which a process that has stopped servicing that socket never reads.
    Q_INVOKABLE void forceStop();
    Q_INVOKABLE void seekTo(int positionMs);
    // Forward a key to mpv. Quit-intent keys (ESC/BS/STOP) are guaranteed-delivery:
    // post-connect they are sent as a byte-identical "keypress" (preserving the lua
    // menu-esc/screensaver dismiss semantics); pre-connect they call forceStop()
    // instead of being dropped, so an early Back can never orphan the spawned mpv
    // (R-2). Directional keys are shaped by SeekHoldPolicy (taps and holds ->
    // coalesced exact seeks); other keys pass through as keypress.
    // LEFT/RIGHT holds are owned here (#124): the first keydown is the tap and a
    // private timer synthesizes the repeat ticks, so the seek cadence is deterministic
    // even when OS/EGLFS autorepeat is absent, mislabeled as fresh presses, or
    // variable-rate (the remote's default key path). Further keydowns for a key
    // already held are ignored; sendKeyUp ends the hold.
    Q_INVOKABLE void sendKey(const QString &key, bool autoRepeat = false);
    // Key-up for the direct-IPC path and QML alike: ends a held-key seek hold
    // or flushes the coalesced accumulator (see SeekHoldPolicy).
    Q_INVOKABLE void sendKeyUp(const QString &key);
    Q_INVOKABLE void setOscRanges(const QString &ranges);
    // mpv's own volume property, read-only: it is pinned at 100 so the system
    // mixer stays the single loudness authority (#34). There is deliberately
    // no setter — writing it as well would attenuate twice.
    Q_INVOKABLE int  volume() const { return m_volume; }
    // Whether the next launch will crop the picture to fill the screen. A filter
    // that draws into the video frame has to know: panscan crops that frame
    // afterwards, and takes anything drawn near its edge with it.
    Q_INVOKABLE bool cropActive() const { return autoFitEnabled() && !cropUnavailable(); }
    Q_INVOKABLE void showOsdSkipPrompt();
    Q_INVOKABLE void showChannelOsd(const QVariantMap &options);
    // The app's volume number, pushed to the lua bar so the child-owned renderer
    // never counts its own deltas and drifts out of sync with the system mixer
    // (#34). Safe to call with no child running — it is dropped.
    Q_INVOKABLE void showVolumeOsd(int level, bool muted);
    Q_INVOKABLE void clearOsdPrompt();
    // Open the OSC nav menu via the explicit lua menu-show message. Independent
    // of key shaping (UP/DOWN are seek-shaped on the app key path), so callers
    // and tests can surface the menu without issuing a seek. Dropped pre-connect.
    Q_INVOKABLE void showOscMenu();

    // True only on devices whose smooth-playback decode path can't crop/zoom (the
    // Pi 3 DRM-overlay path). Settings uses this to show the "Smooth Playback"
    // toggle only where the smoothness-vs-crop trade-off actually exists.
    Q_INVOKABLE bool hasSmoothPlaybackTradeoff() const;

    // Which display fullscreen playback should open on, matching the UI's
    // app-level "display_index" (index into QGuiApplication::screens(), plus
    // that screen's QScreen::name()). main.cpp calls this once at startup;
    // index 0 (the default) adds no mpv args at all. Desktop launches only —
    // the headless VT-handoff path is unaffected.
    void setTargetDisplay(int index, const QString &screenName);

signals:
    void positionChanged(int ms);
    // mpv has stopped reporting progress while unpaused and still connected.
    void playbackStalled(int silentSeconds);
    void volumeChanged(int percent);
    void durationChanged(int ms);
    void playlistPosChanged(int pos);
    void userStopIntentChanged();
    // Emitted exactly once when mpv exits, with the reason it ended:
    //   "eof"     — file played to its natural end. (What a module does with this
    //               is its own concern.  as an example: Plex may autoplay the next episode)
    //   "stopped" — user quit/stopped before the end (also the safe default for a
    //               crash/kill with no end-file event).
    //   "failed"  — mpv exited with an error (code 2 — file could not be played;
    //               or the process failed to start at all). Up to the module as to
    //               when/how to use; for example Plex retries when transcoding.
    // A single signal (rather than one per reason) is deliberate: a Player view
    // connects one handler and branches on `reason`, so it can never silently drop
    // a case the way an unhandled per-reason signal would.
    void playbackEnded(int finalPositionMs, int finalDurationMs, const QString &reason);

    void skipRequested();
    // The OSC's SUBTITLE button when the sub is burned into the stream and mpv
    // has nothing to cycle (see `sub-cycle` in scripts/mpv-osc.lua). The module
    // owns the change — typically stop, re-request the stream, relaunch.
    void subtitleCycleRequested();
    // The OSC's AUDIO button when the track is baked into the stream and mpv has
    // nothing to cycle (see `audio-cycle` in scripts/mpv-osc.lua). As above, the
    // module owns the change.
    void audioCycleRequested();

private slots:
    void onProcessFinished();
    void tryConnectIpc();
    void onIpcReadyRead();
    void onSeekFlush();
    void onHoldRepeatTick();
    void onHoldEndGrace();      // #133: fires the deferred release after a pair stream stops

private:
    // Hardware video-decode profile, detected once from /proc/device-tree/model.
    enum class VideoProfile { Pi3, Pi4, PiFullKms, Generic };

    void sendCommand(const QJsonArray &args);
    void sendCommand(const QJsonArray &args, int requestId);
    void executePolicyCommand(const SeekHoldPolicy::Command &cmd);
    void syncSeekFlushTimer();
    void resetSeekHold();
    VideoProfile detectVideoProfile() const;
    // Appends the profile-specific --vo/--gpu-context/--hwdec flags (honouring the
    // app-level "mpv_video_args" override) to a forming mpv argument list.
    void appendVideoArgs(QStringList &args) const;
    // App-level "smooth_playback" setting (default ON). On the Pi 3 this selects the
    // smooth zero-copy overlay path; turning it OFF restores the crop-capable scaler path.
    bool smoothPlaybackEnabled() const;
    // App-level "auto_fit" setting (default OFF). When ON, the fit mode is
    // decided per load rather than at launch: content at or below the window's
    // aspect gets panscan=1 (fills the screen, overflow cropped); wider content
    // keeps its aspect (letterboxes) — the decision itself is the pure table
    // in mpvfit::fitPanscanTarget (src/util/AutoFit.h).
    bool autoFitEnabled() const;
    // Apply the fit for one just-loaded video, once both aspects are known:
    // window aspect from get_async on "width"/"height", content aspect from an
    // observed "video-params/aspect". Nothing fires before mpv knows geometry.
    void applyAutoFit(double contentAspect);
    double m_windowAspect = 0.0;
    double m_windowW = 0.0;
    double m_windowH = 0.0;
    double m_pendingContentAspect = 0.0;
    // Retry budget for the one-shot content-aspect read (cold network streams
    // answer "property unavailable" until the first frame decodes).
    QTimer *m_fitAspectRetryTimer = nullptr;
    int     m_fitAspectRetriesLeft = 0;
    // True when the active decode path can't crop (Pi 3 overlay path with smooth
    // playback ON): --panscan blanks the video there. Gates auto-crop and tells
    // the OSC scripts to hide their FILL button.
    bool cropUnavailable() const;
    // App-level "video_output_levels" setting (default "Auto"). Returns the mpv
    // value for --video-output-levels ("limited"/"full"), or empty on Auto/unset.
    QString videoOutputLevels() const;

    // Owner token handed to DisplayHandoff, so the app can tell who has the screen.
    static constexpr const char *kHandoffOwner = "mpv";

    AppCore        *m_appCore      = nullptr;
    DisplayHandoff *m_handoff      = nullptr;
    VideoProfile  m_videoProfile  = VideoProfile::Generic;
    QProcess     *m_process        = nullptr;
    QLocalSocket *m_ipc            = nullptr;
    QTimer       *m_connectTimer   = nullptr;
    QTimer       *m_watchdogTimer  = nullptr;
    QTimer       *m_seekFlushTimer = nullptr;
    // Held-key repeat synthesis (#124). The remote's default directional keys
    // ride OS/EGLFS autorepeat, which is absent on some remotes, mislabeled as
    // fresh presses on others, and variable-rate where present — trusting
    // event.isAutoRepeat made the seek shaping engage inconsistently. These
    // single-shot timers (400 ms first delay, then 100 ms per tick — the
    // InputManager synthesized cadence) are the sole repeat source while a
    // LEFT/RIGHT key is held; m_*Held tracks the physical hold across keydowns.
    QTimer       *m_rightHoldTimer = nullptr;
    QTimer       *m_leftHoldTimer  = nullptr;
    QTimer       *m_holdEndGraceTimer = nullptr;   // #133: defers a release so a press/release pair can't tear down the hold
    bool          m_rightHeld      = false;
    bool          m_leftHeld       = false;
    QString       m_lastHeldKey;             // #133: which key the grace timer must release
    SeekHoldPolicy m_seekPolicy;
    qint64        m_lastIpcEventMs = 0;
    bool          m_paused         = false;  // mirrors mpv's pause property (watchdog exemption)
    QString       m_appRoot;
    QString       m_dataRoot;
    QString       m_socketPath;
    QString       m_inputConfPath;
    QString       m_logFilePath;
    QString       m_oscRanges;        // per-launch SponsorBlock hints for the OSC ("s-e:Label:kind;...")
    QString       m_subInfoPath;       // JSON map: external sub URL -> friendly name (for the OSC)
    QString       m_lastEndFileReason;  // mpv end-file "reason" for the current session
    // Set when this session passed --start; cleared once mpv has applied it. See
    // onIpcReadyRead's playback-restart handling for why the option can't just stay set.
    bool          m_pendingStartClear = false;
    int           m_position     = 0;
    int           m_duration     = 0;
    int           m_playlistPos  = -1;
    // RES-01: explicit quit/stop this session. Reset at each loadAndPlay; never
    // inferred from mpv's exit code (a crash and a user stop both say "stopped").
    bool          m_userStopIntent = false;
    int           m_volume       = 100;
    bool          m_headlessMode = false;
    int           m_displayIndex = 0;   // see setTargetDisplay()
    QString       m_displayScreenName;
    int           m_previousVt   = -1;
    bool          m_hasMpvOscScript     = false;
    bool          m_hasAmbientOscScript = false;
    bool          m_hasMediaKeysScript  = false;
    bool          m_hasChannelOsdScript = false;
    QVariantMap   m_pendingOsd;
};
