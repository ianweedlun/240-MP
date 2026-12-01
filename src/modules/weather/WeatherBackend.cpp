#include "WeatherBackend.h"
#include "../../util/ConfigFile.h"
#include "WeatherCodes.h"
#include "../../util/MpvLocator.h"

#include <QDir>
#include <QFile>
#include <QSaveFile>
#include <QFileInfo>
#include <QLocalSocket>
#include <QProcess>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QDate>
#include <QDateTime>
#include <QHash>
#include <QLocale>
#include <QTimeZone>
#include <QtMath>
#include <QDebug>
#include <cmath>

// The WMO/METAR code mapping is shared with the test suite in WeatherCodes.h;
// pull the names into scope so the call sites read exactly as before.
using namespace wxcodes;

namespace {

const char *kModuleId   = "com.240mp.weather";

// Upper bound on the Qt read buffer of the background-music IPC socket. mpv
// acknowledges every command and emits events; without a drain this buffer
// grows for the whole life of the process (WEATHER-MUSIC-IPC-BUFFER-LEAK-01).
const qint64 kMusicIpcReadBufferCap = 64 * 1024;
const char *kForecastUrl = "https://api.open-meteo.com/v1/forecast";
const char *kGeocodeUrl  = "https://geocoding-api.open-meteo.com/v1/search";
const char *kNwsBaseUrl  = "https://api.weather.gov";
// Same coordinates, same free API as the forecast call — separate host.
const char *kAirQualityUrl = "https://air-quality-api.open-meteo.com/v1/air-quality";

// Endpoint overrides for the adversarial loopback suite. Same seam
// UpdateManager uses for MP240_UPDATE_FEED_URL: unset in production, so the
// shipped app always talks to the real APIs.
QString endpointUrl(const char *envName, const char *fallback) {
    const QString override = qEnvironmentVariable(envName);
    return override.isEmpty() ? QString::fromLatin1(fallback) : override;
}
QString nwsUrl(const QString &suffix) {
    return endpointUrl("MP240_WEATHER_NWS_URL", kNwsBaseUrl) + suffix;
}

// Whether the first two comma-separated fields are numbers at all. Used by
// the LOCATION gate to distinguish a bad coordinate attempt ("nan, nan") from
// a place name ("Boston, MA") — only the former may be rejected up front.
bool isNumericPair(const QString &spec, double *lat, double *lon) {
    const QStringList parts = spec.split(QLatin1Char(','));
    if (parts.size() < 2) return false;
    bool okLat = false, okLon = false;
    const double la = parts.at(0).trimmed().toDouble(&okLat);
    const double lo = parts.at(1).trimmed().toDouble(&okLon);
    if (!okLat || !okLon) return false;
    *lat = la;
    *lon = lo;
    return true;
}

// api.weather.gov answers 403 to requests without a User-Agent, and asks for
// contact information in it. Qt sends none by default.
const char *kNwsUserAgent = "240-MP/" APP_VERSION " (https://github.com/anthonycaccese/240-MP)";

// Open-Meteo publishes data roughly every 15 minutes.
constexpr int kRefreshMs = 10 * 60 * 1000;

// The music IPC peer is mpv, which creates its socket a beat after launch.
// Keep the early attempts quick, then back off and give up: an unresponsive
// peer used to be retried every 100 ms for the life of the process.
constexpr int kMusicIpcMaxAttempts   = 10;
constexpr int kMusicIpcBaseMs        = 100;
constexpr int kMusicIpcMaxIntervalMs = 2000;
constexpr int kMusicIpcDeadlineMs    = 10000;

// Stable vocabulary for musicIpcFailed(reason). Teardown errors never reach
// here (stopMusic() halts the retry timer before abort()), but keep the mapping
// total so a new Qt enum value cannot turn into a blank status line.
QString musicIpcErrorReason(QLocalSocket::LocalSocketError error) {
    switch (error) {
    case QLocalSocket::UnknownSocketError:     return QStringLiteral("unknown");
    case QLocalSocket::ConnectionRefusedError: return QStringLiteral("refused");
    case QLocalSocket::ServerNotFoundError:    return QStringLiteral("no_server");
    case QLocalSocket::SocketAccessError:      return QStringLiteral("access");
    case QLocalSocket::SocketTimeoutError:     return QStringLiteral("timeout");
    default:                                   return QStringLiteral("socket");
    }
}

// Played when the user has no weather_music.txt, so the module sounds right
// with zero setup. Written the way a user would write them — spaces and all —
// because musicPlaylist() applies the same encoding rule to both sources.
//
// The archive.org collection carries every track twice, .mp3 and .ogg; these
// are the mp3s.
const char *kBuiltInMusic[] = {
    "https://archive.org/download/weatherscancompletecollection/01 Fair Weather.mp3",
    "https://archive.org/download/weatherscancompletecollection/01 Lazy Days.mp3",
    "https://archive.org/download/weatherscancompletecollection/02 Beach Frolic.mp3",
    "https://archive.org/download/weatherscancompletecollection/03 Winter Tundra.mp3",
    "https://archive.org/download/weatherscancompletecollection/04 Rainy Days.mp3",
    "https://archive.org/download/weatherscancompletecollection/05 Easy Times.mp3",
    "https://archive.org/download/weatherscancompletecollection/05 Midnight Cruise.mp3",
    "https://archive.org/download/weatherscancompletecollection/06 Tropical Breeze.mp3",
};

// A station further away than this is describing somewhere else's weather.
constexpr double kMaxStationKm = 25.0;
// Tried in order when one is unreachable or reporting nothing current.
constexpr int    kMaxStations  = 3;
// METARs are issued hourly at :50, with specials in between — but stations also
// drop off for days at a time, and a day-old observation is worse than the
// model. One cycle plus a margin.
constexpr qint64 kObsMaxAgeSec = 75 * 60;

// WMO 4677 / METAR code mapping lives in WeatherCodes.h (shared with the test
// suite). Everything below in this file that used to be a local function now
// calls wxcodes::*.

// Great-circle distance in km. Used only to reject stations reporting from too
// far away, so the spherical approximation is far more precision than needed.
double distanceKm(double lat1, double lon1, double lat2, double lon2) {
    constexpr double R = 6371.0;
    const double dLat = qDegreesToRadians(lat2 - lat1);
    const double dLon = qDegreesToRadians(lon2 - lon1);
    const double a = qSin(dLat / 2) * qSin(dLat / 2)
                   + qCos(qDegreesToRadians(lat1)) * qCos(qDegreesToRadians(lat2))
                       * qSin(dLon / 2) * qSin(dLon / 2);
    return 2 * R * qAtan2(qSqrt(a), qSqrt(1 - a));
}

// An observation's values, kept raw and metric — exactly as NWS sends them
// regardless of any parameter — so a units change re-formats without another
// request. Any field can be null on an otherwise good observation, so each is
// kept only when present and applied independently.
QVariantMap parseObservation(const QJsonObject &props) {
    const auto value = [&props](const char *key) -> QVariant {
        const QJsonValue v = props[QLatin1String(key)].toObject()[QStringLiteral("value")];
        return v.isDouble() ? QVariant(v.toDouble()) : QVariant();
    };

    QVariantMap obs;
    obs["temperature"] = value("temperature");
    obs["dewPoint"]    = value("dewpoint");
    obs["humidity"]    = value("relativeHumidity");
    obs["windDir"]     = value("windDirection");
    obs["windSpeed"]   = value("windSpeed");
    obs["visibility"]  = value("visibility");
    // seaLevelPressure only, never barometricPressure: that one is station
    // pressure, which is a different quantity (tens of millibars out at
    // altitude) and would silently disagree with the model's value it replaces.
    // Null here just leaves Open-Meteo's pressure_msl in place.
    obs["pressure"]    = value("seaLevelPressure");

    const bool haveVis = obs["visibility"].isValid();
    const int  pwCode  = codeForPresentWeather(props[QStringLiteral("presentWeather")].toArray(),
                                               obs["visibility"].toDouble(), haveVis);
    obs["conditionCode"] = (pwCode >= 0)
        ? pwCode
        : codeForSky(props[QStringLiteral("cloudLayers")].toArray());
    return obs;
}

QNetworkRequest nwsRequest(const QUrl &url) {
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kNwsUserAgent));
    // Same idle-reset budget as embyRequest()/jellyfin's request helper: a
    // server that accepts the connection but never answers must not leave the
    // weather view waiting for a terminal event forever.
    req.setTransferTimeout(5000);
    return req;
}

// ── Location disambiguation ──────────────────────────────────────────────────
//
// Open-Meteo's geocoder has no country/region filter (countryCode, country_code
// and country are all silently ignored) and orders purely by population. So
// "Portland, ME, USA" returns Portland **Oregon** first, and picking the first
// result shows confidently wrong weather with no error anywhere — the worst
// failure this module can have. Everything below exists to prevent that.
//
// Results carry: name, admin1 (region, spelled out), country, country_code,
// population. A qualifier is matched against those in several ways because
// people write locations in several ways.

// Aliases people actually type for countries whose ISO code isn't obvious.
QString countryAlias(const QString &q) {
    static const QHash<QString, QString> kAliases = {
        { "USA", "US" }, { "U.S.A.", "US" }, { "U.S.", "US" }, { "AMERICA", "US" },
        { "UNITED STATES OF AMERICA", "US" },
        { "UK", "GB" }, { "BRITAIN", "GB" }, { "GREAT BRITAIN", "GB" },
        { "ENGLAND", "GB" }, { "SCOTLAND", "GB" }, { "WALES", "GB" },
        { "HOLLAND", "NL" }, { "UAE", "AE" }, { "SOUTH KOREA", "KR" },
    };
    return kAliases.value(q.toUpper());
}

// US states and DC. Needed because "City, ST" is the dominant way Americans
// write a location, and the abbreviations aren't derivable from the spelled-out
// name the API returns (TX from Texas, CA from California…).
QString expandUsState(const QString &q) {
    static const QHash<QString, QString> kStates = {
        {"AL","Alabama"},{"AK","Alaska"},{"AZ","Arizona"},{"AR","Arkansas"},
        {"CA","California"},{"CO","Colorado"},{"CT","Connecticut"},{"DE","Delaware"},
        {"DC","District of Columbia"},{"FL","Florida"},{"GA","Georgia"},{"HI","Hawaii"},
        {"ID","Idaho"},{"IL","Illinois"},{"IN","Indiana"},{"IA","Iowa"},
        {"KS","Kansas"},{"KY","Kentucky"},{"LA","Louisiana"},{"ME","Maine"},
        {"MD","Maryland"},{"MA","Massachusetts"},{"MI","Michigan"},{"MN","Minnesota"},
        {"MS","Mississippi"},{"MO","Missouri"},{"MT","Montana"},{"NE","Nebraska"},
        {"NV","Nevada"},{"NH","New Hampshire"},{"NJ","New Jersey"},{"NM","New Mexico"},
        {"NY","New York"},{"NC","North Carolina"},{"ND","North Dakota"},{"OH","Ohio"},
        {"OK","Oklahoma"},{"OR","Oregon"},{"PA","Pennsylvania"},{"RI","Rhode Island"},
        {"SC","South Carolina"},{"SD","South Dakota"},{"TN","Tennessee"},{"TX","Texas"},
        {"UT","Utah"},{"VT","Vermont"},{"VA","Virginia"},{"WA","Washington"},
        {"WV","West Virginia"},{"WI","Wisconsin"},{"WY","Wyoming"},
    };
    return kStates.value(q.toUpper());
}

// "New South Wales" -> "NSW". Free generalisation that covers multi-word regions
// worldwide (BC, NSW, NT…) without another table.
QString initialsOf(const QString &s) {
    QString out;
    const QStringList words = s.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    for (const QString &w : words)
        if (!w.isEmpty()) out += w.at(0).toUpper();
    return out;
}

bool qualifierMatches(const QJsonObject &r, const QString &qualifier) {
    const QString q       = qualifier.trimmed();
    if (q.isEmpty()) return true;
    const QString admin1  = r["admin1"].toString();
    const QString country = r["country"].toString();
    const QString code    = r["country_code"].toString();

    if (code.compare(q, Qt::CaseInsensitive) == 0)                       return true;
    if (countryAlias(q).compare(code, Qt::CaseInsensitive) == 0)         return true;
    if (admin1.compare(q, Qt::CaseInsensitive) == 0)                     return true;
    if (country.compare(q, Qt::CaseInsensitive) == 0)                    return true;
    if (expandUsState(q).compare(admin1, Qt::CaseInsensitive) == 0
            && !admin1.isEmpty())                                        return true;
    if (!admin1.isEmpty() && initialsOf(admin1).compare(q, Qt::CaseInsensitive) == 0)
                                                                         return true;
    // Substring only for longer qualifiers: the API returns "The Netherlands",
    // so an exact test fails for "Amsterdam, Netherlands" — but a substring test
    // on a 2-letter code would match "Paris, US" against "Australia".
    if (q.size() >= 4 && (admin1.contains(q, Qt::CaseInsensitive)
                          || country.contains(q, Qt::CaseInsensitive)))  return true;
    return false;
}

// 16-point compass, matching how the original displayed wind.
// (Lives in WeatherCodes.h now — shared with the test suite.)

} // namespace

WeatherBackend::WeatherBackend(const QString &appRoot, const QString &dataRoot,
                               QObject *parent)
    : QObject(parent)
    , m_appRoot(appRoot)
    , m_dataRoot(dataRoot)
    , m_nam(new QNetworkAccessManager(this))
    , m_refresh(new QTimer(this)) {
    m_refresh->setInterval(kRefreshMs);
    connect(m_refresh, &QTimer::timeout, this, [this]() {
        fetchWeather();
        fetchOthers();
        fetchObservation();
        fetchOtherObservations();
    });

    // Its own socket name: MpvController uses a per-instance
    // /240mp-mpv-<pid>-<seq>.sock for the player (T2, issue #111), and two mpvs
    // sharing one path would hand the wrong process our commands.
    m_musicSocketPath = QDir::tempPath() + QStringLiteral("/240mp-weather-music.sock");
}

WeatherBackend::~WeatherBackend() {
    stopMusic();
}

QString WeatherBackend::location_file_path() const {
    return m_dataRoot + QStringLiteral("/weather_location.txt");
}

QString WeatherBackend::music_file_path() const {
    return m_dataRoot + QStringLiteral("/weather_music.txt");
}

QJsonObject WeatherBackend::loadConfig() const {
    // CFG-01: shared policy reader (was a silent-fallback config.json read).
    return cfgfile::load(m_dataRoot).doc;
}

QJsonObject WeatherBackend::moduleConfig() const {
    return loadConfig()["modules"].toObject()[kModuleId].toObject();
}

bool WeatherBackend::useUsUnits() const {
    return moduleConfig()["units"].toString(QStringLiteral("Metric"))
               .compare(QLatin1String("US"), Qt::CaseInsensitive) == 0;
}

void WeatherBackend::onSettingChanged(const QString &moduleId, const QString &key,
                                      const QVariant &value) {
    Q_UNUSED(value)
    if (moduleId != QLatin1String(kModuleId)) return;
    // Units change the requested values, not just their presentation, so a
    // switch has to re-fetch rather than reformat. Both fetches: the extras are
    // a separate request, and refreshing only the primary left the Other
    // Locations table in the old units while its °C/°F heading — which reads
    // config live — had already flipped.
    if (key == QLatin1String("units") && m_resolved) {
        // AQ is cached in both scales, so fix the label now instead of leaving
        // the old scale's number under a newly flipped °F/°C heading.
        applyAirQuality();
        emit dataChanged();
        fetchWeather();
        fetchOthers();
    }
    // LOCATION setting (#37): the picker saves an explicit "lat, lon" spec
    // under this key; apply it as a rewrite of weather_location.txt.
    if (key == QLatin1String("location"))
        applyLocationSetting(value.toString());
}

void WeatherBackend::getDisplays() {
    emit dynamicOptionsReady(QStringLiteral("displays"), QVariantList{
        QVariantMap{ { "id", "current"  }, { "label", "CURRENT CONDITIONS" } },
        QVariantMap{ { "id", "extended" }, { "label", "EXTENDED FORECAST"  } },
        QVariantMap{ { "id", "others"   }, { "label", "OTHER LOCATIONS"    } },
        QVariantMap{ { "id", "almanac"  }, { "label", "ALMANAC"            } },
    });
}

// The LOCATION setting (#37) through the generic settings dispatch.
void WeatherBackend::setLocation(const QString &spec)
{
    applyLocationSetting(spec);
}

// COMMIT gate for the picker: parseability only — no network.
bool WeatherBackend::looksLikeCoordinates(const QString &spec) const
{
    double lat = 0.0, lon = 0.0;
    QString label;
    return WeatherBackend::parseCoordLine(spec, &lat, &lon, &label);
}

// The picker header reads the file itself, so conf-only edits (names,
// reordering) show up too.
QString WeatherBackend::primaryLocationLine() const
{
    const QStringList lines = readLocationLines();
    for (const QString &line : lines) {
        if (!line.isEmpty() && !line.startsWith(QLatin1Char('#'))) return line;
    }
    return lines.isEmpty() ? QString() : lines.first();
}

void WeatherBackend::emitError(const QString &reason) {
    QTimer::singleShot(0, this, [this, reason]() { emit locationError(reason); });
}

// ── Lifecycle ────────────────────────────────────────────────────────────────

void WeatherBackend::start() {
    if (m_resolved) {
        // Already resolved from an earlier visit: refresh both requests. Only
        // fetching the primary here left Other Locations showing whatever units
        // were in force last time the module was open.
        fetchWeather();
        fetchOthers();
        fetchObservation();
        fetchOtherObservations();
        m_refresh->start();
        return;
    }
    resolveLocation();
}

void WeatherBackend::stop() {
    m_refresh->stop();
}

// ── Music ────────────────────────────────────────────────────────────────────

QStringList WeatherBackend::musicPlaylist() const {
    QStringList entries = readListFile(music_file_path());
    if (entries.isEmpty()) {
        for (const char *track : kBuiltInMusic)
            entries << QString::fromUtf8(track);
    }

    QStringList out;
    for (QString entry : entries) {
        if (entry.startsWith(QLatin1String("http://"), Qt::CaseInsensitive)
            || entry.startsWith(QLatin1String("https://"), Qt::CaseInsensitive)) {
            // Only URLs get encoded. A local path with a space is already valid
            // as-is, and percent-encoding one turns it into a missing file.
            out << entry.replace(QLatin1Char(' '), QLatin1String("%20"));
        } else {
            // Relative paths resolve against the data dir, so a user can drop
            // music beside weather_music.txt and name it with one word.
            out << (QFileInfo(entry).isAbsolute() ? entry
                                                  : QDir(m_dataRoot).filePath(entry));
        }
    }
    return out;
}

bool WeatherBackend::musicPlaying() const {
    return m_music && m_music->state() != QProcess::NotRunning && !m_musicPaused;
}

void WeatherBackend::startMusic() {
    // Toggles are stored as JSON booleans, but tolerate the manifest's "ON"
    // spelling in case a config was written before that convention.
    const QJsonValue setting = moduleConfig()[QStringLiteral("music")];
    const bool enabled = setting.isString()
                             ? setting.toString().compare(QLatin1String("ON"),
                                                          Qt::CaseInsensitive) == 0
                             : setting.toBool(true);
    if (!enabled) return;
    if (m_music) {
        // QProcess::FailedToStart never emits finished(): a failed spawn (a
        // dead or missing mpv binary) lands in NotRunning at the next event
        // loop iteration, not Running, and the pointer would otherwise make
        // every later startMusic() a no-op via the guard above, killing
        // background music until restart (WEATHER-MUSIC-SPAWN-FAIL-01).
        // Release a definitively-not-running process so the next visit can
        // retry. Only *NotRunning* is the poison class: a Starting process is
        // on its way to Running, and tearing it down here would regress the
        // healthy-spawn path.
        if (m_music->state() == QProcess::NotRunning) {
            stopMusic();
        } else {
            return; // Starting or genuinely running: guard the restart
        }
    }

    const QStringList tracks = musicPlaylist();
    if (tracks.isEmpty()) return;

    const QString bin = mpvbin::locate();
    if (bin.isEmpty()) {
        qWarning("[Weather] mpv not found — music will not play");
        return;
    }

    QStringList args;
    args << QStringLiteral("--no-video")
         << QStringLiteral("--loop-playlist=inf")
         // Shuffled once at load and looped forever, so the app never has to
         // track a current track.
         << QStringLiteral("--shuffle")
         << QStringLiteral("--no-terminal")
         << QStringLiteral("--really-quiet")
         // Full volume and no attenuation of its own: the system mixer is the
         // volume, and a duck is the only thing this process applies.
         << QStringLiteral("--volume=%1").arg(m_musicDucked ? 0 : 100)
         << QStringLiteral("--input-ipc-server=%1").arg(m_musicSocketPath)
         // Load media-keys script for volume OSD bar and key handling
         << QStringLiteral("--script=%1").arg(m_appRoot + "/scripts/mpv-media-keys.lua")
         // --vo=null creates an OSD surface (so the volume bar renders) but
         // discards video frames — perfect for audio-only playback with visible OSD.
         << QStringLiteral("--vo=null")
         // Everything after this is a file, so an entry starting with '-'
         // cannot be mistaken for an option.
         << QStringLiteral("--")
         << tracks;

    m_musicPaused = false;
    m_music = new QProcess(this);
    // mpv exiting on its own (no network, no readable files) leaves a stale
    // pointer that would make startMusic() a no-op on the next visit.
    connect(m_music, &QProcess::finished, this, [this](int, QProcess::ExitStatus) {
        qInfo("[Weather] music process exited");
        stopMusic();
    });
    // started() fires only when exec actually succeeded. A FailedToStart
    // spawn (dead/missing binary, ENOENT) never reaches here, so announcing
    // "music started" from this slot keeps the log honest: it is not printed
    // for a spawn that failed (WEATHER-MUSIC-SPAWN-FAIL-01). The count is
    // captured because `tracks` is a local.
    connect(m_music, &QProcess::started, this,
            [this, n = static_cast<long long>(tracks.size())]() {
        qInfo("[Weather] music started — %lld track(s)", n);
    });
    m_music->start(bin, args);

    // mpv creates the socket a beat after launch, so a single connect attempt
    // loses the race. Retry with backoff, but never indefinitely: a peer that
    // never listens used to keep this timer hot for the whole process.
    if (!m_musicIpc) {
        m_musicIpc = new QLocalSocket(this);
        configureIpcReadPolicy(m_musicIpc);
        connect(m_musicIpc, &QLocalSocket::connected, this, [this]() {
            m_musicConnect->stop();
            // A listener that shows up after the last retry still wins.
            m_musicIpcAttempts = 0;
            m_musicIpcExhausted = false;
            ++m_musicIpcSequence;
            m_musicApplied = m_musicDucked ? 0.0 : 100.0;
            applyMusicVolume();
        });
        // Count failures rather than timer ticks. The isActive() gate also
        // suppresses the error abort() emits in stopMusic(): teardown stops
        // the timer first, so that error belongs to no retry sequence.
        connect(m_musicIpc, &QLocalSocket::errorOccurred, this,
                [this](QLocalSocket::LocalSocketError error) {
            if (!m_musicConnect || !m_musicConnect->isActive()) return;

            ++m_musicIpcAttempts;
            if (m_musicIpcAttempts >= kMusicIpcMaxAttempts) {
                failMusicIpc(musicIpcErrorReason(error));
                return;
            }
            // 100 ms x5, then 200/400/800/1600 ms, capped at 2 s.
            const int step = qMax(0, m_musicIpcAttempts - 5);
            m_musicConnect->setInterval(qMin(kMusicIpcMaxIntervalMs,
                                             kMusicIpcBaseMs << qMin(step, 5)));
        });
    }
    if (!m_musicConnect) {
        m_musicConnect = new QTimer(this);
        m_musicConnect->setInterval(kMusicIpcBaseMs);
        connect(m_musicConnect, &QTimer::timeout, this, [this]() {
            if (m_musicIpcExhausted) return;
            // Belt-and-braces for a peer that accepts but leaves us wedged in
            // ConnectingState, where the state guard below would keep waiting.
            if (m_musicIpcDeadline.elapsed() > kMusicIpcDeadlineMs) {
                failMusicIpc(QStringLiteral("timeout"));
                return;
            }
            if (m_musicIpc->state() == QLocalSocket::ConnectedState
                || m_musicIpc->state() == QLocalSocket::ConnectingState)
                return;
            m_musicIpc->connectToServer(m_musicSocketPath);
        });
    }

    // Every re-arm is a fresh sequence. Without this a second module visit
    // inherits an exhausted counter and never tries to connect at all.
    ++m_musicIpcSequence;
    m_musicIpcAttempts = 0;
    m_musicIpcExhausted = false;
    m_musicIpcDeadline.restart();
    m_musicConnect->setInterval(kMusicIpcBaseMs);
    m_musicConnect->start();

    emit musicStateChanged();
}

void WeatherBackend::failMusicIpc(const QString &reason) {
    if (m_musicIpcExhausted) return;
    m_musicIpcExhausted = true;
    if (m_musicConnect) m_musicConnect->stop();

    qWarning("[Weather] music IPC unavailable after %d attempt(s): %s — "
             "audio continues, duck/pause/volume control disabled",
             m_musicIpcAttempts, qPrintable(reason));

    // startMusic() runs from Component.onCompleted; a synchronous emit there is
    // dropped while the Loader's item is still under construction. Sequence
    // guards against a queued emit surviving a re-arm or a late connected().
    const quint64 sequence = m_musicIpcSequence;
    QTimer::singleShot(0, this, [this, reason, sequence]() {
        if (m_musicIpcSequence == sequence && m_musicIpcExhausted)
            emit musicIpcFailed(reason);
    });
}

void WeatherBackend::duck_music(bool ducked, int ms) {
    if (m_musicDucked == ducked) return;
    m_musicDucked = ducked;
    startMusicFade(ducked ? 0.0 : 100.0, qMax(0, ms));
}

void WeatherBackend::startMusicFade(double target, int ms) {
    m_musicFadeTo = qBound(0.0, target, 100.0);

    if (!m_musicFade) {
        m_musicFade = new QTimer(this);
        m_musicFade->setInterval(40);       // smooth enough, cheap enough
        connect(m_musicFade, &QTimer::timeout, this, [this]() {
            const double gap = m_musicFadeTo - m_musicApplied;
            if (qAbs(gap) <= qAbs(m_musicFadeStep) || qFuzzyIsNull(m_musicFadeStep)) {
                m_musicApplied = m_musicFadeTo;
                m_musicFade->stop();
            } else {
                m_musicApplied += m_musicFadeStep;
            }
            applyMusicVolume();
        });
    }

    if (ms <= 0) {
        m_musicFade->stop();
        m_musicApplied = m_musicFadeTo;
        applyMusicVolume();
        return;
    }
    const int steps = qMax(1, ms / m_musicFade->interval());
    m_musicFadeStep = (m_musicFadeTo - m_musicApplied) / steps;
    m_musicFade->start();
}

void WeatherBackend::configureIpcReadPolicy(QLocalSocket *socket)
{
    if (!socket) return;
    socket->setReadBufferSize(kMusicIpcReadBufferCap);
    // Parented to the socket, so the handler goes away with it on teardown.
    QObject::connect(socket, &QLocalSocket::readyRead, socket, [socket]() {
        // mpv replies and events are newline-delimited JSON. Every command we
        // send is fire-and-forget — there is no request_id to correlate — so
        // consume the lines and discard them. readLine's cap stops one
        // unterminated line from pinning the buffer; the loop drains to empty.
        while (socket->bytesAvailable() > 0) {
            if (socket->readLine(kMusicIpcReadBufferCap).isEmpty())
                break;
        }
    });
}

void WeatherBackend::applyMusicVolume() {
    if (!m_music || m_music->state() == QProcess::NotRunning) return;
    if (!m_musicIpc || m_musicIpc->state() != QLocalSocket::ConnectedState) return;

    // A fade drives one write every 40 ms. Against a peer that stops reading,
    // QLocalSocket keeps every command in its pending buffer, which grows with
    // no bound. Cap what we queue: once the pending bytes reach the limit,
    // remember the newest desired volume instead of queuing another command.
    // bytesWritten() re-enters this method once the backlog drains, so the
    // coalesced final value is delivered and later fades keep working.
    static constexpr qint64 kPendingWriteCap = 64 * 1024;

    const QJsonObject cmd{
        { QStringLiteral("command"),
          QJsonArray{ QStringLiteral("set_property"), QStringLiteral("volume"),
                      qRound(m_musicApplied) } }
    };
    const QByteArray payload = QJsonDocument(cmd).toJson(QJsonDocument::Compact) + "\n";

    if (m_musicIpc->bytesToWrite() + payload.size() > kPendingWriteCap) {
        m_musicVolumeDeferred = true;
        return;
    }

    // Connect lazily so this fix stays inside applyMusicVolume() and does not
    // touch the IPC setup block. The context object keeps the connection
    // scoped to this backend; it is made once for the socket's lifetime.
    if (!m_musicWriteDrainConnected) {
        connect(m_musicIpc, &QLocalSocket::bytesWritten, this, [this](qint64) {
            if (m_musicVolumeDeferred) applyMusicVolume();
        });
        m_musicWriteDrainConnected = true;
    }

    // Clear before write(): bytesWritten() may be emitted synchronously.
    m_musicVolumeDeferred = false;
    m_musicIpc->write(payload);
}

void WeatherBackend::stopMusic() {
    // Clear retry state before abort(): the error it emits is teardown noise,
    // not a failed connect, and the next startMusic() must begin from zero.
    // Bumping the sequence also drops any failure emit queued for this run.
    ++m_musicIpcSequence;
    m_musicIpcAttempts = 0;
    m_musicIpcExhausted = false;
    if (m_musicConnect) {
        m_musicConnect->stop();
        m_musicConnect->setInterval(kMusicIpcBaseMs);
    }
    if (m_musicIpc)     m_musicIpc->abort();

    if (m_music) {
        QProcess *p = m_music;
        m_music = nullptr;          // cleared first: terminate() can re-enter
        p->disconnect(this);        // this slot via the finished signal
        if (p->state() != QProcess::NotRunning) {
            // Non-blocking teardown: never stall the Qt GUI thread with waitForFinished().
            connect(p, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                    p, [p](int, QProcess::ExitStatus) {
                        p->deleteLater();
                    });
            p->terminate();
            QTimer::singleShot(300, p, [p]() {
                if (p->state() != QProcess::NotRunning) p->kill();
            });
        } else {
            p->deleteLater();
        }
    }
    m_musicPaused = false;
    emit musicStateChanged();
}

void WeatherBackend::toggleMusic() {
    if (!m_music || m_music->state() == QProcess::NotRunning) return;
    if (m_musicIpc->state() != QLocalSocket::ConnectedState) {
        qWarning("[Weather] music IPC not connected — ignoring toggle");
        return;
    }
    m_musicPaused = !m_musicPaused;
    // set_property, not "cycle pause": our idea of the state and mpv's can then
    // never drift apart.
    const QJsonObject cmd{
        { QStringLiteral("command"),
          QJsonArray{ QStringLiteral("set_property"), QStringLiteral("pause"),
                      m_musicPaused } }
    };
    m_musicIpc->write(QJsonDocument(cmd).toJson(QJsonDocument::Compact) + "\n");
    emit musicStateChanged();
}

// ── Location ─────────────────────────────────────────────────────────────────

QStringList WeatherBackend::readListFile(const QString &path) const {
    QStringList lines;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return lines;
    while (!f.atEnd()) {
        const QString candidate = QString::fromUtf8(f.readLine()).trimmed();
        lines << candidate;
    }
    return lines;
}

QStringList WeatherBackend::readLocationLines() const {
    return readListFile(location_file_path());
}

// "42.3601, -71.0589" or "42.3601, -71.0589, BOSTON".
//
// Explicit coordinates are the reliable escape hatch when a place name is
// ambiguous — they never touch the geocoder, so nothing can mis-resolve them.
// The optional label exists because a name cannot be recovered from
// coordinates: Open-Meteo's geocoder is forward-only, and the forecast response
// carries only a timezone, which would label a Massachusetts town "NEW YORK".
bool WeatherBackend::parseCoordLine(const QString &line, double *lat, double *lon,
                                    QString *label) {
    const QStringList parts = line.split(QLatin1Char(','));
    if (parts.size() < 2) return false;
    bool okLat = false, okLon = false;
    const double la = parts.at(0).trimmed().toDouble(&okLat);
    const double lo = parts.at(1).trimmed().toDouble(&okLon);
    if (!okLat || !okLon) return false;
    // QString::toDouble() accepts "nan" and "inf" with ok=true, and NaN slips
    // through both range comparisons below. Such a line used to be written to
    // weather_location.txt and requested from the forecast API as latitude=nan.
    if (!std::isfinite(la) || !std::isfinite(lo)) return false;
    if (la < -90.0 || la > 90.0 || lo < -180.0 || lo > 180.0) return false;

    const QString given = parts.mid(2).join(QLatin1Char(',')).trimmed();
    *lat = la;
    *lon = lo;
    *label = given.isEmpty()
        ? QStringLiteral("%1, %2").arg(la, 0, 'f', 4).arg(lo, 0, 'f', 4)
        : given.toUpper();
    return true;
}

void WeatherBackend::resolveLocation() {
    QFile probe(location_file_path());
    if (!probe.exists())                                    { emitError(QStringLiteral("missing"));    return; }
    if (!probe.open(QIODevice::ReadOnly | QIODevice::Text)) { emitError(QStringLiteral("unreadable")); return; }
    probe.close();

    const QStringList lines = readLocationLines();
    if (lines.isEmpty()) { emitError(QStringLiteral("empty")); return; }

    // Find index of first non-comment, non-blank line as primary location.
    int primaryIdx = -1;
    for (int i = 0; i < lines.size(); ++i) {
        if (!lines.at(i).isEmpty() && !lines.at(i).startsWith(QLatin1Char('#'))) {
            primaryIdx = i;
            break;
        }
    }
    if (primaryIdx < 0) {
        emitError(QStringLiteral("invalid_location"));
        return;
    }
    const QString primary = lines.at(primaryIdx);
    // All other lines (including comments and blanks) become the extras list.
    QStringList others;
    for (int i = 0; i < lines.size(); ++i) {
        if (i != primaryIdx) others << lines.at(i);
    }

    double lat = 0.0, lon = 0.0;
    QString label;
    if (parseCoordLine(primary, &lat, &lon, &label)) {
        m_locationName = label;
        m_lat = lat;
        m_lon = lon;
        m_resolved = true;
        m_resolvedFrom = primary;
        qInfo("[Weather] using explicit coordinates -> %s (%.4f, %.4f)",
              qPrintable(m_locationName), m_lat, m_lon);
        fetchWeather();
        resolveStations();
        m_refresh->start();
        resolveOthers(others);
        return;
    }

    geocodeLine(primary, [this, primary, others](bool ok, QString name,
                                                 double la, double lo) {
        if (!ok) { emitError(name); return; }   // name carries the reason here
        m_locationName = name;
        m_lat = la;
        m_lon = lo;
        m_resolved = true;
        m_resolvedFrom = primary;
        qInfo("[Weather] resolved \"%s\" -> %s (%.4f, %.4f)",
              qPrintable(primary), qPrintable(m_locationName), m_lat, m_lon);
        fetchWeather();
        resolveStations();
        m_refresh->start();
        resolveOthers(others);
    });
}

// Everything cached from a previous point belongs to that point. Called on a
// LOCATION change before the new resolve starts; the epoch makes replies from
// the old point harmless even if they land after this function returns.
void WeatherBackend::retireLocationState() {
    ++m_locationEpoch;
    m_stations.clear();
    m_stationsResolved = false;
    m_obs.clear();
    m_obsTime = QDateTime();
    m_obsStation.clear();
    m_otherStations.clear();
    m_otherObs.clear();
    m_otherObsTime.clear();
    m_otherRowPoint.clear();
    m_otherIsDay.clear();
    m_aqiEu = -1.0;
    m_aqiUs = -1.0;
    m_hasData = false;
    m_current.clear();
    m_forecast.clear();
    m_almanac.clear();
    m_otherLocations.clear();
}

// Applies the LOCATION setting (#37): the picker composed an explicit
// "lat, lon" spec, so write it as the new primary line of weather_location.txt
// — same text the conf edit would have carried, extras kept — then re-resolve
// through the very same path start() takes. The refresh timer stops first:
// the re-resolve restarts it, and double-starting would leak a running timer.
void WeatherBackend::applyLocationSetting(const QString &spec)
{
    const QString trimmed = spec.trimmed();
    if (trimmed.isEmpty()) return;
    // Reject a coordinate-shaped spec that is not a coordinate: QString's
    // toDouble() accepts "nan", and range checks alone do not catch it.
    double probeLat = 0.0, probeLon = 0.0;
    if (isNumericPair(trimmed, &probeLat, &probeLon)
        && (!std::isfinite(probeLat) || !std::isfinite(probeLon)
            || probeLat < -90.0 || probeLat > 90.0
            || probeLon < -180.0 || probeLon > 180.0)) {
        qWarning("[Weather] LOCATION rejected: invalid coordinates \"%s\"",
                 qPrintable(trimmed));
        emitError(QStringLiteral("invalid_coordinates"));
        return;
    }

    QStringList lines = readLocationLines();
    if (lines.isEmpty())
        lines << trimmed;
    else {
        // Replace the first non-comment, non-blank line (the coordinate line),
        // preserving any comment or blank lines that appear before it.
        int coordIdx = -1;
        for (int i = 0; i < lines.size(); ++i) {
            if (!lines.at(i).isEmpty() && !lines.at(i).startsWith(QLatin1Char('#'))) {
                coordIdx = i;
                break;
            }
        }
        if (coordIdx >= 0) {
            lines.replace(coordIdx, trimmed);
        } else {
            // No existing coordinate line found; prepend the new one.
            lines.prepend(trimmed);
        }
    }

    const QString path = location_file_path();
    // Crash-safe write: QSaveFile stages the new content in the same
    // directory and commit() swaps it in atomically. On any failure the
    // live file stays byte-identical and in-memory location state is not
    // mutated.
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        qWarning("[Weather] location setting not applied: %s", qPrintable(path));
        qWarning("[Weather] location setting not applied: %s: %s",
                 qPrintable(path), qPrintable(file.errorString()));
        emitError(QStringLiteral("unwritable_location"));
        return;
    }
    const QByteArray data = (lines.join(QLatin1Char('\n')) + QLatin1Char('\n')).toUtf8();
    const qint64 written = file.write(data);
    if (written != data.size()) {
        qWarning("[Weather] location write failed on %s (%lld of %lld bytes): %s",
                 qPrintable(path), static_cast<long long>(written),
                 static_cast<long long>(data.size()), qPrintable(file.errorString()));
        file.cancelWriting();
        emitError(QStringLiteral("unwritable_location"));
        return;
    }
    if (!file.commit()) {
        qWarning("[Weather] location commit failed on %s: %s",
                 qPrintable(path), qPrintable(file.errorString()));
        emitError(QStringLiteral("unwritable_location"));
        return;
    }
qInfo("[Weather] LOCATION set: primary line -> %s", qPrintable(trimmed));

    // Mutate in-memory state only after the write is durably committed.
    if (m_resolved) {
        if (m_refresh) m_refresh->stop();
        m_resolved = false;
    }
    retireLocationState();
    resolveLocation();
}

// Geocodes one "Name, qualifier, ..." line. Reports failure through `done` with
// ok=false and the reason in the name argument, so callers decide whether a
// failure is fatal (the primary location) or just skipped (an extra).
void WeatherBackend::geocodeLine(const QString &line,
                                 const std::function<void(bool, QString, double, double)> &done) {
    // Open-Meteo's geocoder matches a bare place name, so send only the part
    // before the first comma. Everything after it disambiguates the results.
    const QStringList segments = line.split(QLatin1Char(','));
    const QString name = segments.first().trimmed();
    QStringList qualifiers;
    for (int i = 1; i < segments.size(); ++i) {
        const QString q = segments.at(i).trimmed();
        if (!q.isEmpty()) qualifiers << q;
    }

    QUrl url(endpointUrl("MP240_WEATHER_GEOCODE_URL", kGeocodeUrl));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("name"),     name);
    q.addQueryItem(QStringLiteral("count"),    QStringLiteral("10"));
    q.addQueryItem(QStringLiteral("language"), QStringLiteral("en"));
    q.addQueryItem(QStringLiteral("format"),   QStringLiteral("json"));
    url.setQuery(q);

    QNetworkReply *reply = m_nam->get(QNetworkRequest(url));
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, line, name, qualifiers, done]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            qWarning("[Weather] geocode failed for \"%s\": %s",
                     qPrintable(line), qPrintable(reply->errorString()));
            done(false, QStringLiteral("network"), 0.0, 0.0);
            return;
        }
        const QJsonArray results =
            QJsonDocument::fromJson(reply->readAll()).object()["results"].toArray();
        if (results.isEmpty()) {
            done(false, QStringLiteral("notfound"), 0.0, 0.0);
            return;
        }

        // Score every result against every qualifier and take the best. Results
        // arrive ordered by population, so a plain first-match would always pick
        // the biggest city of that name regardless of the state or country
        // asked for — "Portland, ME, USA" would land in Oregon.
        QJsonObject chosen = results.first().toObject();
        if (!qualifiers.isEmpty()) {
            int bestScore = -1;
            for (const QJsonValue &v : results) {
                const QJsonObject o = v.toObject();
                int score = 0;
                for (const QString &qq : qualifiers)
                    if (qualifierMatches(o, qq)) ++score;
                // Strictly greater keeps population order as the tie-break.
                if (score > bestScore) { bestScore = score; chosen = o; }
            }
            if (bestScore == 0)
                qWarning("[Weather] no result matched any qualifier in \"%s\" — "
                         "falling back to the most populous match", qPrintable(line));
        }
        done(true, chosen["name"].toString(name).toUpper(),
             chosen["latitude"].toDouble(), chosen["longitude"].toDouble());
    });
}

// Extras are resolved once, then fetched together. A failure here is skipped
// rather than fatal: one unrecognised extra should not take out the whole
// module, and the primary location is what the rest of the screens need.
void WeatherBackend::resolveOthers(const QStringList &lines) {
    m_otherPoints.clear();
    m_pendingOthers = 0;
    if (lines.isEmpty()) { fetchOthers(); return; }

    // Slots are pre-allocated and filled by index, not appended on completion:
    // the geocode calls run concurrently and finish in arbitrary order, so
    // appending put the rows in whatever order the network happened to answer.
    // The listed order is the user's, and it should survive.
    m_otherPoints = QVariantList(lines.size());

    for (int i = 0; i < lines.size(); ++i) {
        const QString line = lines.at(i);
        double lat = 0.0, lon = 0.0;
        QString label;
        if (parseCoordLine(line, &lat, &lon, &label)) {
            m_otherPoints[i] = QVariantMap{
                { "name", label }, { "lat", lat }, { "lon", lon } };
            continue;
        }
        ++m_pendingOthers;
        geocodeLine(line, [this, line, i](bool ok, QString name, double la, double lo) {
            if (ok) {
                m_otherPoints[i] = QVariantMap{
                    { "name", name }, { "lat", la }, { "lon", lo } };
            } else {
                // One unrecognised extra should not take out the module — skip
                // it and keep the rest. Its slot stays empty and is dropped below.
                qWarning("[Weather] skipping other location \"%s\" (%s)",
                         qPrintable(line), qPrintable(name));
            }
            if (--m_pendingOthers <= 0) {
                m_otherPoints.removeIf([](const QVariant &v) { return v.toMap().isEmpty(); });
                fetchOthers();
                // Only once the skipped extras are gone — the station map is
                // keyed by index into the final list.
                resolveOtherStations();
            }
        });
    }
    if (m_pendingOthers == 0) {
        m_otherPoints.removeIf([](const QVariant &v) { return v.toMap().isEmpty(); });
        fetchOthers();
        resolveOtherStations();
    }
}

// ── Weather ──────────────────────────────────────────────────────────────────

void WeatherBackend::fetchWeather() {
    if (!m_resolved) return;
    const quint64 requestGeneration = ++m_weatherRequestGeneration;
    const bool us = useUsUnits();
    const quint64 epoch = m_locationEpoch;

    QUrl url(endpointUrl("MP240_WEATHER_FORECAST_URL", kForecastUrl));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("latitude"),  QString::number(m_lat, 'f', 4));
    q.addQueryItem(QStringLiteral("longitude"), QString::number(m_lon, 'f', 4));
    q.addQueryItem(QStringLiteral("current"),
                   QStringLiteral("temperature_2m,relative_humidity_2m,dew_point_2m,"
                                  "pressure_msl,wind_speed_10m,wind_direction_10m,"
                                  "visibility,weather_code,is_day,uv_index"));
    q.addQueryItem(QStringLiteral("daily"),
                   QStringLiteral("temperature_2m_min,temperature_2m_max,"
                                  "weather_code,sunrise,sunset"));
    q.addQueryItem(QStringLiteral("forecast_days"), QStringLiteral("3"));
    q.addQueryItem(QStringLiteral("timezone"), QStringLiteral("auto"));
    q.addQueryItem(QStringLiteral("temperature_unit"),
                   us ? QStringLiteral("fahrenheit") : QStringLiteral("celsius"));
    q.addQueryItem(QStringLiteral("wind_speed_unit"),
                   us ? QStringLiteral("mph") : QStringLiteral("kmh"));
    url.setQuery(q);

    QNetworkReply *reply = m_nam->get(QNetworkRequest(url));
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, us, requestGeneration, epoch]() {
        reply->deleteLater();
        if (requestGeneration != m_weatherRequestGeneration) return;
        if (epoch != m_locationEpoch) return;
        if (reply->error() != QNetworkReply::NoError) {
            qWarning("[Weather] fetch failed: %s", qPrintable(reply->errorString()));
            emit fetchError(reply->errorString());
            return;
        }

        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        const QJsonObject cur  = root["current"].toObject();
        if (cur.isEmpty()) {
            emit fetchError(QStringLiteral("empty response"));
            return;
        }

        m_utcOffset = root["utc_offset_seconds"].toInt();

        const double windSpeed = netNumber(cur, QLatin1String("wind_speed_10m"));
        // Visibility is always metres regardless of the unit parameters, so it
        // is the one field converted by hand.
        const double visMetres  = netNumber(cur, QLatin1String("visibility"));

        // Only Open-Meteo knows whether the sun is up — a station reports sky
        // and weather, not daylight — so this is cached for the observation
        // overlay to reuse rather than derived per source.
        m_isDay = cur["is_day"].toInt(1) != 0;

        QVariantMap m;
        const int code = cur["weather_code"].toInt();
        m["condition"]     = conditionForCode(code);
        // Always populated, whichever source ends up winning, so anything
        // mapping from the code has a single field to read.
        m["conditionCode"] = code;
        m["iconName"]      = iconForCode(code, m_isDay);
        m["temperature"] = QString::number(netRound(cur, QLatin1String("temperature_2m"), -100.0, 100.0)) + QStringLiteral("°");
        m["humidity"]    = QString::number(netRound(cur, QLatin1String("relative_humidity_2m"), 0.0, 100.0)) + QStringLiteral("%");
        m["dewPoint"]    = QString::number(netRound(cur, QLatin1String("dew_point_2m"), -100.0, 100.0)) + QStringLiteral("°");
        m["pressure"]    = us
            ? QString::number(cur["pressure_msl"].toDouble() * 0.0295299830714, 'f', 2)
              + QStringLiteral(" INHG")
            : QString::number(cur["pressure_msl"].toDouble(), 'f', 1) + QStringLiteral(" MB");
        m["wind"] = QStringLiteral("%1 %2")
                        .arg(cardinal(netNumber(cur, QLatin1String("wind_direction_10m"))))
                        .arg(boundedRound(windSpeed, -200.0, 600.0));
        m["visibility"] = us
            ? QString::number(boundedRound(visMetres / 1609.344, 0.0, 100.0)) + QStringLiteral(" MI.")
            : QString::number(boundedRound(visMetres / 1000.0, 0.0, 200.0))   + QStringLiteral(" KM");
        if (cur.contains(QStringLiteral("uv_index"))) {
            const int uv = netRound(cur, QLatin1String("uv_index"), 0.0, 20.0);
            m["uvIndex"] = QString::number(uv) + QStringLiteral(" ")
                         + uvCategory(netNumber(cur, QLatin1String("uv_index")));
        }

        m_current = m;
        // m_current has just been rebuilt from scratch, so any station values
        // that arrived earlier are gone. Re-apply them here rather than only
        // where the observation lands — the two requests are concurrent and
        // either can be the one that finishes last.
        applyObservation();
        applyAirQuality();
        buildForecast(root["daily"].toObject());
        buildAlmanac(root["daily"].toObject());
        m_hasData = true;
        emit dataChanged();
    });
    fetchAirQuality();
}

// ── Station observations ─────────────────────────────────────────────────────
//
// Open-Meteo's weather_code is model output for a grid cell of several km, not
// an observation, and its sky codes (0–3) carry an implicit "and nothing is
// falling" — so a small timing error in the model reads on screen as OVERCAST
// while it is raining outside. Where the NWS has a station nearby, it reports
// what is actually happening, and reports sky and present weather separately.
//
// This runs alongside fetchWeather() rather than instead of it: the forecast
// and almanac screens need Open-Meteo regardless, so overlaying the observation
// makes the fallback free. Nothing here is fatal — outside the US /points 404s
// and the module simply keeps the model's values, which is what every non-US
// location gets.

// Two hops: the grid point names a station list, the list is ordered
// nearest-first. Answers with an empty list for anywhere the NWS doesn't cover
// or doesn't have a station close enough — never with an error, because neither
// is one.
void WeatherBackend::resolveStationsFor(double lat, double lon,
                                        const std::function<void(const QStringList &)> &done) {
    const QUrl url(nwsUrl(QStringLiteral("/points/%1,%2")
                              .arg(lat, 0, 'f', 4)
                              .arg(lon, 0, 'f', 4)));

    QNetworkReply *reply = m_nam->get(nwsRequest(url));
    connect(reply, &QNetworkReply::finished, this, [this, reply, lat, lon, done]() {
        reply->deleteLater();
        if (reply->error() == QNetworkReply::TimeoutError) {
            qWarning("[Weather] NWS points request timed out for %.4f,%.4f: %s",
                     lat, lon, qPrintable(reply->errorString()));
            emit fetchError(reply->errorString());
            done({});
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            // Expected for anywhere the NWS doesn't cover — a 404 here is the
            // normal non-US path, not a problem worth warning about.
            qInfo("[Weather] no NWS coverage for %.4f,%.4f (%s) — using model data",
                  lat, lon, qPrintable(reply->errorString()));
            done({});
            return;
        }
        const QJsonObject props =
            QJsonDocument::fromJson(reply->readAll()).object()["properties"].toObject();
        const QString stationsUrl = props["observationStations"].toString();
        if (stationsUrl.isEmpty()) { done({}); return; }

        QNetworkReply *sr = m_nam->get(nwsRequest(QUrl(stationsUrl)));
        connect(sr, &QNetworkReply::finished, this, [this, sr, lat, lon, done]() {
            sr->deleteLater();
            if (sr->error() == QNetworkReply::TimeoutError) {
                qWarning("[Weather] station list request timed out for %.4f,%.4f: %s",
                         lat, lon, qPrintable(sr->errorString()));
                emit fetchError(sr->errorString());
                done({});
                return;
            }
            if (sr->error() != QNetworkReply::NoError) {
                qWarning("[Weather] station list failed: %s", qPrintable(sr->errorString()));
                done({});
                return;
            }
            const QJsonArray features =
                QJsonDocument::fromJson(sr->readAll()).object()["features"].toArray();

            // Already ordered nearest-first for the grid point, so this only
            // drops the ones too far away to be describing our weather.
            QStringList stations;
            for (const QJsonValue &v : features) {
                if (stations.size() >= kMaxStations) break;
                const QJsonObject f = v.toObject();
                const QJsonArray coords = f["geometry"].toObject()["coordinates"].toArray();
                if (coords.size() < 2) continue;
                const double km = distanceKm(lat, lon,
                                             coords.at(1).toDouble(), coords.at(0).toDouble());
                if (km > kMaxStationKm) continue;
                const QString id =
                    f["properties"].toObject()["stationIdentifier"].toString();
                if (!id.isEmpty()) stations << id;
            }
            if (stations.isEmpty())
                qInfo("[Weather] no reporting station within %.0f km of %.4f,%.4f — "
                      "using model data", kMaxStationKm, lat, lon);
            done(stations);
        });
    });
}

// Walks the station list until one answers with something current. Stations go
// offline for days at a time, so every failure falls through to the next
// nearest rather than giving up. Answers with an empty map when none do.
void WeatherBackend::fetchObservationChain(
        const QStringList &stations, int index,
        const std::function<void(const QVariantMap &, const QDateTime &,
                                 const QString &)> &done) {
    if (index < 0 || index >= stations.size()) { done({}, {}, {}); return; }
    const QString station = stations.at(index);

    const QUrl url(nwsUrl(QStringLiteral("/stations/%1/observations/latest")
                              .arg(station)));

    QNetworkReply *reply = m_nam->get(nwsRequest(url));
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, stations, index, station, done]() {
        reply->deleteLater();

        const auto next = [this, stations, index, station, done](const char *why) {
            qInfo("[Weather] %s at %s — trying next station", why, qPrintable(station));
            fetchObservationChain(stations, index + 1, done);
        };

        if (reply->error() == QNetworkReply::TimeoutError) {
            qWarning("[Weather] observation at %s timed out: %s",
                     qPrintable(station), qPrintable(reply->errorString()));
            emit fetchError(reply->errorString());
            next("observation timeout");
            return;
        }

        if (reply->error() != QNetworkReply::NoError) { next("observation failed"); return; }

        const QJsonObject props =
            QJsonDocument::fromJson(reply->readAll()).object()["properties"].toObject();
        if (props.isEmpty()) { next("empty observation"); return; }

        const QDateTime stamp =
            QDateTime::fromString(props["timestamp"].toString(), Qt::ISODate);
        if (!stamp.isValid()
            || stamp.secsTo(QDateTime::currentDateTimeUtc()) > kObsMaxAgeSec) {
            next("stale observation");
            return;
        }

        done(parseObservation(props), stamp, station);
    });
}

void WeatherBackend::resolveStations() {
    if (m_stationsResolved || !m_resolved) return;
    m_stationsResolved = true;   // one attempt per location, however it ends

    // A LOCATION change invalidates every reply already in flight. Without the
    // epoch check, a station list from the old city lands after the new point
    // resolves and its observation is overlaid on the new forecast.
    const quint64 epoch = m_locationEpoch;
    resolveStationsFor(m_lat, m_lon, [this, epoch](const QStringList &stations) {
        if (epoch != m_locationEpoch) return;
        m_stations = stations;
        if (m_stations.isEmpty()) return;
        qInfo("[Weather] observation stations: %s", qPrintable(m_stations.join(", ")));
        fetchObservation();
    });
}

void WeatherBackend::fetchObservation() {
    if (m_stations.isEmpty()) return;
    const quint64 epoch = m_locationEpoch;
    fetchObservationChain(m_stations, 0,
                          [this, epoch](const QVariantMap &obs, const QDateTime &stamp,
                                 const QString &station) {
        if (epoch != m_locationEpoch) return;
        if (obs.isEmpty()) return;   // every station tried; keep the model's values
        m_obs        = obs;
        m_obsTime    = stamp;
        m_obsStation = station;
        qInfo("[Weather] observations from %s (%s) -> %s", qPrintable(station),
              qPrintable(stamp.toString(Qt::ISODate)),
              qPrintable(conditionForCode(obs["conditionCode"].toInt())));

        applyObservation();
        emit dataChanged();
    });
}

void WeatherBackend::applyObservation() {
    if (m_obs.isEmpty() || m_current.isEmpty()) return;
    // Checked here rather than at fetch time: the refresh timer keeps running
    // while a station is down, and the last good observation must stop being
    // displayed once it ages out, not merely stop being replaced.
    if (!m_obsTime.isValid()
        || m_obsTime.secsTo(QDateTime::currentDateTimeUtc()) > kObsMaxAgeSec) return;

    const bool us = useUsUnits();
    // NWS always answers in metric — degC, km/h, metres, Pa — so this converts
    // independently of the unit parameters sent to Open-Meteo.
    const auto toF   = [](double c)  { return c * 9.0 / 5.0 + 32.0; };
    const auto has   = [this](const char *k) { return m_obs.value(QLatin1String(k)).isValid(); };
    const auto num   = [this](const char *k) { return netNumber(m_obs, QLatin1String(k)); };
    const auto temp  = [&](double c) {
        return QString::number(boundedRound(us ? toF(c) : c, -100.0, 150.0)) + QStringLiteral("°");
    };

    if (has("conditionCode")) {
        const int code = m_obs["conditionCode"].toInt();
        m_current["condition"]     = conditionForCode(code);
        m_current["conditionCode"] = code;
        m_current["iconName"]      = iconForCode(code, m_isDay);
    }
    if (has("temperature")) m_current["temperature"] = temp(num("temperature"));
    if (has("dewPoint"))    m_current["dewPoint"]    = temp(num("dewPoint"));
    if (has("humidity"))
        m_current["humidity"] = QString::number(boundedRound(num("humidity"), 0.0, 100.0)) + QStringLiteral("%");
    if (has("pressure")) {
        const double hPa = num("pressure") / 100.0;   // NWS reports pascals
        m_current["pressure"] = us
            ? QString::number(hPa * 0.0295299830714, 'f', 2) + QStringLiteral(" INHG")
            : QString::number(hPa, 'f', 1) + QStringLiteral(" MB");
    }
    // Direction is null when the wind is calm or variable, and a bearing is the
    // half of this line that can't be omitted — leave the model's value.
    if (has("windDir") && has("windSpeed")) {
        const double kmh = num("windSpeed");
        m_current["wind"] = QStringLiteral("%1 %2")
                                .arg(cardinal(num("windDir")))
                                .arg(boundedRound(us ? kmh / 1.609344 : kmh, -200.0, 600.0));
    }
    if (has("visibility")) {
        const double m = num("visibility");
        m_current["visibility"] = us
            ? QString::number(boundedRound(m / 1609.344, 0.0, 100.0)) + QStringLiteral(" MI.")
            : QString::number(boundedRound(m / 1000.0, 0.0, 200.0))   + QStringLiteral(" KM");
    }
}

// ── Air quality ──────────────────────────────────────────────────────────────
// A separate Open-Meteo host, same coordinates and free tier as the forecast
// call. Nothing here is fatal: regions the air-quality model doesn't cover
// answer without the layers we ask for, and the line simply never appears.
void WeatherBackend::fetchAirQuality() {
    if (!m_resolved) return;
    QUrl url(endpointUrl("MP240_WEATHER_AIR_QUALITY_URL", kAirQualityUrl));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("latitude"),  QString::number(m_lat, 'f', 4));
    q.addQueryItem(QStringLiteral("longitude"), QString::number(m_lon, 'f', 4));
    q.addQueryItem(QStringLiteral("current"),
                   QStringLiteral("european_aqi,us_aqi"));
    url.setQuery(q);

    const quint64 epoch = m_locationEpoch;
    QNetworkReply *reply = m_nam->get(QNetworkRequest(url));
    connect(reply, &QNetworkReply::finished, this, [this, reply, epoch]() {
        reply->deleteLater();
        if (epoch != m_locationEpoch) return;
        if (reply->error() != QNetworkReply::NoError) {
            qWarning("[Weather] air-quality fetch failed: %s",
                     qPrintable(reply->errorString()));
            return; // keep last good value
        }
        const QJsonObject cur = QJsonDocument::fromJson(reply->readAll())
                                    .object()["current"].toObject();
        if (cur.isEmpty()) {
            qWarning("[Weather] air-quality response has no current object");
            return;
        }
        // Keep both scales raw. The Units setting picks the label at display
        // time, so a units flip can reformat instantly with no stale scale.
        const auto layer = [&cur](const char *key) -> double {
            const QJsonValue v = cur.value(QLatin1String(key));
            return (v.isNull() || !v.isDouble()) ? -1.0 : v.toDouble();
        };
        const double eu = layer("european_aqi");
        const double us = layer("us_aqi");
        if (eu < 0.0 && us < 0.0) {
            qInfo("[Weather] air-quality layers not offered for this location");
            return;
        }
        m_aqiEu = eu;
        m_aqiUs = us;
        applyAirQuality();
    });
}

void WeatherBackend::applyAirQuality() {
    if (m_current.isEmpty()) return;
    const bool us = useUsUnits();
    const double v = us ? m_aqiUs : m_aqiEu;
    if (v < 0.0) {
        m_current.remove(QStringLiteral("airQuality"));
        return;
    }
    m_current[QStringLiteral("airQuality")] = us
        ? QStringLiteral("%1 %2").arg(boundedRound(v, 0.0, 500.0)).arg(aqiCategoryUs(v))
        : QStringLiteral("%1 %2").arg(v, 0, 'f', 1).arg(aqiCategoryEu(v));
}

void WeatherBackend::buildForecast(const QJsonObject &daily) {
    m_forecast.clear();
    const QJsonArray times = daily["time"].toArray();
    const QJsonArray mins  = daily["temperature_2m_min"].toArray();
    const QJsonArray maxs  = daily["temperature_2m_max"].toArray();
    const QJsonArray codes = daily["weather_code"].toArray();
    if (times.isEmpty()) return;

    for (int i = 0; i < times.size(); ++i) {
        const QDate date = QDate::fromString(times.at(i).toString(), Qt::ISODate);
        QVariantMap day;
        day["name"] = date.isValid()
            ? QLocale::c().dayName(date.dayOfWeek(), QLocale::LongFormat).toUpper()
            : QString();
        // Always daytime: a forecast for a whole day is a daytime
        // characterisation, so these columns never show a moon.
        const int code = codes.at(i).toInt();
        day["condition"] = conditionShortForCode(code, true);
        day["iconName"]  = iconForCode(code, true);
        day["lo"] = QString::number(boundedRound(mins.at(i).toDouble(), -100.0, 100.0));
        day["hi"] = QString::number(boundedRound(maxs.at(i).toDouble(), -100.0, 100.0));

        m_forecast.append(day);
    }
}

// ── Moon phases ──────────────────────────────────────────────────────────────
//
// Meeus, "Astronomical Algorithms", ch. 49, truncated to the principal periodic
// terms (the planetary A1..A14 corrections contribute well under an hour and are
// omitted). Accuracy of a few minutes, which matters more than it sounds: the
// naive mean-synodic approximation is off by up to ~0.6 days, enough to move a
// phase across midnight and print the wrong date — it disagreed with a reference
// frame on two of the four phases.
//
// Open-Meteo has no moon data, so this is computed rather than fetched.
namespace {

double phaseJde(double k, double phase) {
    k += phase;
    const double T = k / 1236.85;
    double jde = 2451550.09766 + 29.530588861 * k + 0.00015437 * T * T
               - 0.000000150 * T * T * T + 0.00000000073 * T * T * T * T;

    const double E  = 1 - 0.002516 * T - 0.0000074 * T * T;
    const double M  = qDegreesToRadians(2.5534 + 29.10535670 * k
                                        - 0.0000014 * T * T - 0.00000011 * T * T * T);
    const double Mp = qDegreesToRadians(201.5643 + 385.81693528 * k
                                        + 0.0107582 * T * T + 0.00001238 * T * T * T);
    const double F  = qDegreesToRadians(160.7108 + 390.67050284 * k
                                        - 0.0016118 * T * T - 0.00000227 * T * T * T);
    const double Om = qDegreesToRadians(124.7746 - 1.56375588 * k
                                        + 0.0020672 * T * T + 0.00000215 * T * T * T);

    const bool isQuarter = (phase == 0.25 || phase == 0.75);
    if (!isQuarter) {
        const bool isNew = (phase == 0.0);
        jde += (isNew ? -0.40720 : -0.40614) * qSin(Mp)
             + (isNew ?  0.17241 :  0.17302) * E * qSin(M)
             + (isNew ?  0.01608 :  0.01614) * qSin(2 * Mp)
             + (isNew ?  0.01039 :  0.01043) * qSin(2 * F)
             + (isNew ?  0.00739 :  0.00734) * E * qSin(Mp - M)
             + (isNew ? -0.00514 : -0.00515) * E * qSin(Mp + M)
             + (isNew ?  0.00208 :  0.00209) * E * E * qSin(2 * M)
             - 0.00111 * qSin(Mp - 2 * F) - 0.00057 * qSin(Mp + 2 * F)
             + 0.00056 * E * qSin(2 * Mp + M) - 0.00042 * qSin(3 * Mp)
             + 0.00042 * E * qSin(M + 2 * F) + 0.00038 * E * qSin(M - 2 * F)
             - 0.00024 * E * qSin(2 * Mp - M) - 0.00017 * qSin(Om)
             - 0.00007 * qSin(Mp + 2 * M);
    } else {
        jde += -0.62801 * qSin(Mp) + 0.17172 * E * qSin(M)
             - 0.01183 * E * qSin(Mp + M) + 0.00862 * qSin(2 * Mp)
             + 0.00804 * qSin(2 * F) + 0.00454 * E * qSin(Mp - M)
             + 0.00204 * E * E * qSin(2 * M) - 0.00180 * qSin(Mp - 2 * F)
             - 0.00070 * qSin(Mp + 2 * F) - 0.00040 * qSin(3 * Mp)
             - 0.00034 * E * qSin(2 * Mp - M) + 0.00032 * E * qSin(M + 2 * F)
             + 0.00032 * E * qSin(M - 2 * F) - 0.00028 * E * E * qSin(Mp + 2 * M)
             + 0.00027 * E * qSin(2 * Mp + M) - 0.00017 * qSin(Om);
        const double W = 0.00306 - 0.00038 * E * qCos(M) + 0.00026 * qCos(Mp)
                       - 0.00002 * qCos(Mp - M) + 0.00002 * qCos(Mp + M)
                       + 0.00002 * qCos(2 * F);
        jde += (phase == 0.25) ? W : -W;
    }
    return jde;
}

QDateTime jdToUtc(double jd) {
    // QTimeZone::utc(), not Qt::UTC: the time-spec overload is deprecated as of
    // Qt 6.9. QTimeZone::utc() has existed since Qt 5.2, so it warns on nothing
    // — unlike QTimeZone::UTC, which would need Qt 6.5+ and break a build on a
    // distro Qt 6.4 (Debian bookworm).
    return QDateTime::fromMSecsSinceEpoch(
        qint64((jd - 2440587.5) * 86400.0 * 1000.0), QTimeZone::utc());
}

} // namespace

void WeatherBackend::buildAlmanac(const QJsonObject &daily) {
    QVariantMap almanac;
    const bool h12 = useTwelveHour();
    const QString timeFmt = h12 ? QStringLiteral("h:mm AP") : QStringLiteral("HH:mm");

    // Sunrise/sunset for the first two days. timezone=auto means these are
    // already local to the forecast location.
    const QJsonArray times   = daily["time"].toArray();
    const QJsonArray sunrise = daily["sunrise"].toArray();
    const QJsonArray sunset  = daily["sunset"].toArray();
    QVariantList days;
    for (int i = 0; i < qMin(2, times.size()); ++i) {
        const QDate date = QDate::fromString(times.at(i).toString(), Qt::ISODate);
        const QDateTime rise = QDateTime::fromString(sunrise.at(i).toString(), Qt::ISODate);
        const QDateTime set  = QDateTime::fromString(sunset.at(i).toString(),  Qt::ISODate);
        days.append(QVariantMap{
            { "name", date.isValid()
                  ? QLocale::c().dayName(date.dayOfWeek(), QLocale::LongFormat).toUpper()
                  : QString() },
            { "sunrise", rise.isValid() ? QLocale::c().toString(rise, timeFmt).toUpper() : QString() },
            { "sunset",  set.isValid()  ? QLocale::c().toString(set,  timeFmt).toUpper() : QString() },
        });
    }
    almanac["days"] = days;

    // Next occurrence of each principal phase, in chronological order.
    const QDateTime nowUtc = QDateTime::currentDateTimeUtc();
    const double jdNow = nowUtc.toMSecsSinceEpoch() / 86400000.0 + 2440587.5;
    const QDate today = nowUtc.date();
    const double kBase = std::floor((today.year() + today.dayOfYear() / 365.25 - 2000.0) * 12.3685);

    QList<QPair<double, QString>> found;
    const QList<QPair<double, QString>> wanted = {
        { 0.00, QStringLiteral("NEW")   }, { 0.25, QStringLiteral("FIRST") },
        { 0.50, QStringLiteral("FULL")  }, { 0.75, QStringLiteral("LAST")  },
    };
    for (const auto &w : wanted) {
        for (int dk = -2; dk <= 3; ++dk) {
            const double jde = phaseJde(kBase + dk, w.first);
            if (jde > jdNow) { found.append({ jde, w.second }); break; }
        }
    }
    std::sort(found.begin(), found.end(),
              [](const QPair<double, QString> &a, const QPair<double, QString> &b) {
                  return a.first < b.first;
              });

    QVariantList moons;
    for (const auto &f : found) {
        // Render in the forecast location's timezone, not UTC. A phase at
        // 02:23 UTC is the previous evening in New York — getting this wrong
        // shifts the printed date by a day for roughly a third of all phases.
        const QDate local = jdToUtc(f.first).addSecs(m_utcOffset).date();
        moons.append(QVariantMap{
            { "name", f.second },
            { "date", QLocale::c().toString(local, QStringLiteral("MMM d")).toUpper() },
        });
    }
    almanac["moons"] = moons;

    m_almanac = almanac;
}

bool WeatherBackend::useTwelveHour() const {
    return moduleConfig()["hours_format"].toString(QStringLiteral("24-hour"))
               .startsWith(QLatin1String("12"));
}

QString WeatherBackend::tempUnitLabel() const {
    return useUsUnits() ? QStringLiteral("°F") : QStringLiteral("°C");
}

// One request for every extra place. Open-Meteo accepts comma-joined
// coordinates and answers with an array in the same order — so the whole table
// is a single round trip no matter how many places are listed.
void WeatherBackend::fetchOthers() {
    const quint64 requestGeneration = ++m_otherRequestGeneration;
    if (m_otherPoints.isEmpty()) {
        m_otherLocations.clear();
        emit dataChanged();
        return;
    }
    const bool us = useUsUnits();

    QStringList lats, lons;
    for (const QVariant &v : m_otherPoints) {
        const QVariantMap m = v.toMap();
        lats << QString::number(m["lat"].toDouble(), 'f', 4);
        lons << QString::number(m["lon"].toDouble(), 'f', 4);
    }

    QUrl url(endpointUrl("MP240_WEATHER_FORECAST_URL", kForecastUrl));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("latitude"),  lats.join(QLatin1Char(',')));
    q.addQueryItem(QStringLiteral("longitude"), lons.join(QLatin1Char(',')));
    q.addQueryItem(QStringLiteral("current"),
                   QStringLiteral("temperature_2m,weather_code,wind_speed_10m,"
                                  "wind_direction_10m,is_day"));
    q.addQueryItem(QStringLiteral("temperature_unit"),
                   us ? QStringLiteral("fahrenheit") : QStringLiteral("celsius"));
    q.addQueryItem(QStringLiteral("wind_speed_unit"),
                   us ? QStringLiteral("mph") : QStringLiteral("kmh"));
    url.setQuery(q);

    QNetworkReply *reply = m_nam->get(QNetworkRequest(url));
    connect(reply, &QNetworkReply::finished, this, [this, reply, requestGeneration]() {
        reply->deleteLater();
        if (requestGeneration != m_otherRequestGeneration) return;
        if (reply->error() != QNetworkReply::NoError) {
            qWarning("[Weather] other-locations fetch failed: %s",
                     qPrintable(reply->errorString()));
            return;
        }

        // The API returns a bare object for one coordinate and an array for
        // several, so normalise before iterating.
        const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        QJsonArray entries;
        if (doc.isArray())       entries = doc.array();
        else if (doc.isObject()) entries.append(doc.object());

        QVariantList rows;
        // Rebuilt together: the table skips extras the API returned nothing
        // for, so the overlay can't assume row index == point index.
        m_otherRowPoint.clear();
        m_otherIsDay.clear();
        for (int i = 0; i < entries.size() && i < m_otherPoints.size(); ++i) {
            const QJsonObject cur = entries.at(i).toObject()["current"].toObject();
            if (cur.isEmpty()) continue;
            const double speed = netNumber(cur, QLatin1String("wind_speed_10m"));
            // Each city has its own daylight — Tokyo can be mid-morning while
            // the primary location is in the small hours. Kept for the station
            // overlay, which has no daylight of its own to report.
            const bool isDay = cur["is_day"].toInt(1) != 0;
            m_otherRowPoint.append(i);
            m_otherIsDay.insert(i, isDay);
            rows.append(QVariantMap{
                { "name", m_otherPoints.at(i).toMap()["name"] },
                { "temp", QString::number(netRound(cur, QLatin1String("temperature_2m"), -100.0, 100.0)) },
                { "condition", conditionShortForCode(cur["weather_code"].toInt(), isDay) },
                // The original showed CALM rather than a direction with no
                // speed behind it.
                { "wind", boundedRound(speed, -200.0, 600.0) == 0
                      ? QStringLiteral("CALM")
                      : QStringLiteral("%1 %2")
                            .arg(cardinal(netNumber(cur, QLatin1String("wind_direction_10m"))))
                            .arg(boundedRound(speed, -200.0, 600.0)) },
            });
        }
        m_otherLocations = rows;
        // Same reason as the primary screen: this handler rebuilds the rows
        // from scratch and races the observation requests, so re-apply here.
        applyOtherObservations();
        emit dataChanged();
    });
}

// The extras get the same treatment as the primary location, one point at a
// time. They can't share the primary's batched Open-Meteo request — station
// observations are per-station — so a table of US cities costs one request per
// row per refresh instead of one for the whole table. That's the price of rows
// that report what is actually happening; international rows cost nothing extra
// because /points 404s once and is never asked again.
void WeatherBackend::resolveOtherStations() {
    m_otherStations.clear();
    m_otherObs.clear();
    m_otherObsTime.clear();

    for (int i = 0; i < m_otherPoints.size(); ++i) {
        const QVariantMap p = m_otherPoints.at(i).toMap();
        const QString name  = p["name"].toString();
        resolveStationsFor(p["lat"].toDouble(), p["lon"].toDouble(),
                           [this, i, name](const QStringList &stations) {
            if (stations.isEmpty()) return;   // international, or nothing close
            m_otherStations.insert(i, stations);
            qInfo("[Weather] %s observation stations: %s",
                  qPrintable(name), qPrintable(stations.join(", ")));
            fetchObservationChain(stations, 0,
                                  [this, i, name](const QVariantMap &obs,
                                                  const QDateTime &stamp,
                                                  const QString &station) {
                if (obs.isEmpty()) return;
                m_otherObs.insert(i, obs);
                m_otherObsTime.insert(i, stamp);
                qInfo("[Weather] %s observations from %s -> %s", qPrintable(name),
                      qPrintable(station),
                      qPrintable(conditionShortForCode(obs["conditionCode"].toInt(),
                                                       m_otherIsDay.value(i, true))));
                applyOtherObservations();
                emit dataChanged();
            });
        });
    }
}

void WeatherBackend::fetchOtherObservations() {
    for (auto it = m_otherStations.cbegin(); it != m_otherStations.cend(); ++it) {
        const int i = it.key();
        fetchObservationChain(it.value(), 0,
                              [this, i](const QVariantMap &obs, const QDateTime &stamp,
                                        const QString &) {
            if (obs.isEmpty()) return;
            m_otherObs.insert(i, obs);
            m_otherObsTime.insert(i, stamp);
            applyOtherObservations();
            emit dataChanged();
        });
    }
}

void WeatherBackend::applyOtherObservations() {
    if (m_otherObs.isEmpty() || m_otherLocations.isEmpty()) return;
    const bool us = useUsUnits();

    for (int row = 0; row < m_otherLocations.size() && row < m_otherRowPoint.size(); ++row) {
        const int i = m_otherRowPoint.at(row);
        if (!m_otherObs.contains(i)) continue;
        const QDateTime stamp = m_otherObsTime.value(i);
        if (!stamp.isValid()
            || stamp.secsTo(QDateTime::currentDateTimeUtc()) > kObsMaxAgeSec) continue;

        const QVariantMap obs = m_otherObs.value(i);
        QVariantMap r = m_otherLocations.at(row).toMap();

        // The abbreviated vocabulary, same as the model rows use — these
        // columns are a third of the screen wide. Daylight comes from the model
        // row underneath: the observation reports sky and weather, never
        // whether the sun is up.
        r["condition"] = conditionShortForCode(obs["conditionCode"].toInt(),
                                               m_otherIsDay.value(i, true));
        if (obs["temperature"].isValid()) {
            const double c = netNumber(obs, QLatin1String("temperature"));
            r["temp"] = QString::number(boundedRound(us ? c * 9.0 / 5.0 + 32.0 : c, -100.0, 150.0));
        }
        if (obs["windDir"].isValid() && obs["windSpeed"].isValid()) {
            const double kmh   = netNumber(obs, QLatin1String("windSpeed"));
            const int    speed = boundedRound(us ? kmh / 1.609344 : kmh, -200.0, 600.0);
            // The original showed CALM rather than a direction with no speed
            // behind it.
            r["wind"] = speed == 0
                ? QStringLiteral("CALM")
                : QStringLiteral("%1 %2").arg(cardinal(netNumber(obs, QLatin1String("windDir")))).arg(speed);
        }
        m_otherLocations[row] = r;
    }
}
