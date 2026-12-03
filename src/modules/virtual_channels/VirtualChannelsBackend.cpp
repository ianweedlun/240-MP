#include "VirtualChannelsBackend.h"
#include "../../util/ConfigFile.h"

#include "Catalog.h"
#include "ChannelTuner.h"
#include "PathGuard.h"
#include "Subject.h"
#include "TVDBAuth.h"
#include "TVDBNetworkResolver.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QTimeZone>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLocalSocket>
#include <QMetaObject>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>
#include <cmath>
#include <limits>

using namespace vchan;

namespace vchan {

quint32 sanitizedSeed(const QJsonValue &value, quint32 fallback)
{
    if (!value.isDouble())
        return fallback;

    const double seed = value.toDouble();
    if (!std::isfinite(seed) || seed < 0.0
        || seed > static_cast<double>(std::numeric_limits<quint32>::max()))
        return fallback;

    // Fractional seeds keep the old truncate-to-integer behaviour. An in-range
    // double converts without float-cast UB, and rejecting a channel's saved
    // 3.9 would change its schedule instead of just making it safe.
    return static_cast<quint32>(seed);
}

} // namespace vchan

namespace {

constexpr const char *kModuleId = "com.240mp.virtual_channels";

constexpr int kUrlTimeoutMs = 12000;
// The most a stream request waits on the server before it goes anyway.
constexpr int kHoldCapMs = 1500;

constexpr int kGuideSliverDivisor = 16;

constexpr int kProbeBatchPerTick = 4;

constexpr qint64 kProbeBudgetPerTickMs = 2000;

const QStringList kInterstitialKinds = {
    QStringLiteral("intros"), QStringLiteral("bumps"),
    QStringLiteral("commercials"), QStringLiteral("outros")
};

constexpr int kMaxFolderChoices = 400;

const QStringList kVideoExts = {
    "mp4", "mkv", "avi", "mov", "m4v", "webm", "wmv", "flv", "f4v",
    "mpg", "mpeg", "vob", "ts", "m2ts"
};

bool isSafeLogoName(const QString &file) {
    static const QRegularExpression re(QStringLiteral(R"(^[\p{L}\p{N}][\p{L}\p{N} ._()-]*$)"));
    return re.match(file).hasMatch();
}

qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }

QString streamIdAt(const QVariantList &streams, int index) {
    return streams.value(index).toMap().value(QStringLiteral("id")).toString();
}

int indexOfStream(const QVariantList &streams, const QString &id) {
    for (int i = 0; i < streams.size(); ++i)
        if (streamIdAt(streams, i) == id) return i;
    return -1;
}

// Episode exclusions are stored under the season they belong to, so that
// switching a season on can clear its own and no one else's. An older file
// holds a flat array instead; it is read as season-less rather than migrated on
// sight, the way every other legacy shape here is.
static QStringList excludedEpisodesIn(const QJsonObject &excl) {
    QStringList out;
    const QJsonValue eps = excl.value(QLatin1String("episodes"));
    if (eps.isArray()) {
        for (const QJsonValue &v : eps.toArray())
            if (v.isString()) out << v.toString();
        return out;
    }
    const QJsonObject bySeason = eps.toObject();
    for (auto it = bySeason.constBegin(); it != bySeason.constEnd(); ++it)
        for (const QJsonValue &v : it.value().toArray())
            if (v.isString()) out << v.toString();
    return out;
}

// What a picker says under a collection, playlist or genre: how much is in it.
// Picking blind is how a channel ends up airing one film over and over.
QString countedAs(int n, const char *singular, const char *plural) {
    if (n <= 0) return QString();
    return QStringLiteral("%1 %2").arg(n).arg(QLatin1String(n == 1 ? singular : plural));
}

QStringList stringListOf(const QJsonObject &o, const char *key) {
    QStringList out;
    for (const QJsonValue &v : o.value(QLatin1String(key)).toArray())
        if (v.isString()) out << v.toString();
    return out;
}
}

VirtualChannelsBackend::VirtualChannelsBackend(const QString &appRoot,
                                               const QString &dataRoot,
                                               QObject *plexBackend,
                                               QObject *jellyfinBackend,
                                               QObject *embyBackend,
                                               QObject *parent)
    : QObject(parent), m_appRoot(appRoot), m_dataRoot(dataRoot),
      m_mediaRoot(dataRoot + "/media"), m_plex(plexBackend),
      m_jellyfin(jellyfinBackend), m_emby(embyBackend), m_probe(dataRoot)
{
    const QString configured = resolveMediaRoot();
    if (!configured.isEmpty())
        m_mediaRoot = configured;
    m_localLibrary.setMediaRoot(m_mediaRoot);
    ensureLibraryFolders();

    if (m_plex) {
        const int sig = m_plex->metaObject()->indexOfSignal("streamUrlReady(QString,QString)");
        if (sig >= 0) {
            connect(m_plex, SIGNAL(streamUrlReady(QString,QString)),
                    this,   SLOT(onPlexStreamUrlReady(QString,QString)));
            const QMetaObject *mo = m_plex->metaObject();
            if (mo->indexOfSignal("itemLoaded(QVariant)") >= 0)
                connect(m_plex, SIGNAL(itemLoaded(QVariant)), this, SLOT(onPlexItemLoaded(QVariant)));
            if (mo->indexOfSignal("librariesLoaded(QVariant)") >= 0)
                connect(m_plex, SIGNAL(librariesLoaded(QVariant)), this, SLOT(onPlexLibrariesLoaded(QVariant)));
            if (mo->indexOfSignal("itemsLoaded(QVariant)") >= 0)
                connect(m_plex, SIGNAL(itemsLoaded(QVariant)), this, SLOT(onPlexItemsLoaded(QVariant)));
            if (mo->indexOfSignal("childrenLoaded(QVariant)") >= 0)
                connect(m_plex, SIGNAL(childrenLoaded(QVariant)), this, SLOT(onPlexChildrenLoaded(QVariant)));
            if (mo->indexOfSignal("collectionsLoaded(QVariant)") >= 0)
                connect(m_plex, SIGNAL(collectionsLoaded(QVariant)), this, SLOT(onPlexCollectionsLoaded(QVariant)));
            if (mo->indexOfSignal("playlistsLoaded(QVariant)") >= 0)
                connect(m_plex, SIGNAL(playlistsLoaded(QVariant)), this, SLOT(onPlexPlaylistsLoaded(QVariant)));
            if (mo->indexOfSignal("subtitleStreamSet(QString)") >= 0)
                connect(m_plex, SIGNAL(subtitleStreamSet(QString)), this, SLOT(onPlexSubtitleStreamSet(QString)));
            if (mo->indexOfSignal("audioStreamSet(QString)") >= 0)
                connect(m_plex, SIGNAL(audioStreamSet(QString)), this, SLOT(onPlexAudioStreamSet(QString)));
            if (mo->indexOfSignal("transcodeStopped(QString)") >= 0)
                connect(m_plex, SIGNAL(transcodeStopped(QString)), this, SLOT(onPlexTranscodeStopped(QString)));
            // Tagged answers are the only ones that may drive channel state.
            // The legacy connect above stays for QML consumers; its slot is
            // fail-closed.
            if (mo->indexOfSignal("streamUrlReadyTagged(QString,QString,int,qulonglong)") >= 0)
                connect(m_plex, SIGNAL(streamUrlReadyTagged(QString,QString,int,qulonglong)),
                        this,   SLOT(onPlexStreamUrlReadyTagged(QString,QString,int,qulonglong)));
        } else {
            qWarning("[VirtualChannels] Plex backend has no streamUrlReady signal — Plex slots will not play");
            m_plex = nullptr;
        }
    }

    m_server = new MediaServerSource(this);
    m_server->setBackend(SlotSource::Jellyfin, m_jellyfin);
    m_server->setBackend(SlotSource::Emby, m_emby);
    // Plex rides the walk through its own door — the browse machine never
    // sees it, and the walk's auth gate (get_auth_state) is what keeps it
    // honest when the device handshake is still in flight at boot.
    m_server->setPresencePlex(m_plex);
    if (!m_server->available(SlotSource::Jellyfin)) m_jellyfin = nullptr;
    if (!m_server->available(SlotSource::Emby))     m_emby = nullptr;
    connect(m_server, &MediaServerSource::enumerationFinished,
            this, &VirtualChannelsBackend::onServerEnumerationFinished);
    connect(m_server, &MediaServerSource::enumerationFailed,
            this, &VirtualChannelsBackend::onServerEnumerationFailed);
    connect(m_server, &MediaServerSource::browseReady,
            this, &VirtualChannelsBackend::onServerBrowseReady);
    connect(m_server, &MediaServerSource::browseFailed,
            this, &VirtualChannelsBackend::onServerBrowseFailed);
    connect(m_server, &MediaServerSource::presenceReady,
            this, &VirtualChannelsBackend::onPresenceReady);

    // The launch walk for the library index: the shelves are the source of
    // truth for what the add-flow may offer, so the walks start with the app.
    // The index file opens here (not on first question) so a walk can merge
    // into whatever an earlier launch left behind.
    if (!m_libraryDb.open(dataRoot + QStringLiteral("/library.db")))
        qInfo("[VirtualChannels] library index unavailable this run — "
              "the add-flow keeps its catalog path");
    if (libraryWalkEnabled()) {
        // The queue is NOT seeded here: at construction the media servers have
        // not authenticated yet, so an availability check now would drop every
        // source and the walk would silently never run (the Pi journal proved
        // exactly that — an index file, zero walk lines). The first walk tick
        // seeds from whatever is connected by then.
        QTimer::singleShot(kPresenceWalkDelayMs, this, [this] {
            seedPresenceWalks();
            startNextPresenceWalk();
        });
    }

    // A pending collection catalog rides the same browse signals a source
    // browser uses; route them to the catalog when one is loading.
    connect(this, &VirtualChannelsBackend::sourceBrowseReady,
            this, &VirtualChannelsBackend::onCatalogBrowseReady);
    connect(this, &VirtualChannelsBackend::sourceBrowseFailed,
            this, &VirtualChannelsBackend::onCatalogBrowseFailed);

    for (QObject *b : { m_jellyfin, m_emby }) {
        if (!b) continue;
        if (b->metaObject()->indexOfSignal("streamUrlReady(QString)") >= 0)
            connect(b, SIGNAL(streamUrlReady(QString)), this, SLOT(onServerStreamUrlReady(QString)));
        else
            qWarning("[VirtualChannels] a media server backend has no streamUrlReady — its slots will not play");
        if (b->metaObject()->indexOfSignal("streamUrlReadyTagged(QString,int,qulonglong)") >= 0)
            connect(b, SIGNAL(streamUrlReadyTagged(QString,int,qulonglong)),
                    this, SLOT(onServerStreamUrlReadyTagged(QString,int,qulonglong)));
        if (b->metaObject()->indexOfSignal("itemLoaded(QVariant)") >= 0)
            connect(b, SIGNAL(itemLoaded(QVariant)), this, SLOT(onServerItemLoaded(QVariant)));
    }

    m_urlTimer = new QTimer(this);
    m_urlTimer->setSingleShot(true);
    m_urlTimer->setInterval(kUrlTimeoutMs);
    connect(m_urlTimer, &QTimer::timeout, this, &VirtualChannelsBackend::onUrlTimeout);

    m_holdCap = new QTimer(this);
    m_holdCap->setSingleShot(true);
    m_holdCap->setInterval(kHoldCapMs);
    connect(m_holdCap, &QTimer::timeout, this, &VirtualChannelsBackend::releaseHeldTranscode);

    m_genTimer = new QTimer(this);
    m_genTimer->setInterval(0);
    connect(m_genTimer, &QTimer::timeout, this, &VirtualChannelsBackend::onGenerationTick);

    // The presence walks page a whole library at a time, so this watchdog is
    // a backstop for a hung source, not a per-page budget: the source layer's
    // own per-request watchdog already catches a stalled page request
    // (requestTimeout hands the failure and the walk finishes short). Fifteen
    // minutes of total silence means the source never answers at all — the
    // batch comes back empty and that source's rows keep standing.
    m_walkTimer = new QTimer(this);
    m_walkTimer->setSingleShot(true);
    m_walkTimer->setInterval(15 * 60 * 1000);
    connect(m_walkTimer, &QTimer::timeout, this, [this] {
        if (!m_presenceWalkActive) return;
        onPresenceReady(QString(), {}, {});
    });

    m_topUpRunner = new vchan::TopUpScanRunner(this);
    connect(m_topUpRunner, &vchan::TopUpScanRunner::sweepFinished,
            this, &VirtualChannelsBackend::onSweepFinished);

    repairSpecialNumbers();
    QTimer::singleShot(kStartupSweepDelayMs, this, [this] { top_up_schedules(); });
    armNightlySweep();

    qDebug("[VirtualChannels] mediaRoot = %s  prober = %s  plex = %s  jellyfin = %s  emby = %s",
           qPrintable(m_mediaRoot), qPrintable(m_probe.proberName()),
           m_plex     ? "available" : "unavailable",
           m_jellyfin ? "available" : "unavailable",
           m_emby     ? "available" : "unavailable");
}

// The two folders the local library reads, made so a fresh install has
// somewhere obvious to put things. Every other module that owns a directory
// does this on construction; this one did it for channels/ and logos/ but not
// for the media it tells people to use.
//
// Only ever inside a media root that already exists. Creating the root itself
// would be worse than useless when it is a drive that has not mounted yet: the
// empty directories would sit on top of the mount point and hide the media the
// moment it appeared.
void VirtualChannelsBackend::ensureLibraryFolders() const {
    const QString absRoot = QFileInfo(m_mediaRoot).canonicalFilePath();
    if (absRoot.isEmpty() || !QFileInfo(absRoot).isDir())
        return;
    for (const QString &name : vchan::LocalLibrary::seriesDirNames()
                                   + vchan::LocalLibrary::moviesDirNames()) {
        const QString path = absRoot + QLatin1Char('/') + name;
        if (!QFileInfo::exists(path) && !QDir().mkpath(path))
            qWarning("[VirtualChannels] could not create %s", qPrintable(path));
    }
}

QString VirtualChannelsBackend::resolveMediaRoot() const {
    // CFG-01: shared policy reader (was a silent-fallback config.json read).
    const QJsonObject modules = cfgfile::load(m_dataRoot).doc
                                    .value(QLatin1String("modules")).toObject();

    // This module's own setting wins, so a viewer can point channels somewhere
    // separate. Failing that, follow Local Files: it is the same question asked
    // once, and someone who has moved their library to a connected drive should
    // not have to say so twice for the channels to find it.
    const QString own = modules.value(QLatin1String(kModuleId)).toObject()
                            .value(QLatin1String("media_directory")).toString();
    if (!own.trimmed().isEmpty())
        return own;

    return modules.value(QStringLiteral("com.240mp.local_files")).toObject()
               .value(QLatin1String("media_directory")).toString();
}

void VirtualChannelsBackend::onSettingChanged(const QString &moduleId,
                                              const QString &key,
                                              const QVariant &value) {
    // Local Files' media directory matters here too, because this module falls
    // back to it. Ignoring it would leave the channels pointed at the old place
    // until the next restart.
    const bool ours  = (moduleId == QLatin1String(kModuleId));
    const bool local = (moduleId == QLatin1String("com.240mp.local_files"));
    if (!ours && !local)
        return;
    if (ours && key == QLatin1String("channels.weather"))
        repairSpecialNumbers();
    if (key == QLatin1String("media_directory")) {
        const QString resolved = resolveMediaRoot();
        m_mediaRoot = resolved.trimmed().isEmpty() ? m_dataRoot + "/media" : resolved;
        m_localLibrary.setMediaRoot(m_mediaRoot);
        ensureLibraryFolders();
        qInfo("[VirtualChannels] mediaRoot = %s", qPrintable(m_mediaRoot));
    }
}

QString VirtualChannelsBackend::channelsFilePath() const {
    return m_dataRoot + "/channels/channels.json";
}

QString VirtualChannelsBackend::scheduleFilePath(int channelNumber) const {
    return m_dataRoot + QStringLiteral("/channels/schedule/%1.json").arg(channelNumber);
}

// ---------------------------------------------------------------------------
// Schedule cache
// ---------------------------------------------------------------------------

const ChannelSchedule &VirtualChannelsBackend::scheduleFor(int channelNumber) {
    const QString path = scheduleFilePath(channelNumber);
    const auto it = m_cache.constFind(channelNumber);
    // Sentinel: a row with no entry must load even when the file is absent
    // (mtime 0), exactly as the shipped find()==end() path did.
    CacheView view;
    view.mtimeMs = (it == m_cache.constEnd())
                       ? std::numeric_limits<qint64>::min()
                       : it->mtimeMs;
    if (it != m_cache.constEnd()) {
        view.horizonEnd = it->schedule.horizonEnd();
        view.valid      = it->schedule.isValid();
    }

    const RowResult row = vchan::probeSchedule(path, view, nullptr, channelNumber);
    emitScheduleWarning(channelNumber, row);
    if (!row.loaded) return it->schedule;   // stat matched; keep the warm entry

    CachedSchedule entry;
    entry.mtimeMs  = row.mtimeMs;
    entry.error    = row.warning;
    entry.schedule = row.schedule;
    return m_cache.insert(channelNumber, entry)->schedule;
}

QVariantMap VirtualChannelsBackend::channelObject(int channelNumber) const {
    // regenerate() calls this in the commit turn; keep the parse bounded so
    // the fix does not reintroduce an unbounded GUI-thread whole-file read.
    const QJsonArray channels =
        vchan::readChannelsJson(channelsFilePath(), vchan::kDefaultMaxChannelsJsonBytes);
    for (const QJsonValue &v : channels) {
        if (!v.isObject()) continue;
        const QJsonObject o = v.toObject();
        if (o.value(QLatin1String("number")).toInt(-1) == channelNumber)
            return o.toVariantMap();
    }
    return {};
}

// ---------------------------------------------------------------------------
// Channel list / guide
// ---------------------------------------------------------------------------

QVariantList VirtualChannelsBackend::get_channels() {
    QVariantList out;

    QFile f(channelsFilePath());
    if (!f.open(QIODevice::ReadOnly)) {
        qWarning("[VirtualChannels] no channels file at %s", qPrintable(channelsFilePath()));
        return out;
    }

    QJsonParseError perr{};
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &perr);
    if (perr.error != QJsonParseError::NoError || !doc.isObject()) {
        qWarning("[VirtualChannels] channels.json unreadable: %s", qPrintable(perr.errorString()));
        return out;
    }

    const qint64 t = nowMs();
    for (const QJsonValue &v : doc.object().value(QLatin1String("channels")).toArray()) {
        if (!v.isObject()) continue;
        const QJsonObject o = v.toObject();

        const int number = o.value(QLatin1String("number")).toInt(-1);
        if (number < 0) continue;

        const ChannelSchedule &sched = scheduleFor(number);
        const Status st = sched.statusAt(t);

        QString onNow;
        if (st == Status::Ok) {
            const int idx = sched.indexAt(t);
            if (idx >= 0) {
                const Slot &s = sched.slotList()[idx];
                onNow = s.series.isEmpty() ? s.title
                                           : QStringLiteral("%1 — %2").arg(s.series, s.title);
            }
        }

        QVariantMap m;
        m["number"]   = number;
        m["name"]     = o.value(QLatin1String("name")).toString(
                            QStringLiteral("Channel %1").arg(number));
        m["onNow"]    = onNow;
        m["playable"] = (st == Status::Ok);
        m["message"]  = offAirMessage(st);
        out.append(m);
    }

    return out;
}

int VirtualChannelsBackend::current_slot(int channelNumber) {
    const ChannelSchedule &sched = scheduleFor(channelNumber);
    const qint64 t = nowMs();
    if (sched.statusAt(t) != Status::Ok) return -1;
    return sched.indexAt(t);
}

QVariantMap VirtualChannelsBackend::preview_source(int channelNumber,
                                                   int artWidth, int artHeight) {
    QVariantMap m;
    m["valid"] = false;
    m["image"] = QString();

    const ChannelSchedule &sched = scheduleFor(channelNumber);
    const qint64 t = nowMs();
    if (sched.statusAt(t) != Status::Ok) return m;
    const int idx = sched.indexAt(t);
    if (idx < 0) return m;

    ChannelSchedule::Block b;
    const int artIdx = sched.blockAt(t, &b) ? b.slotIndex : idx;
    const Slot &art  = sched.slotList()[artIdx];

    const Slot &s = sched.slotList()[idx];
    m["positionMs"] = double(sched.offsetInto(idx, t));
    m["slotIndex"]  = idx;

    if (!art.art.isEmpty()) {
        QObject *ab = (art.src == SlotSource::Plex) ? m_plex : m_server->backend(art.src);
        if (ab && ab->metaObject()->indexOfMethod(
                      "image_url(QString,QString,int,int)") >= 0) {
            QString url;
            QMetaObject::invokeMethod(ab, "image_url", Q_RETURN_ARG(QString, url),
                                      Q_ARG(QString, art.ref), Q_ARG(QString, art.art),
                                      Q_ARG(int, artWidth), Q_ARG(int, artHeight));
            m["image"] = url;
        } else if (ab && ab->metaObject()->indexOfMethod("image_url(QString,int,int)") >= 0) {
            QString url;
            QMetaObject::invokeMethod(ab, "image_url", Q_RETURN_ARG(QString, url),
                                      Q_ARG(QString, art.art),
                                      Q_ARG(int, artWidth), Q_ARG(int, artHeight));
            m["image"] = url;
        }
    }

    if (!isServerSource(s.src)) {
        PathVerdict verdict = PathVerdict::Ok;
        const QString abs = resolveMediaRef(m_mediaRoot, s.ref, &verdict);
        if (!abs.isEmpty()) {
            m["valid"] = true;
            m["url"]   = QUrl::fromLocalFile(abs).toString();
        }
    }
    return m;
}

QVariantMap VirtualChannelsBackend::now_next(int channelNumber) {
    QVariantMap m;
    const ChannelSchedule &sched = scheduleFor(channelNumber);
    const qint64 t = nowMs();

    const Status st = sched.statusAt(t);
    m["valid"]   = (st == Status::Ok);
    m["message"] = offAirMessage(st);
    if (st != Status::Ok)
        return m;

    const int idx = sched.indexAt(t);
    if (idx < 0) { m["valid"] = false; return m; }

    ChannelSchedule::Block b;
    if (!sched.blockAt(t, &b)) { m["valid"] = false; return m; }

    const Slot &prog = sched.slotList()[b.slotIndex];
    m["title"]    = b.title;
    m["series"]   = b.series;
    m["ep"]       = b.ep;
    m["desc"]     = prog.desc;
    m["kind"]     = slotKindToString(prog.kind);
    m["startMs"]  = b.start;
    m["durMs"]    = b.dur;
    m["offsetMs"] = qBound(qint64(0), t - b.start, b.dur);

    const Slot &onScreen = sched.slotList()[idx];
    m["inBreak"]      = (onScreen.kind != SlotKind::Programme);
    m["onScreenKind"] = slotKindToString(onScreen.kind);

    ChannelSchedule::Block nb;
    if (sched.blockAt(b.end() + 1, &nb)) {
        m["nextTitle"]   = nb.series.isEmpty() ? nb.title
                                               : nb.series + QStringLiteral(": ") + nb.title;
        m["nextStartMs"] = nb.start;
    }
    return m;
}

QVariantList VirtualChannelsBackend::upcoming(int channelNumber, int count) {
    QVariantList out;
    if (count <= 0) return out;

    const ChannelSchedule &sched = scheduleFor(channelNumber);
    if (!sched.isValid()) return out;

    const qint64 t = nowMs();
    int start = sched.indexAt(t);
    if (start < 0) {
        if (t < sched.slotList().first().start) start = 0;
        else return out;
    }

    for (int i = start; i < sched.slotCount() && out.size() < count; ++i) {
        const Slot &s = sched.slotList()[i];
        QVariantMap m;
        m["startMs"] = s.start;
        m["durMs"]   = s.dur;
        m["kind"]    = slotKindToString(s.kind);
        m["title"]   = s.title;
        m["series"]  = s.series;
        m["ep"]      = s.ep;
        m["onNow"]   = (i == start);
        out.append(m);
    }
    return out;
}

double VirtualChannelsBackend::now_ms() const { return double(nowMs()); }

QVariantList VirtualChannelsBackend::guide_grid(double fromMs, double spanMs) {
    QVariantList out;
    if (!(spanMs > 0) || !(fromMs > 0)) return out;
    const qint64 from = qint64(fromMs);
    const qint64 to   = from + qMin(qint64(spanMs), kMaxGuideSpanMs);

    QFile f(channelsFilePath());
    if (!f.open(QIODevice::ReadOnly)) return out;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    if (!doc.isObject()) return out;

    const qint64 t = nowMs();
    for (const QJsonValue &v : doc.object().value(QLatin1String("channels")).toArray()) {
        if (!v.isObject()) continue;
        const QJsonObject o = v.toObject();
        const int number = o.value(QLatin1String("number")).toInt(-1);
        if (number < 0) continue;

        const ChannelSchedule &sched = scheduleFor(number);

        const qint64 minBlock = (to - from) / kGuideSliverDivisor;

        QVariantList blocks;
        for (const ChannelSchedule::Block &b : sched.programmeBlocks(from, to, minBlock)) {
            QVariantMap m;
            m["startMs"] = double(b.start);
            m["durMs"]   = double(b.dur);
            m["title"]   = b.title;
            m["series"]  = b.series;
            m["ep"]      = b.ep;
            m["count"]   = b.count;
            m["onNow"]   = (t >= b.start && t < b.end());
            blocks.append(m);
        }

        QVariantMap row;
        row["number"] = number;
        row["name"]   = o.value(QLatin1String("name")).toString(
                            QStringLiteral("Channel %1").arg(number));
        row["blocks"] = blocks;
        out.append(row);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Playback
// ---------------------------------------------------------------------------

QVariantMap VirtualChannelsBackend::offAirDescriptor(const QString &message,
                                                     bool needsRegeneration) {
    QVariantMap m;
    m["play"]              = false;
    m["pending"]           = false;
    m["message"]           = message;
    m["slotIndex"]         = -1;
    m["needsRegeneration"] = needsRegeneration;
    return m;
}

QString VirtualChannelsBackend::resolveLocalSlot(const Slot &s) const {
    PathVerdict v = PathVerdict::Ok;
    const QString abs = resolveMediaRef(m_mediaRoot, s.ref, &v);
    if (v != PathVerdict::Ok) {
        qWarning("[VirtualChannels] slot unplayable (%s): %s",
                 qPrintable(pathVerdictToString(v)), qPrintable(s.ref));
        return {};
    }
    return abs;
}

QObject *VirtualChannelsBackend::serverBackend(SlotSource src) const {
    if (src == SlotSource::Jellyfin) return m_jellyfin;
    if (src == SlotSource::Emby)     return m_emby;
    return nullptr;
}

bool VirtualChannelsBackend::requestServerUrl(const Slot &s, bool chooseTracks) {
    QObject *b = serverBackend(s.src);
    if (!b) return false;
    if (b->metaObject()->indexOfMethod("get_playback_url(QString,QString,int,int,bool)") < 0) {
        qWarning("[VirtualChannels] %s backend has no get_playback_url — cannot resolve its slots",
                 qPrintable(MediaServerSource::providerName(s.src)));
        return false;
    }

    m_serverPendingSrc  = s.src;
    m_serverPendingSlot = s;

    // A programme's tracks are chosen from its detail, as a Plex one's are. A
    // preview has none to choose and goes straight for the stream; so does a
    // programme already resolved, which is what a press re-requests.
    if (chooseTracks && s.ref != m_audioForRef) {
        if (b->metaObject()->indexOfMethod("load_item_detail(QString)") >= 0) {
            m_serverAwaitingDetailFor = s.ref;
            const bool asked = QMetaObject::invokeMethod(b, "load_item_detail", Q_ARG(QString, s.ref));
            if (asked) m_urlTimer->start();
            return asked;
        }
        // Nothing describes this programme, so nothing learned from the last one applies.
        applyTrackChoice(QString(), {}, {}, QString(), QString());
    }
    return askServerForStream(s);
}

// Jellyfin and Emby take the track choice on the request itself: the stream
// they answer with carries those tracks, whether it is the file or a transcode.
bool VirtualChannelsBackend::askServerForStream(const Slot &s) {
    QObject *b = serverBackend(s.src);
    if (!b) return false;

    // Only a track a setting or a press chose is named. Left unnamed, the
    // server picks as it did before there were settings -- by the viewer's
    // own preferences on it -- which is what "as set" means here.
    int audio = -1, subtitle = -1;
    if (s.ref == m_audioForRef) {
        bool ok = false;
        if (!m_preferredAudioId.isEmpty()) {
            const int a = m_preferredAudioId.toInt(&ok);
            if (ok) audio = a;
        }
        if (!m_preferredSubtitleId.isEmpty()) {
            const int t = m_preferredSubtitleId.toInt(&ok);
            if (ok) subtitle = t;
        }
    }

    const QString mediaSourceId = s.partKey.isEmpty() ? s.ref : s.partKey;
    bool ok = false;
    if (b->metaObject()->indexOfMethod(
            "get_playback_url(QString,QString,int,int,bool,int,qulonglong)") >= 0) {
        ok = QMetaObject::invokeMethod(
            b, "get_playback_url",
            Q_ARG(QString, s.ref), Q_ARG(QString, mediaSourceId),
            Q_ARG(int, audio), Q_ARG(int, subtitle), Q_ARG(bool, false),
            Q_ARG(int, m_activeFlow), Q_ARG(quint64, m_activeGeneration));
    } else {
        ok = QMetaObject::invokeMethod(
            b, "get_playback_url",
            Q_ARG(QString, s.ref), Q_ARG(QString, mediaSourceId),
            Q_ARG(int, audio), Q_ARG(int, subtitle), Q_ARG(bool, false));
    }
    // The wait began with the detail, where one was asked for; it is not
    // started over for the stream.
    if (ok && !m_urlTimer->isActive()) m_urlTimer->start();
    return ok;
}

void VirtualChannelsBackend::onServerItemLoaded(const QVariant &detail) {
    if (!m_urlPending || m_serverAwaitingDetailFor.isEmpty())
        return;
    const QVariantMap d = detail.toMap();
    const QString ref = d.value(QStringLiteral("itemId")).toString();
    if (ref != m_serverAwaitingDetailFor)
        return;
    m_serverAwaitingDetailFor.clear();

    // These lists have no OFF at their head as Plex's do; given one, the one
    // rule reads them all. The default the server flags is what plays unless
    // a setting says otherwise.
    const QVariantList audio = d.value(QStringLiteral("audioStreams")).toList();
    QVariantList subtitles{QVariantMap{{"id", "0"}, {"displayTitle", "OFF"}, {"language", ""}}};
    subtitles += d.value(QStringLiteral("subtitleStreams")).toList();
    auto flagged = [](const QVariantList &streams) {
        for (const QVariant &v : streams)
            if (v.toMap().value(QStringLiteral("selected")).toBool())
                return v.toMap().value(QStringLiteral("id")).toString();
        return QString();
    };
    applyTrackChoice(ref, audio, subtitles, flagged(audio), flagged(subtitles));

    if (!askServerForStream(m_serverPendingSlot)) {
        m_urlPending = false;
        m_urlTimer->stop();
        emit playDescriptorReady(offAirDescriptor(
            QStringLiteral("%1 item unavailable")
                .arg(MediaServerSource::providerName(m_serverPendingSrc)), false));
    }
}

void VirtualChannelsBackend::onServerStreamUrlReady(const QString &url) {
    Q_UNUSED(url);
    // Fail-closed: QML-driven requests use the legacy answer, but only VC's
    // own tagged requests may change channel preview/tune state.
}

void VirtualChannelsBackend::onServerStreamUrlReadyTagged(const QString &url,
                                                          int flow, quint64 generation) {
    if (flow != m_activeFlow || generation != m_activeGeneration) return;
    if (m_previewChannel >= 0) {
        QString token;
        if (QObject *b = serverBackend(m_serverPendingSrc)) {
            if (b->metaObject()->indexOfMethod("get_access_token()") >= 0)
                QMetaObject::invokeMethod(b, "get_access_token", Q_RETURN_ARG(QString, token));
        }
        deliverPreviewUrl(url, token, flow);
        return;
    }
    if (!m_urlPending)
        return;
    m_urlPending = false;
    m_urlTimer->stop();

    QVariantMap m = m_urlDescriptor;
    if (url.isEmpty()) {
        emit playDescriptorReady(offAirDescriptor(
            QStringLiteral("%1 item unavailable")
                .arg(MediaServerSource::providerName(m_serverPendingSrc)), false));
        return;
    }
    QString token;
    if (QObject *b = serverBackend(m_serverPendingSrc)) {
        if (b->metaObject()->indexOfMethod("get_access_token()") >= 0)
            QMetaObject::invokeMethod(b, "get_access_token", Q_RETURN_ARG(QString, token));
    }
    m["play"]           = true;
    m["pending"]        = false;
    m["url"]            = url;
    m["jellyfinToken"]  = token;
    // Whose the OSD buttons are turns on whether the file or a transcode of it
    // is playing, as with Plex. These servers say which only by the shape of
    // the URL they answer with.
    const bool transcoded = url.contains(QLatin1String("master.m3u8"));
    m["transcoded"]     = transcoded;
    describeTracks(m, transcoded);
    emit playDescriptorReady(m);
}

QString VirtualChannelsBackend::plexVideoQuality() const {
    if (!m_plex) return QStringLiteral("auto");
    if (m_plex->metaObject()->indexOfMethod("video_quality()") < 0)
        return QStringLiteral("auto");
    QString q;
    if (!QMetaObject::invokeMethod(m_plex, "video_quality", Qt::DirectConnection,
                                   Q_RETURN_ARG(QString, q)))
        return QStringLiteral("auto");
    return q.isEmpty() ? QStringLiteral("auto") : q;
}

bool VirtualChannelsBackend::requestPlexUrl(const Slot &s, qint64 offsetMs,
                                            bool transcodeAllowed) {
    if (!m_plex) return false;
    if (m_plex->metaObject()->indexOfMethod("build_stream_url(QString,QString,QString)") < 0) {
        qWarning("[VirtualChannels] Plex backend has no build_stream_url — cannot resolve Plex slots");
        return false;
    }

    const QString quality = plexVideoQuality();
    const bool needForceCheck = transcodeAllowed && quality != QLatin1String("auto");
    const QString forceKey = s.ref + QLatin1Char('|') + quality;
    if (s.partKey.isEmpty() || (needForceCheck && !m_plexForceTranscodeByRef.contains(forceKey))) {
        if (m_plex->metaObject()->indexOfMethod("load_item_detail(QString)") < 0) {
            qWarning("[VirtualChannels] Plex backend cannot resolve a part key");
            return false;
        }
        m_plexAwaitingDetailFor = s.ref;
        m_plexPendingOffsetMs   = offsetMs;
        m_plexPendingTranscodeOk = transcodeAllowed;
        m_serverPendingSrc = SlotSource::Plex;
        const bool asked = QMetaObject::invokeMethod(m_plex, "load_item_detail",
                                                     Q_ARG(QString, s.ref));
        if (asked) m_urlTimer->start();
        return asked;
    }

    m_plexAwaitingDetailFor.clear();
    m_serverPendingSrc = SlotSource::Plex;
    // No item detail describes this programme, so nothing learned from the last
    // one applies to it or may be written to its part.
    if (s.ref != m_audioForRef) {
        applyTrackChoice(QString(), {}, {}, QString(), QString());
        m_plexPartId.clear();
    }
    const bool allowTranscode = transcodeAllowed
        && (quality == QLatin1String("auto") || m_plexForceTranscodeByRef.value(forceKey, false));
    const QString sessionId = QStringLiteral("vchan-%1").arg(nowMs());
    const bool ok = askPlexForStream(s.ref, s.partKey, sessionId, offsetMs,
                                     allowTranscode);
    if (ok) m_urlTimer->start();
    return ok;
}

bool VirtualChannelsBackend::askPlexForStream(const QString &ratingKey,
                                             const QString &partKey,
                                             const QString &sessionId,
                                             qint64 offsetMs,
                                             bool transcodeAllowed) {
    const QString quality = plexVideoQuality();
    const bool willTranscode = plexWillTranscode(transcodeAllowed);

    // The last session is stopped either way. Only a transcode waits for the
    // stop to land: one started while the server still holds the last comes
    // back with the last one's decision. A preview or direct play has no such
    // decision to protect and must not leave a hold behind.
    if (!m_plexTranscodeSession.isEmpty()
        && m_plex->metaObject()->indexOfMethod("stop_transcode(QString)") >= 0) {
        if (QMetaObject::invokeMethod(m_plex, "stop_transcode",
                                      Q_ARG(QString, m_plexTranscodeSession))
            && willTranscode) {
            m_awaitStop = m_plexTranscodeSession;
            ++m_transcodeHolds;
        }
    }
    m_plexTranscodeSession.clear();

    // Which road a programme takes, and why. A channel joins part-way through
    // and allows transcoding; a guide preview starts at nothing and does not.
    // When one of the two plays and the other does not, this is the line that
    // says which was which.
    qInfo("[VirtualChannels] %s for %s: offset %lld s, quality %s, transcode %s, "
          "subtitle %s",
          willTranscode ? "TRANSCODE" : "DIRECT", qPrintable(ratingKey),
          static_cast<long long>(offsetMs / 1000), qPrintable(quality),
          transcodeAllowed ? "allowed" : "not allowed",
          m_preferredSubtitleId.isEmpty() ? "none"
                                          : qPrintable(m_preferredSubtitleId));

    if (willTranscode) {
        // Plex burns what the part says it is showing, so the request waits for
        // the selection to land and the last session to go. Capped: late is a
        // programme without its subtitle, never is the technical difficulties card.
        // A session counts as this channel's only once its request has gone:
        // a held one that is replaced, by a second press or another channel,
        // was never started, so there is nothing to stop.
        if (m_transcodeHolds > 0) {
            m_heldTranscode = HeldTranscode{ratingKey, partKey, sessionId, offsetMs};
            m_holdCap->start();
            return true;
        }
        m_plexTranscodeSession = sessionId;
        return sendTranscodeRequest(ratingKey, partKey, sessionId, offsetMs);
    }

    if (m_plex->metaObject()->indexOfMethod(
            "build_stream_url(QString,QString,QString,int,qulonglong)") >= 0) {
        return QMetaObject::invokeMethod(
            m_plex, "build_stream_url",
            Q_ARG(QString, ratingKey), Q_ARG(QString, partKey), Q_ARG(QString, sessionId),
            Q_ARG(int, m_activeFlow), Q_ARG(quint64, m_activeGeneration));
    }
    return QMetaObject::invokeMethod(
        m_plex, "build_stream_url",
        Q_ARG(QString, ratingKey), Q_ARG(QString, partKey), Q_ARG(QString, sessionId));
}

// The tracks of the programme now resolving, as its source reported them, and
// which of each will play: the settings have first say, and what the source
// already shows stands where they say nothing. Subtitle index 0 is the OFF
// every list here opens with.
void VirtualChannelsBackend::applyTrackChoice(const QString &ref, const QVariantList &audio,
                                              const QVariantList &subtitles,
                                              const QString &partAudio,
                                              const QString &partSubtitle) {
    // Whatever the last programme was still waiting on is its own: writes to
    // its part in flight answer for nothing here, and a request held for it
    // must not go out under this one's name. The stop of its session is still
    // owed, and stays.
    if (!m_awaitAudioPart.isEmpty())    { m_awaitAudioPart.clear();    if (m_transcodeHolds > 0) --m_transcodeHolds; }
    if (!m_awaitSubtitlePart.isEmpty()) { m_awaitSubtitlePart.clear(); if (m_transcodeHolds > 0) --m_transcodeHolds; }
    m_heldTranscode.reset();

    m_audioForRef     = ref;
    m_audioStreams    = audio;
    m_subtitleStreams = subtitles;

    const TrackChoice pick = chooseTracks(
        m_audioStreams, m_subtitleStreams,
        qMax(0, indexOfStream(m_audioStreams, partAudio)),
        qMax(0, indexOfStream(m_subtitleStreams, partSubtitle)),
        trackPreference());
    m_audioIndex       = pick.audioIndex;
    m_subtitleIndex    = pick.subtitleIndex;
    m_audioDecided     = pick.audioDecided;
    m_subtitleDecided  = pick.subtitleDecided;
    m_preferredAudioId = pick.audioDecided ? streamIdAt(m_audioStreams, m_audioIndex)
                                           : QString();
    m_preferredSubtitleId =
        m_subtitleIndex > 0 ? streamIdAt(m_subtitleStreams, m_subtitleIndex) : QString();
}

void VirtualChannelsBackend::onPlexItemLoaded(const QVariant &detail) {
    if (!m_urlPending || m_plexAwaitingDetailFor.isEmpty())
        return;

    const QVariantMap d = detail.toMap();
    if (d.value("ratingKey").toString() != m_plexAwaitingDetailFor)
        return;

    // The tracks came with the item, so the AUDIO button never has to ask for
    // them, and they belong to this programme: track 2 of one show is nothing
    // to do with track 2 of the next. What the part shows is the starting
    // point -- the choice lives on the server and outlives the play, and the
    // Plex module sets the same one. Subtitle index 0 is the OFF the list opens
    // with, which an unset part reports.
    const QString ref = d.value(QStringLiteral("ratingKey")).toString();
    const QString partAudio    = d.value(QStringLiteral("selectedAudioId")).toString();
    const QString partSubtitle = d.value(QStringLiteral("selectedSubtitleId")).toString();
    if (ref != m_audioForRef)
        applyTrackChoice(ref, d.value(QStringLiteral("audioStreams")).toList(),
                         d.value(QStringLiteral("subtitleStreams")).toList(),
                         partAudio, partSubtitle);

    m_plexPartId = d.value(QStringLiteral("partId")).toString();

    const QString partKey = d.value("partKey").toString();
    m_plexAwaitingDetailFor.clear();
    if (partKey.isEmpty()) {
        m_urlPending = false;
        m_urlTimer->stop();
        emit playDescriptorReady(offAirDescriptor(QStringLiteral("Plex item has no playable part"), false));
        return;
    }

    // Plex plays what the part says, so before a transcode is asked for the
    // part is brought round to the tracks chosen here: by a setting, or by a
    // press made while the guide was previewing this programme. A part that
    // already agrees is left alone, which is every programme until a setting is
    // set, and every programme after its first airing. A part that did not say
    // what it shows is not second-guessed, and a write still in flight from a
    // press is not repeated.
    const QString quality = plexVideoQuality();
    const bool itemForceTranscode = d.value(QStringLiteral("forceTranscode"), false).toBool();
    m_plexForceTranscodeByRef.insert(ref + QLatin1Char('|') + quality, itemForceTranscode);
    const bool allowTranscode = m_plexPendingTranscodeOk
        && (quality == QLatin1String("auto")
            || (m_previewChannel >= 0 ? itemForceTranscode : true));

    if (m_previewChannel < 0 && plexWillTranscode(allowTranscode)) {
        const QString wantAudio = streamIdAt(m_audioStreams, m_audioIndex);
        const QString wantSubtitle =
            m_preferredSubtitleId.isEmpty() ? QStringLiteral("0") : m_preferredSubtitleId;
        const bool audioWritten =
            !partAudio.isEmpty() && !wantAudio.isEmpty() && wantAudio != partAudio
            && m_awaitAudioPart != m_plexPartId
            && writeTrackToPart("set_audio_stream", wantAudio, m_awaitAudioPart);
        const bool subtitleWritten =
            !partSubtitle.isEmpty() && wantSubtitle != partSubtitle
            && m_awaitSubtitlePart != m_plexPartId
            && writeTrackToPart("set_subtitle_stream", wantSubtitle, m_awaitSubtitlePart);
        if (audioWritten || subtitleWritten)
            qInfo("[VirtualChannels] the part for %s is told: audio %s, subtitles %s",
                  qPrintable(ref), qPrintable(wantAudio), qPrintable(wantSubtitle));
    }

    const QString sessionId = QStringLiteral("vchan-%1").arg(nowMs());
    m_urlTimer->start();
    askPlexForStream(d.value("ratingKey").toString(), partKey, sessionId,
                     m_plexPendingOffsetMs, allowTranscode);
}

void VirtualChannelsBackend::preview_stream(int channelNumber) {
    cancel_preview_stream();

    const ChannelSchedule &sched = scheduleFor(channelNumber);
    const qint64 t = nowMs();
    if (sched.statusAt(t) != Status::Ok) return;
    const int idx = sched.indexAt(t);
    if (idx < 0) return;

    const Slot &s = sched.slotList()[idx];
    if (!isServerSource(s.src)) return;
    if (m_urlPending) return;

    m_previewChannel  = channelNumber;
    m_previewSlot     = idx;
    m_previewPosition = sched.offsetInto(idx, t);
    m_urlPending      = true;
    m_urlDescriptor   = QVariantMap{};
    m_activeFlow      = int(StreamFlow::Preview);
    m_activeGeneration = ++m_generationCounter;

    const bool asked = (s.src == SlotSource::Plex)
                       ? requestPlexUrl(s, m_previewPosition, /*transcodeAllowed*/ true)
                       : requestServerUrl(s);
    if (!asked) cancel_preview_stream();
}

void VirtualChannelsBackend::cancel_preview_stream() {
    stop_preview_video();
    if (m_previewPing) m_previewPing->stop();
    if (m_previewTranscodeActive && !m_plexTranscodeSession.isEmpty() && m_plex
        && m_plex->metaObject()->indexOfMethod("stop_transcode(QString)") >= 0) {
        QMetaObject::invokeMethod(m_plex, "stop_transcode",
                                  Q_ARG(QString, m_plexTranscodeSession));
        m_plexTranscodeSession.clear();
    }
    m_previewTranscodeActive = false;
    if (m_previewChannel < 0) return;
    m_previewChannel  = -1;
    m_previewSlot     = -1;
    m_previewPosition = 0;
    m_urlPending      = false;
    m_plexAwaitingDetailFor.clear();
    if (m_urlTimer) m_urlTimer->stop();
}

VirtualChannelsBackend::~VirtualChannelsBackend() {
    bumpSweepGeneration();   // no callback into a backend that is going away
    stop_preview_video();
}

static QString findPreviewMpv(const QString &appRoot) {
    const QString appDir = QCoreApplication::applicationDirPath();
    const QString bundled = appDir + QStringLiteral("/mpv");
    if (QFileInfo::exists(bundled) && QFileInfo(bundled).isExecutable()) return bundled;
    if (!appRoot.isEmpty()) {
        const QString sibling = appRoot + QStringLiteral("/mpv");
        if (QFileInfo::exists(sibling) && QFileInfo(sibling).isExecutable()) return sibling;
    }
    return QStandardPaths::findExecutable(QStringLiteral("mpv"));
}

bool VirtualChannelsBackend::preview_video_available() const {
    return !findPreviewMpv(m_appRoot).isEmpty();
}

void VirtualChannelsBackend::start_preview_video(const QString &url,
                                                   double positionMs,
                                                   double volume) {
    stop_preview_video();
    if (url.isEmpty()) return;

    const QString mpvBin = findPreviewMpv(m_appRoot);
    if (mpvBin.isEmpty()) {
        qWarning("[VirtualChannels] preview video requested but mpv binary not found");
        return;
    }

    QString baseTmp = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
    if (baseTmp.isEmpty() || !QFileInfo(baseTmp).isDir() || !QFileInfo(baseTmp).isWritable())
        baseTmp = QStringLiteral("/tmp");

    const qint64 pid = QCoreApplication::applicationPid();
    const quint64 seq = ++m_previewSeq;
    m_previewDir = QStringLiteral("%1/240mp_preview_%2_%3").arg(baseTmp).arg(pid).arg(seq);
    QDir(m_previewDir).removeRecursively();
    QDir().mkpath(m_previewDir);
    m_previewIpcPath = QStringLiteral("%1/240mp_preview_ipc_%2_%3.sock").arg(baseTmp).arg(pid).arg(seq);
    QFile::remove(m_previewIpcPath);

    const int volPct = qBound(0, qRound(volume * 100.0), 100);
    // Drop frames down to 15 fps *before* scaling so we don't software-scale
    // 24-60 fps only to discard extras. When muted (--no-audio), vo=image has
    // no clock and runs untimed at 300%+ CPU unless throttled by realtime.
    QString vf = QStringLiteral("fps=15,scale=320:240:force_original_aspect_ratio=decrease:flags=fast_bilinear");
    if (volPct <= 0) vf += QStringLiteral(",realtime");

    QStringList args;
    args << QStringLiteral("--no-config")
         << QStringLiteral("--no-terminal")
         << QStringLiteral("--really-quiet")
         << QStringLiteral("--vd-lavc-threads=2")
         << QStringLiteral("--demuxer-max-bytes=4M")
         << QStringLiteral("--cache-secs=4")
         << QStringLiteral("--vf=") + vf
         << QStringLiteral("--vo=image")
         << QStringLiteral("--vo-image-format=jpg")
         << QStringLiteral("--vo-image-jpeg-quality=75")
         << QStringLiteral("--vo-image-outdir=") + m_previewDir
         << QStringLiteral("--input-ipc-server=") + m_previewIpcPath;
    if (volPct <= 0) {
        args << QStringLiteral("--no-audio");
    } else {
        args << QStringLiteral("--volume=") + QString::number(volPct)
             << QStringLiteral("--mute=no");
    }
    if (positionMs > 0)
        args << QStringLiteral("--start=") + QString::number(positionMs / 1000.0, 'f', 3);
    args << url;

    QProcess *proc = new QProcess(this);
    m_previewProc = proc;
    proc->setProcessChannelMode(QProcess::MergedChannels);
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [this, proc](int code, QProcess::ExitStatus) {
                if (m_previewProc == proc && m_previewPoll) m_previewPoll->stop();
                if (code != 0) {
                    const QByteArray out = proc->readAll().trimmed();
                    if (!out.isEmpty())
                        qWarning("[VirtualChannels] preview mpv exited %d: %s",
                                 code, out.constData());
                }
            });
    proc->start(mpvBin, args);

    if (!m_previewPoll) {
        m_previewPoll = new QTimer(this);
        m_previewPoll->setInterval(65);
        connect(m_previewPoll, &QTimer::timeout, this, &VirtualChannelsBackend::pollPreviewFrames);
    }
    m_previewPoll->start();
}

void VirtualChannelsBackend::stop_preview_video() {
    if (m_previewPoll) m_previewPoll->stop();
    const QString oldDir  = m_previewDir;
    const QString oldSock = m_previewIpcPath;
    m_previewDir.clear();
    m_previewIpcPath.clear();

    if (m_previewProc) {
        QProcess *oldProc = m_previewProc;
        m_previewProc = nullptr;
        oldProc->disconnect(this);
        if (oldProc->state() != QProcess::NotRunning) {
            // Non-blocking teardown: never stall the Qt GUI thread with waitForFinished().
            connect(oldProc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                    oldProc, [oldProc, oldDir, oldSock](int, QProcess::ExitStatus) {
                        if (!oldDir.isEmpty()) QDir(oldDir).removeRecursively();
                        if (!oldSock.isEmpty()) QFile::remove(oldSock);
                        oldProc->deleteLater();
                    });
            oldProc->terminate();
            QTimer::singleShot(300, oldProc, [oldProc]() {
                if (oldProc->state() != QProcess::NotRunning) oldProc->kill();
            });
        } else {
            oldProc->deleteLater();
            if (!oldDir.isEmpty()) QDir(oldDir).removeRecursively();
            if (!oldSock.isEmpty()) QFile::remove(oldSock);
        }
    } else {
        if (!oldDir.isEmpty()) QDir(oldDir).removeRecursively();
        if (!oldSock.isEmpty()) QFile::remove(oldSock);
    }
    if (!m_previewFrame.isEmpty()) {
        m_previewFrame.clear();
        emit previewFrameChanged();
    }
}

void VirtualChannelsBackend::set_preview_volume(double volume) {
    if (m_previewIpcPath.isEmpty() || !m_previewProc ||
        m_previewProc->state() != QProcess::Running) return;
    const int volPct = qBound(0, qRound(volume * 100.0), 100);
    auto *sock = new QLocalSocket(this);
    connect(sock, &QLocalSocket::connected, sock, [sock, volPct]() {
        const QByteArray cmd1 = QJsonDocument(QJsonObject{
            {QStringLiteral("command"), QJsonArray{QStringLiteral("set_property"),
                                                  QStringLiteral("volume"), volPct}}
        }).toJson(QJsonDocument::Compact) + '\n';
        const QByteArray cmd2 = QJsonDocument(QJsonObject{
            {QStringLiteral("command"), QJsonArray{QStringLiteral("set_property"),
                                                  QStringLiteral("mute"), volPct <= 0}}
        }).toJson(QJsonDocument::Compact) + '\n';
        sock->write(cmd1);
        sock->write(cmd2);
        sock->disconnectFromServer();
    });
    connect(sock, &QLocalSocket::disconnected, sock, &QObject::deleteLater);
    connect(sock, &QLocalSocket::errorOccurred, sock, &QObject::deleteLater);
    sock->connectToServer(m_previewIpcPath);
}

void VirtualChannelsBackend::pollPreviewFrames() {
    if (m_previewDir.isEmpty()) return;
    QDir dir(m_previewDir);
    if (!dir.exists()) {
        qWarning("[VirtualChannels] preview dir disappeared (%s) — recreating",
                 qPrintable(m_previewDir));
        QDir().mkpath(m_previewDir);
        return;
    }
    const QStringList files = dir.entryList({QStringLiteral("*.jpg")}, QDir::Files, QDir::Name);
    if (files.size() < 2) return;
    // Second-to-last frame is guaranteed completely written by mpv; purge older ones.
    const QString readyPath = dir.filePath(files[files.size() - 2]);
    for (int i = 0; i < files.size() - 2; ++i)
        dir.remove(files[i]);
    const QString nextUrl = QUrl::fromLocalFile(readyPath).toString();
    if (nextUrl != m_previewFrame) {
        m_previewFrame = nextUrl;
        emit previewFrameChanged();
    }
}

bool VirtualChannelsBackend::deliverPreviewUrl(const QString &url, const QString &token,
                                               int flow) {
    // Defense in depth: a tune-tagged (or untagged) reply can never be
    // mistaken for a preview, even if the slot guard is bypassed.
    if (flow != int(StreamFlow::Preview)) return false;
    if (m_previewChannel < 0) return false;
    const int ch = m_previewChannel;
    const bool transcoded = (m_serverPendingSrc == SlotSource::Plex && !m_plexTranscodeSession.isEmpty())
                            || url.contains(QLatin1String("master.m3u8"));
    const qint64 pos = (m_serverPendingSrc == SlotSource::Plex && !m_plexTranscodeSession.isEmpty())
                       ? 0 : m_previewPosition;
    m_previewTranscodeActive = (m_serverPendingSrc == SlotSource::Plex && !m_plexTranscodeSession.isEmpty());
    if (m_previewTranscodeActive) {
        if (!m_previewPing) {
            m_previewPing = new QTimer(this);
            m_previewPing->setInterval(30000);
            connect(m_previewPing, &QTimer::timeout, this, [this]() {
                if (!m_previewTranscodeActive || m_plexTranscodeSession.isEmpty() || !m_plex) {
                    m_previewPing->stop();
                    return;
                }
                if (m_plex->metaObject()->indexOfMethod("ping_transcode(QString)") >= 0) {
                    QMetaObject::invokeMethod(m_plex, "ping_transcode",
                                              Q_ARG(QString, m_plexTranscodeSession));
                }
            });
        }
        m_previewPing->start();
    } else if (m_previewPing) {
        m_previewPing->stop();
    }
    m_previewChannel  = -1;
    m_previewSlot     = -1;
    m_previewPosition = 0;
    m_urlPending      = false;
    if (m_urlTimer) m_urlTimer->stop();
    if (url.isEmpty()) {
        m_previewTranscodeActive = false;
        return true;
    }
    Q_UNUSED(transcoded);

    QString full = url;
    if (!token.isEmpty()) {
        QUrl u(url);
        QUrlQuery q(u.query());
        const QString key = (m_serverPendingSrc == SlotSource::Plex)
                            ? QStringLiteral("X-Plex-Token") : QStringLiteral("api_key");
        if (!q.hasQueryItem(key)) {
            q.addQueryItem(key, token);
            u.setQuery(q);
            full = u.toString();
        }
    }
    emit previewStreamReady(ch, full, double(pos));
    return true;
}

QVariantMap VirtualChannelsBackend::cycle_audio(int channelNumber) {
    QVariantMap refused;
    refused["switched"] = false;

    // Nothing to move between, or nothing resolved yet to move between on.
    if (m_audioStreams.size() < 2) return refused;
    // A request is already in the air. Pressing the button again while the
    // stream is being fetched would abandon that fetch and start another.
    if (m_urlPending) return refused;

    m_audioIndex = (m_audioIndex + 1) % int(m_audioStreams.size());
    m_preferredAudioId =
        m_audioStreams[m_audioIndex].toMap().value(QStringLiteral("id")).toString();

    qInfo("[VirtualChannels] audio track %d of %lld for the programme on channel %d: %s",
          m_audioIndex + 1, static_cast<long long>(m_audioStreams.size()), channelNumber,
          qPrintable(m_audioStreams[m_audioIndex].toMap()
                         .value(QStringLiteral("displayTitle")).toString()));

    writeTrackToPart("set_audio_stream", m_preferredAudioId, m_awaitAudioPart);

    // The programme is resolved again from scratch, which is what puts it back
    // at the offset the clock says it has reached rather than at its beginning.
    QVariantMap m = tune(channelNumber);
    m["switched"] = true;
    m["audioTrackLabel"] =
        m_audioStreams[m_audioIndex].toMap().value(QStringLiteral("displayTitle")).toString();
    return m;
}

// Empty for the OFF pseudo-stream, which the player shows as "(NONE)".
static QString subtitleLabel(const QVariantMap &track) {
    return track.value(QStringLiteral("id")).toString() == QLatin1String("0")
               ? QString()
               : track.value(QStringLiteral("displayTitle")).toString();
}

// What the player needs to know about the tracks: how many there are to move
// between, what is playing, and -- for a file mpv reads itself -- which to
// pick, told only where a setting decided. A source lists a file's streams in
// its order, so an embedded subtitle's place in the list is its mpv track; one
// the server serves as a sidecar is handed over as a file. A transcode carries
// the chosen tracks already and has no others, so mpv is told nothing: an id
// it cannot find is silence, and a sidecar over a burned-in track is the line
// twice.
void VirtualChannelsBackend::describeTracks(QVariantMap &m, bool transcoded) const {
    m["audioTrackCount"] = int(m_audioStreams.size());
    // Real tracks only; the OFF at the head of the list is not one.
    m["subtitleTrackCount"] = int(qMax(0, m_subtitleStreams.size() - 1));
    m["subtitleTrackLabel"] =
        (m_subtitleIndex >= 0 && m_subtitleIndex < m_subtitleStreams.size())
            ? subtitleLabel(m_subtitleStreams[m_subtitleIndex].toMap())
            : QString();
    m["audioTrackLabel"] =
        (m_audioIndex >= 0 && m_audioIndex < m_audioStreams.size())
            ? m_audioStreams[m_audioIndex].toMap()
                  .value(QStringLiteral("displayTitle")).toString()
            : QString();
    m["audioTrack"] = (m_audioDecided && !transcoded) ? m_audioIndex + 1 : 0;
    m["subtitleTrack"] = -1;
    if (!transcoded && m_subtitleDecided && m_subtitleIndex > 0
        && m_subtitleIndex < m_subtitleStreams.size()) {
        const QString sidecar = m_subtitleStreams[m_subtitleIndex].toMap()
                                    .value(QStringLiteral("subUrl")).toString();
        m["subtitleTrack"] = sidecar.isEmpty() ? m_subtitleIndex : 0;
        m["subtitleFiles"] = sidecar.isEmpty() ? QStringList{} : QStringList{sidecar};
    }
}

QVariantMap VirtualChannelsBackend::cycle_subtitle(int channelNumber) {
    QVariantMap refused;
    refused["switched"] = false;

    if (m_subtitleStreams.size() < 2) return refused;   // only the OFF pseudo-stream
    if (m_urlPending) return refused;

    m_subtitleIndex = (m_subtitleIndex + 1) % m_subtitleStreams.size();

    const QVariantMap track = m_subtitleStreams[m_subtitleIndex].toMap();
    m_preferredSubtitleId = track.value(QStringLiteral("id")).toString();

    qInfo("[VirtualChannels] subtitles on channel %d: %s", channelNumber,
          qPrintable(track.value(QStringLiteral("displayTitle")).toString()));

    writeTrackToPart("set_subtitle_stream", m_preferredSubtitleId, m_awaitSubtitlePart);

    // Resolved again from the clock, so it comes back where the programme is.
    QVariantMap m = tune(channelNumber);
    m["switched"] = true;
    m["subtitleTrackLabel"] = subtitleLabel(track);
    return m;
}

bool VirtualChannelsBackend::plexWillTranscode(bool transcodeAllowed) const {
    return transcodeAllowed && plexVideoQuality() != QLatin1String("auto")
           && m_plex->metaObject()->indexOfMethod(
                  "request_transcode(QString,QString,QString,QString,QString,int)") >= 0;
}

// Plex plays what the part says it is showing, not what the request names, so
// a choice is written there and the next stream request waits for the write.
bool VirtualChannelsBackend::writeTrackToPart(const char *slot, const QString &streamId,
                                              QString &owed) {
    if (m_plexPartId.isEmpty() || !m_plex) return false;
    const QByteArray signature = QByteArray(slot) + "(QString,QString)";
    if (m_plex->metaObject()->indexOfMethod(signature.constData()) < 0) return false;
    if (!QMetaObject::invokeMethod(m_plex, slot, Q_ARG(QString, streamId),
                                   Q_ARG(QString, m_plexPartId)))
        return false;
    owed = m_plexPartId;
    ++m_transcodeHolds;
    return true;
}

bool VirtualChannelsBackend::sendTranscodeRequest(const QString &ratingKey,
                                                 const QString &partKey,
                                                 const QString &sessionId,
                                                 qint64 offsetMs) {
    // Named on the request as well as set on the part: an image subtitle is
    // drawn from the part alone, a text one only when the request names it.
    if (m_plex->metaObject()->indexOfMethod(
            "request_transcode(QString,QString,QString,QString,QString,int,int,qulonglong)") >= 0) {
        return QMetaObject::invokeMethod(
            m_plex, "request_transcode",
            Q_ARG(QString, ratingKey), Q_ARG(QString, partKey),
            Q_ARG(QString, sessionId), Q_ARG(QString, m_preferredAudioId),
            Q_ARG(QString, m_preferredSubtitleId.isEmpty() ? QStringLiteral("0")
                                                           : m_preferredSubtitleId),
            Q_ARG(int, int(qBound<qint64>(0LL, offsetMs, qint64(INT_MAX)))),
            Q_ARG(int, m_activeFlow), Q_ARG(quint64, m_activeGeneration));
    }
    return QMetaObject::invokeMethod(
        m_plex, "request_transcode",
        Q_ARG(QString, ratingKey), Q_ARG(QString, partKey),
        Q_ARG(QString, sessionId), Q_ARG(QString, m_preferredAudioId),
        Q_ARG(QString, m_preferredSubtitleId.isEmpty() ? QStringLiteral("0")
                                                       : m_preferredSubtitleId),
        Q_ARG(int, int(qBound<qint64>(0LL, offsetMs, qint64(INT_MAX)))));
}

void VirtualChannelsBackend::releaseOneHold() {
    if (m_transcodeHolds > 0) --m_transcodeHolds;
    if (m_transcodeHolds == 0) releaseHeldTranscode();
}

void VirtualChannelsBackend::releaseHeldTranscode() {
    m_transcodeHolds = 0;
    m_awaitAudioPart.clear();
    m_awaitSubtitlePart.clear();
    m_awaitStop.clear();
    m_holdCap->stop();
    if (!m_heldTranscode.has_value()) return;
    const HeldTranscode held = *m_heldTranscode;
    m_heldTranscode.reset();
    m_plexTranscodeSession = held.sessionId;
    sendTranscodeRequest(held.ratingKey, held.partKey, held.sessionId, held.offsetMs);
}

// The Plex backend is one object shared with the Plex module, so its answers
// arrive for everything anybody asked. Only the one this hold is waiting on
// may release it.
void VirtualChannelsBackend::onPlexSubtitleStreamSet(const QString &partId) {
    if (partId != m_awaitSubtitlePart) return;
    m_awaitSubtitlePart.clear();
    releaseOneHold();
}

void VirtualChannelsBackend::onPlexAudioStreamSet(const QString &partId) {
    if (partId != m_awaitAudioPart) return;
    m_awaitAudioPart.clear();
    releaseOneHold();
}

void VirtualChannelsBackend::onPlexTranscodeStopped(const QString &sessionId) {
    if (sessionId != m_awaitStop) return;
    m_awaitStop.clear();
    releaseOneHold();
}

QVariantMap VirtualChannelsBackend::tune(int channelNumber) {
    cancel_preview_stream();
    m_tunedChannel = channelNumber;
    bumpSweepGeneration();   // an in-flight sweep must not regenerate this channel
    const ChannelSchedule &sched = scheduleFor(channelNumber);
    const qint64 t = nowMs();
    return buildPlayDescriptor(channelNumber, sched, t, decideTuneIn(sched, t));
}

QVariantMap VirtualChannelsBackend::after_playback(int channelNumber,
                                                   const QString &reason,
                                                   int slotIndex,
                                                   int consecutiveFailures) {
    const ChannelSchedule &sched = scheduleFor(channelNumber);
    const qint64 t = nowMs();

    const Decision d = decideAfterPlayback(sched, t, endReasonFromString(reason),
                                           slotIndex, consecutiveFailures);
    if (!d.play)
        return offAirDescriptor(offAirMessage(d.reason), d.needsRegeneration);

    return buildPlayDescriptor(channelNumber, sched, t, d);
}

QVariantMap VirtualChannelsBackend::buildPlayDescriptor(int channelNumber,
                                                        const ChannelSchedule &schedule,
                                                        qint64 t,
                                                        Decision start) {
    m_urlPending = false;
    m_plexAwaitingDetailFor.clear();
    m_serverAwaitingDetailFor.clear();
    m_urlTimer->stop();

    Decision d = start;
    int skipped = 0;

    while (d.play && skipped < kMaxConsecutiveFailures) {
        const Slot &s = schedule.slotList()[d.slotIndex];

        QVariantMap m;
        m["play"]              = true;
        m["pending"]           = false;
        m["message"]           = QString();
        m["slotIndex"]         = d.slotIndex;
        m["startSeconds"]      = double(d.offsetMs) / 1000.0;
        m["title"]             = s.title;
        m["series"]            = s.series;
        m["ep"]                = s.ep;
        m["kind"]              = slotKindToString(s.kind);
        m["needsRegeneration"] = false;
        m["plexToken"]         = QString();
        m["jellyfinToken"]     = QString();
        m["filler"]            = false;

        if (s.kind == SlotKind::Filler) {
            const qint64 left = qMax(qint64(0), s.end() - t);
            m["play"]    = false;
            m["filler"]  = true;
            m["seconds"] = double(left) / 1000.0;
            if (s.title.isEmpty()) {
                const QJsonObject co = QJsonObject::fromVariantMap(channelObject(channelNumber));
                m["title"] = co.value(QLatin1String("name"))
                               .toString(QStringLiteral("Channel %1").arg(channelNumber));
            }
            m["logo"]    = logo_path(channel_logo(channelNumber));
            m["extraUrls"] = QStringList{};
            return m;
        }

        if (isServerSource(s.src)) {
            // Every request that arms m_urlPending stamps a fresh generation.
            // The previous request's late reply carries the old one and is
            // rejected before it can touch m_urlPending or m_urlDescriptor.
            m_activeFlow       = int(StreamFlow::Tune);
            m_activeGeneration = ++m_generationCounter;
            if (s.src == SlotSource::Plex
                    ? requestPlexUrl(s, d.offsetMs, /*transcodeAllowed*/ true)
                    : requestServerUrl(s, /*chooseTracks*/ true)) {
                m["play"]      = false;
                m["pending"]   = true;
                m["extraUrls"] = QStringList{};
                m_urlDescriptor = m;
                m_urlPending = true;
                return m;
            }
            d = decideAfterPlayback(schedule, t, EndReason::Failed, d.slotIndex, skipped);
            ++skipped;
            continue;
        }

        const QString url = resolveLocalSlot(s);
        if (url.isEmpty()) {
            d = decideAfterPlayback(schedule, t, EndReason::Failed, d.slotIndex, skipped);
            ++skipped;
            continue;
        }
        m["url"] = url;
        // mpv reads a file's tracks itself, so it is told the preference in
        // its own terms and picks; the OSD buttons stay its own.
        m["mpvArgs"] = mpvTrackArgs(trackPreference());

        QStringList extras;
        for (int i = 1; i < d.window.size(); ++i) {
            const Slot &next = schedule.slotList()[d.window[i]];
            if (isServerSource(next.src)) break;
            if (next.kind == SlotKind::Filler) break;
            const QString extra = resolveLocalSlot(next);
            if (extra.isEmpty()) break;
            extras << extra;
        }
        m["extraUrls"] = extras;
        return m;
    }

    if (skipped >= kMaxConsecutiveFailures) {
        qWarning("[VirtualChannels] channel %d: gave up after %d unplayable slots in a row",
                 channelNumber, skipped);
        return offAirDescriptor(QStringLiteral("Nothing playable on this channel"), true);
    }
    return offAirDescriptor(offAirMessage(d.reason), d.needsRegeneration);
}

void VirtualChannelsBackend::onPlexStreamUrlReady(const QString &url, const QString &plexToken) {
    Q_UNUSED(url); Q_UNUSED(plexToken);
    // Fail-closed: only tagged replies may drive channel preview/tune state.
}

void VirtualChannelsBackend::onPlexStreamUrlReadyTagged(const QString &url,
                                                        const QString &plexToken,
                                                        int flow, quint64 generation) {
    if (flow != m_activeFlow || generation != m_activeGeneration) return;
    if (deliverPreviewUrl(url, plexToken, flow)) return;
    if (!m_urlPending)
        return;
    m_urlPending = false;
    m_urlTimer->stop();

    QVariantMap m = m_urlDescriptor;
    if (url.isEmpty()) {
        emit playDescriptorReady(offAirDescriptor(QStringLiteral("Plex item unavailable"), false));
        return;
    }
    m["play"]      = true;
    m["pending"]   = false;
    m["url"]       = url;
    m["plexToken"] = plexToken;
    // What the player needs to decide whether the AUDIO button is its business
    // or mpv's. On a direct play mpv can move between the tracks itself, in
    // place, without anybody stopping anything.
    m["transcoded"]      = !m_plexTranscodeSession.isEmpty();
    describeTracks(m, !m_plexTranscodeSession.isEmpty());
    // A transcode is started at the join offset, so the stream mpv is handed is
    // meant to begin there. Logged because that assumption is exactly what a
    // programme that never starts calls into question.
    if (!m_plexTranscodeSession.isEmpty()) {
        qInfo("[VirtualChannels] handing mpv a transcode stream, telling it to start at 0 "
              "(was going to start at %.1f s)", m.value(QStringLiteral("startSeconds")).toDouble());
        m["startSeconds"] = 0.0;
    }
    emit playDescriptorReady(m);
}

void VirtualChannelsBackend::release_tuner() {
    m_tunedChannel = -1;
    bumpSweepGeneration();
    // The tracks belonged to what was airing, and nothing is now.
    m_audioStreams.clear();
    m_audioIndex = -1;
    m_audioForRef.clear();
    m_preferredAudioId.clear();
    m_subtitleStreams.clear();
    m_subtitleIndex = 0;
    m_preferredSubtitleId.clear();
    m_plexPartId.clear();
    m_audioDecided    = false;
    m_subtitleDecided = false;
    m_serverAwaitingDetailFor.clear();
    m_transcodeHolds = 0;
    m_heldTranscode.reset();
    m_awaitAudioPart.clear();
    m_awaitSubtitlePart.clear();
    m_awaitStop.clear();
    m_holdCap->stop();
    if (!m_plexTranscodeSession.isEmpty() && m_plex
        && m_plex->metaObject()->indexOfMethod("stop_transcode(QString)") >= 0) {
        QMetaObject::invokeMethod(m_plex, "stop_transcode",
                                  Q_ARG(QString, m_plexTranscodeSession));
    }
    m_plexTranscodeSession.clear();
}

void VirtualChannelsBackend::onUrlTimeout() {
    if (!m_urlPending) return;
    m_urlPending = false;
    const QString who = MediaServerSource::providerName(m_serverPendingSrc);
    qWarning("[VirtualChannels] %s did not return a stream URL within %d ms",
             qPrintable(who), kUrlTimeoutMs);
    emit playDescriptorReady(
        offAirDescriptor(QStringLiteral("%1 did not respond").arg(who), false));
}

// ---------------------------------------------------------------------------
// Generation
// ---------------------------------------------------------------------------

QStringList VirtualChannelsBackend::mediaFilesUnder(const QString &relDir) const {
    QStringList out;

    const QString absRoot = QFileInfo(m_mediaRoot).canonicalFilePath();
    if (absRoot.isEmpty()) return out;

    const QString abs = QDir(absRoot).filePath(relDir);
    const QString canon = QFileInfo(abs).canonicalFilePath();
    if (canon.isEmpty() || !isWithinRoot(canon, absRoot)) {
        qWarning("[VirtualChannels] refusing source directory outside media root: %s", qPrintable(relDir));
        return out;
    }

    const QFileInfo canonInfo(canon);
    if (canonInfo.isFile()) {
        if (kVideoExts.contains(canonInfo.suffix().toLower()))
            out << QDir(absRoot).relativeFilePath(canon);
        return out;
    }

    QDirIterator it(canon, QDir::Files | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString f = it.next();
        if (!kVideoExts.contains(QFileInfo(f).suffix().toLower())) continue;
        out << QDir(absRoot).relativeFilePath(f);
    }
    out.sort();
    return out;
}

QVector<QPair<SlotKind, const char *>> VirtualChannelsBackend::poolFields() {
    return {
        { SlotKind::Programme,  "programmes"  },
        { SlotKind::Intro,      "intros"      },
        { SlotKind::Outro,      "outros"      },
        { SlotKind::Commercial, "commercials" },
        { SlotKind::Bump,       "bumps"       },
    };
}

QVector<VirtualChannelsBackend::PoolJob>
VirtualChannelsBackend::readPools(const QJsonObject &channel, ChannelDef &def) const {
    QVector<PoolJob> jobs;
    // A show's own bumpers are set on its pool row, and a block that airs that
    // show should play them. Kept by name so a plan can find them again.
    QHash<QString, int> packByName;

    const auto packForFolders = [&](const QStringList &in, const QStringList &out,
                                    const QString &label) -> int {
        if (in.isEmpty() && out.isEmpty()) return -1;

        const int index = int(def.packs.size());
        def.packs.append(BreakPack{ label, {}, {} });
        const auto add = [&](const QStringList &from, SlotKind kind) {
            for (const QString &raw : from) {
                const QString folder = raw.trimmed();
                if (folder.isEmpty()) continue;
                PoolJob j;
                j.pool    = kind;
                j.wants   = MediaServerSource::Request::Wants::Anything;
                j.src     = SlotSource::Local;
                j.library = folder;
                j.pack    = index;
                jobs.append(j);
            }
        };
        add(in,  SlotKind::Intro);
        add(out, SlotKind::Outro);
        return index;
    };

    const auto packFor = [&](const QJsonObject &o, const QString &label) -> int {
        const auto listOf = [&o](const char *key) {
            QStringList out;
            for (const QJsonValue &f : o.value(QLatin1String(key)).toArray())
                out << f.toString();
            return out;
        };
        return packForFolders(listOf("intros"), listOf("outros"), label);
    };

    for (const auto &field : poolFields()) {
        const SlotKind pool = field.first;
        const QJsonArray arr = channel.value(QLatin1String(field.second)).toArray();

        for (const QJsonValue &v : arr) {
            PoolJob job;
            job.pool = pool;
            job.wants = (pool == SlotKind::Programme)
                            ? MediaServerSource::Request::Wants::Episodes
                            : MediaServerSource::Request::Wants::Anything;

            if (v.isString()) {
                job.src = SlotSource::Local;
                job.library = v.toString();
                if (job.library.trimmed().isEmpty()) continue;
                jobs.append(job);
                continue;
            }
            if (!v.isObject()) continue;

            const QJsonObject o = v.toObject();
            if (pool == SlotKind::Programme) {
                const QString label = o.value(QLatin1String("name")).toString().isEmpty()
                                          ? o.value(QLatin1String("folder")).toString()
                                          : o.value(QLatin1String("name")).toString();
                job.pack = packFor(o, label);
                if (job.pack >= 0) packByName.insert(label.trimmed().toLower(), job.pack);
            }
            job.src = slotSourceFromString(o.value(QLatin1String("src")).toString());
            if (job.src == SlotSource::Local) {
                // A local entry is either a library item -- a series or a film
                // chosen from series/ or movies/ -- or a bare folder, which is
                // what break pools point at and what every entry written before
                // the library existed looks like. Both keep working.
                const QString localKind = o.value(QLatin1String("kind")).toString();
                const QString localName = o.value(QLatin1String("name")).toString();

                if (localKind == QLatin1String("series") && !localName.trimmed().isEmpty()) {
                    job.match << localName;
                } else if (localKind == QLatin1String("movie") && !localName.trimmed().isEmpty()) {
                    job.titles << localName;
                } else {
                    job.library = o.value(QLatin1String("folder")).toString();
                    if (job.library.trimmed().isEmpty()) continue;
                }

                // Seasons and episodes switched off are kept in the channel's
                // own source block, not on the entry, so both are read here.
                for (const QJsonObject &lexcl :
                     { o.value(QLatin1String("exclude")).toObject(),
                       channel.value(sourceBlockName(SlotSource::Local)).toObject()
                              .value(QLatin1String("exclude")).toObject() }) {
                    for (const QJsonValue &v : lexcl.value(QLatin1String("seasons")).toArray())
                        if (v.isString()) job.excludeSeasons.insert(v.toString());
                    for (const QString &ep : excludedEpisodesIn(lexcl))
                        job.excludeEpisodes.insert(ep);
                }

                jobs.append(job);
                continue;
            }

            const QString kind = o.value(QLatin1String("kind")).toString();
            const QString name = o.value(QLatin1String("name")).toString();
            if (name.trimmed().isEmpty()) continue;

            // A movie channel reads one of the two ways of choosing films, not
            // both: a playlist airs in its own order, a selection is shuffled,
            // and the sources screen shows only the rows for whichever is in
            // force. Reading both would air films from a row that is not on the
            // screen. What is not read stays in the file, so flipping back
            // brings it round again exactly as it was.
            if (isMovieChannel(channel)
                && playsAPlaylist(channel) != (kind == QLatin1String("playlist")))
                continue;

            // A collection or a playlist is looked for among shows or among
            // films depending on what the channel airs. The two enumerations
            // scan different libraries, so a film collection asked for down the
            // episode path is simply never found -- which is what "No episodes
            // matched" meant on a channel pointed at a collection of films.
            if (kind == QLatin1String("collection") || kind == QLatin1String("playlist")) {
                if (kind == QLatin1String("collection")) job.collections << name;
                else                                     job.playlists   << name;
                if (isMovieChannel(channel))
                    job.wants = MediaServerSource::Request::Wants::Films;
            }
            else if (kind == QLatin1String("series")) {
                // Both, and either will do. The id survives the show being
                // renamed on the server; the name survives it being removed and
                // added back under a new id. Neither can over-reach now that a
                // name is matched in full.
                job.match << name;
                const QString ref = o.value(QLatin1String("ref")).toString().trimmed();
                if (!ref.isEmpty()) job.showIds << ref;
            }
            else if (kind == QLatin1String("movie") || kind == QLatin1String("genre")) {
                // A film is asked for by title or by genre, the same two ways a
                // movie slot asks — but Films is forced only where the channel
                // itself airs films. A genre row on a TV channel keeps the
                // episode scan and narrows by the show's own genres; forcing
                // Films here swept the movie library instead (the "always
                // Private Snafu" complaint). anyFilm stays as the line below
                // says: only a library takes everything.
                if (kind == QLatin1String("movie") || isMovieChannel(channel))
                    job.wants = MediaServerSource::Request::Wants::Films;
                if (kind == QLatin1String("movie")) job.titles << name;
                else                                 job.genres << name;
            }
            else if (kind == QLatin1String("library"))  job.library      = name;
            else {
                qWarning("[VirtualChannels] ignoring pool entry of unknown kind '%s'",
                         qPrintable(kind));
                continue;
            }
            job.anyFilm = (kind == QLatin1String("library"));

            // Seasons and episodes switched off live in the channel's own
            // source block, keyed by ids only the server can explain, so they
            // stay there rather than being copied onto each entry. An entry
            // still has to honour them: without this, picking a show through
            // the new entry list would quietly re-air every season the viewer
            // had already switched off.
            const QJsonObject entryExcl =
                channel.value(sourceBlockName(job.src)).toObject()
                       .value(QLatin1String("exclude")).toObject();
            for (const QJsonValue &ev : entryExcl.value(QLatin1String("seasons")).toArray())
                if (ev.isString()) job.excludeSeasons.insert(ev.toString());
            for (const QString &ep : excludedEpisodesIn(entryExcl))
                job.excludeEpisodes.insert(ep);

            jobs.append(job);
        }
    }

    // A channel with plans is told what to air by its blocks, so each one asks
    // for what it names. The pool rows are not read: the plan replaces them,
    // and reading both would air shows no row on the screen accounts for.
    if (!def.plans.isEmpty()) {
        const SlotSource src = sourceOf(channel);
        QVector<PoolJob> planJobs;

        // A block's own bumpers are gathered like anything else, so the jobs
        // that fetch them have to exist before the non-programme jobs are
        // taken -- they are non-programme jobs themselves.
        QHash<int, int> packOfBlock;
        for (const DayPlan &plan : std::as_const(def.plans))
            for (const PlanBlock &b : plan.blocks) {
                const int pack = packForFolders(b.intros, b.outros, b.name);
                if (pack >= 0) packOfBlock.insert(b.id, pack);
            }

        // Everything but the programmes is still gathered: the channel's
        // breaks, and the clips a show's own bumpers point at. Only what airs
        // is the plan's to decide.
        for (const PoolJob &j : std::as_const(jobs))
            if (j.pool != SlotKind::Programme) planJobs.append(j);
        for (const DayPlan &plan : std::as_const(def.plans)) {
            for (const PlanBlock &b : plan.blocks) {
                if (b.draws == PlanBlock::Draws::Anything) continue;   // everything already gathered
                // A block with nothing chosen in it is a break: the card holds
                // its time and it asks the server for nothing. Asking for a
                // show with no name matches nothing, and a programme pool that
                // draws nothing fails the whole channel -- so one blank block
                // would take the other twenty off the air.
                if (b.draws != PlanBlock::Draws::Movie && b.name.trimmed().isEmpty()) continue;

                PoolJob job;
                job.pool      = SlotKind::Programme;
                job.src       = src;
                job.planBlock = b.id;
                job.anyFilm   = false;
                // The block's own bumpers, so a Samurai Jack block is played in
                // and out as itself. A channel written before blocks carried
                // their own keeps working: the bumpers set against that show on
                // its pool row are still found by name.
                job.pack      = packOfBlock.value(b.id, -1);
                if (job.pack < 0)
                    job.pack  = packByName.value(b.name.trimmed().toLower(), -1);
                job.wants     = MediaServerSource::Request::Wants::Episodes;

                switch (b.draws) {
                case PlanBlock::Draws::Series:
                    job.match << b.name;
                    if (!b.ref.isEmpty()) job.showIds << b.ref;
                    break;
                case PlanBlock::Draws::Collection:
                    job.collections << b.name;
                    if (isMovieChannel(channel))
                        job.wants = MediaServerSource::Request::Wants::Films;
                    break;
                case PlanBlock::Draws::Genre:
                    job.genres << b.name;
                    // A genre lives on the SERIES item, so a TV channel keeps
                    // its episode scan and the enumeration narrows by show.
                    // Only a movie channel swaps to the film scan — the twin of
                    // the Collection case above. Forcing Films here swept the
                    // movie library and aired whatever theatrical shorts
                    // happened to carry the genre.
                    if (isMovieChannel(channel))
                        job.wants = MediaServerSource::Request::Wants::Films;
                    break;
                case PlanBlock::Draws::Movie:
                    job.wants = MediaServerSource::Request::Wants::Films;
                    if (b.name.isEmpty()) job.anyFilm = true;
                    else                  job.titles << b.name;
                    break;
                case PlanBlock::Draws::Anything:
                    break;
                }

                // What this block does not air. Its own, where it has any --
                // one block can run the early seasons and the next the later
                // ones. A block that narrows nothing falls back to the
                // channel's, so a channel that had them before it had blocks
                // goes on airing what it was airing.
                const QJsonObject bexcl = QJsonObject::fromVariantMap(b.exclude);
                if (!bexcl.isEmpty()) {
                    for (const QJsonValue &v : bexcl.value(QLatin1String("seasons")).toArray())
                        if (v.isString()) job.excludeSeasons.insert(v.toString());
                    for (const QString &ep : excludedEpisodesIn(bexcl))
                        job.excludeEpisodes.insert(ep);
                } else {
                    const QJsonObject excl =
                        channel.value(sourceBlockName(src)).toObject()
                               .value(QLatin1String("exclude")).toObject();
                    for (const QJsonValue &v : excl.value(QLatin1String("seasons")).toArray())
                        if (v.isString()) job.excludeSeasons.insert(v.toString());
                    for (const QString &ep : excludedEpisodesIn(excl))
                        job.excludeEpisodes.insert(ep);
                }

                planJobs.append(job);
            }
        }
        return planJobs;
    }

    bool haveProgrammes = false;
    for (const PoolJob &j : std::as_const(jobs))
        if (j.pool == SlotKind::Programme) { haveProgrammes = true; break; }

    // Collections and playlists picked in the interface are still written to
    // the channel's source block, so they have to be read whether or not the
    // pool also holds entries. Only `match` there is legacy: reading that
    // beside the entries would air the same shows twice. Without this a
    // collection showed as ticked on the sources screen and never aired.
    if (haveProgrammes) {
        for (const SlotSource src : { SlotSource::Plex, SlotSource::Jellyfin,
                                      SlotSource::Emby }) {
            const QString block = sourceBlockName(src);
            if (!channel.contains(block)) continue;
            const QJsonObject cfg = channel.value(block).toObject();

            PoolJob job;
            job.pool    = SlotKind::Programme;
            job.src     = src;
            job.wants   = isMovieChannel(channel)
                              ? MediaServerSource::Request::Wants::Films
                              : MediaServerSource::Request::Wants::Episodes;
            job.anyFilm = false;
            job.library = cfg.value(QLatin1String("library")).toString();
            const bool onlyPlaylists = isMovieChannel(channel) && playsAPlaylist(channel);
            const bool noPlaylists    = isMovieChannel(channel) && !playsAPlaylist(channel);
            if (!onlyPlaylists)
                for (const QJsonValue &v : cfg.value(QLatin1String("collections")).toArray())
                    if (v.isString()) job.collections << v.toString();
            if (!noPlaylists)
                for (const QJsonValue &v : cfg.value(QLatin1String("playlists")).toArray())
                    if (v.isString()) job.playlists << v.toString();
            for (const QJsonValue &v : cfg.value(QLatin1String("studios")).toArray())
                if (v.isString()) job.studios << v.toString();
            if (job.collections.isEmpty() && job.playlists.isEmpty()
                && job.studios.isEmpty()) continue;

            const QJsonObject excl = cfg.value(QLatin1String("exclude")).toObject();
            for (const QJsonValue &v : excl.value(QLatin1String("seasons")).toArray())
                if (v.isString()) job.excludeSeasons.insert(v.toString());
            for (const QString &ep : excludedEpisodesIn(excl))
                job.excludeEpisodes.insert(ep);
            jobs.append(job);
        }
    }

    if (!haveProgrammes) {
        for (const SlotSource src : { SlotSource::Local, SlotSource::Plex,
                                     SlotSource::Jellyfin, SlotSource::Emby }) {
            const QString block = sourceBlockName(src);
            if (!channel.contains(block)) continue;
            const QJsonObject cfg = channel.value(block).toObject();

            PoolJob job;
            job.pool  = SlotKind::Programme;
            job.src   = src;
            job.wants = isMovieChannel(channel)
                            ? MediaServerSource::Request::Wants::Films
                            : MediaServerSource::Request::Wants::Episodes;
            job.library = cfg.value(QLatin1String("library")).toString();
            for (const QJsonValue &v : cfg.value(QLatin1String("match")).toArray())
                if (v.isString()) job.match << v.toString();
            for (const QJsonValue &v : cfg.value(QLatin1String("collections")).toArray())
                if (v.isString()) job.collections << v.toString();
            // A seeded preset keeps its recipe as a server-side filter in the
            // block and its pool is empty for the run — read the filter, or the
            // channel would sweep the whole library in and call it "Action".
            for (const QJsonValue &v : cfg.value(QLatin1String("genres")).toArray())
                if (v.isString()) job.genres << v.toString();
            for (const QJsonValue &v : cfg.value(QLatin1String("studios")).toArray())
                if (v.isString()) job.studios << v.toString();
            for (const QJsonValue &v : cfg.value(QLatin1String("playlists")).toArray())
                if (v.isString()) job.playlists << v.toString();
            const QJsonObject excl = cfg.value(QLatin1String("exclude")).toObject();
            for (const QJsonValue &v : excl.value(QLatin1String("seasons")).toArray())
                if (v.isString()) job.excludeSeasons.insert(v.toString());
            for (const QString &ep : excludedEpisodesIn(excl))
                job.excludeEpisodes.insert(ep);
            jobs.prepend(job);
            break;
        }
    }
    return jobs;
}

void VirtualChannelsBackend::appendToPool(const PoolJob &job,
                                          const QVector<MediaItem> &items) {
    if (items.isEmpty()) return;

    if (job.apptIndex >= 0) {
        if (job.apptIndex < m_genDef.appointments.size())
            m_genDef.appointments[job.apptIndex].pool.append(items);
        return;
    }

    if (job.pack >= 0 && job.pack < m_genDef.packs.size()
        && (job.pool == SlotKind::Intro || job.pool == SlotKind::Outro)) {
        if (job.pool == SlotKind::Intro) m_genDef.packs[job.pack].intros.append(items);
        else                             m_genDef.packs[job.pack].outros.append(items);
        return;
    }

    switch (job.pool) {
    case SlotKind::Programme: {
        QVector<MediaItem> tagged = items;
        for (MediaItem &m : tagged) {
            if (job.pack >= 0 && job.pack < m_genDef.packs.size()) m.pack = job.pack;
            m.planBlock = job.planBlock;
        }
        m_genDef.programmes.append(tagged);
        return;
    }
    case SlotKind::Intro:      m_genDef.intros.append(items);      return;
    case SlotKind::Outro:      m_genDef.outros.append(items);      return;
    case SlotKind::Commercial: m_genDef.commercials.append(items); return;
    case SlotKind::Bump:       m_genDef.bumps.append(items);       return;
    case SlotKind::Filler:
    case SlotKind::Unknown:    return;
    }
}

bool VirtualChannelsBackend::bookingWants(const PoolJob &job, const QString &title,
                                          const QStringList &genres,
                                          const QStringList &studios) {
    if (job.titles.isEmpty() && job.genres.isEmpty() && job.studios.isEmpty()
        && job.match.isEmpty() && job.collections.isEmpty() && job.playlists.isEmpty())
        return job.anyFilm;

    for (const QString &t : job.titles)
        if (title.compare(t, Qt::CaseInsensitive) == 0) return true;
    for (const QString &g : job.genres)
        for (const QString &has : genres)
            if (has.compare(g, Qt::CaseInsensitive) == 0) return true;
    for (const QString &s : job.studios)
        for (const QString &has : studios)
            if (has.compare(s, Qt::CaseInsensitive) == 0) return true;
    for (const QString &needle : job.match)
        if (!needle.isEmpty() && title.contains(needle, Qt::CaseInsensitive)) return true;
    return false;
}

void VirtualChannelsBackend::parseBookings(const QJsonObject &o, int channelNumber,
                                           ChannelDef &def,
                                           QVector<PoolJob> &plexJobs,
                                           QVector<PoolJob> &serverJobs,
                                           QVector<QPair<int, QStringList>> *folderPools,
                                           QVector<QPair<int, QStringList>> *localTitles) {
    for (const QJsonValue &av : o.value(QLatin1String("appointments")).toArray()) {
        if (!av.isObject()) continue;
        const QJsonObject ao = av.toObject();

        Appointment appt;
        appt.name        = ao.value(QLatin1String("name")).toString();
        appt.minuteOfDay = minuteOfDayFromString(ao.value(QLatin1String("at")).toString());
        if (appt.minuteOfDay < 0) {
            qWarning("[VirtualChannels] channel %d: booking \"%s\" has no usable time, ignored",
                     channelNumber, qPrintable(appt.name));
            continue;
        }
        for (const QJsonValue &dv : ao.value(QLatin1String("days")).toArray()) {
            const int day = dayOfWeekFromString(dv.toString());
            if (day > 0) appt.days.append(day);
        }

        def.appointments.append(appt);
        const int idx = def.appointments.size() - 1;

        QStringList folders;
        const QJsonValue folder = ao.value(QLatin1String("folder"));
        if (folder.isString()) folders << folder.toString();
        for (const QJsonValue &fv : ao.value(QLatin1String("folders")).toArray())
            if (fv.isString()) folders << fv.toString();
        if (!folders.isEmpty()) {
            if (folderPools) {
                folderPools->append(qMakePair(idx, folders));
            } else {
                qWarning("[VirtualChannels] channel %d: booking \"%s\" draws on local folders, "
                         "which a server-sourced channel cannot use; that part is ignored",
                         channelNumber, qPrintable(appt.name));
            }
        }

        if (localTitles) {
            QStringList picks;
            for (const QJsonValue &tv :
                 ao.value(sourceBlockName(SlotSource::Local)).toObject()
                   .value(QLatin1String("titles")).toArray())
                if (tv.isString() && !tv.toString().trimmed().isEmpty()) picks << tv.toString();
            if (!picks.isEmpty()) localTitles->append(qMakePair(idx, picks));
        }

        const QJsonObject apptPlex = ao.value(QLatin1String("plex")).toObject();
        if (!apptPlex.isEmpty()) {
            if (!m_plex) {
                qWarning("[VirtualChannels] channel %d: booking \"%s\" wants Plex, which is unavailable",
                         channelNumber, qPrintable(appt.name));
            } else {
                PoolJob job;
                job.apptIndex  = idx;
                job.wants      = MediaServerSource::Request::Wants::Films;
                job.src     = SlotSource::Plex;
                job.anyFilm = ao.value(QLatin1String("any_film")).toBool(true);
                job.library = apptPlex.value(QLatin1String("library")).toString();
                for (const QJsonValue &tv : apptPlex.value(QLatin1String("titles")).toArray())
                    if (tv.isString()) job.titles << tv.toString();
                for (const QJsonValue &gv : apptPlex.value(QLatin1String("genres")).toArray())
                    if (gv.isString()) job.genres << gv.toString();
                for (const QJsonValue &cv : apptPlex.value(QLatin1String("collections")).toArray())
                    if (cv.isString()) job.collections << cv.toString();
                for (const QJsonValue &pv : apptPlex.value(QLatin1String("playlists")).toArray())
                    if (pv.isString()) job.playlists << pv.toString();
                for (const QJsonValue &mv : apptPlex.value(QLatin1String("match")).toArray())
                    if (mv.isString()) job.match << mv.toString();
                plexJobs.append(job);
            }
        }
        for (const SlotSource src : { SlotSource::Jellyfin, SlotSource::Emby }) {
            const QJsonObject apptCfg = ao.value(sourceBlockName(src)).toObject();
            if (apptCfg.isEmpty()) continue;
            if (!m_server->available(src)) {
                qWarning("[VirtualChannels] channel %d: booking \"%s\" wants %s, which is unavailable",
                         channelNumber, qPrintable(appt.name),
                         qPrintable(MediaServerSource::providerName(src)));
                continue;
            }
            PoolJob job;
            job.apptIndex  = idx;
            job.wants      = MediaServerSource::Request::Wants::Films;
            job.src     = src;
            job.anyFilm = ao.value(QLatin1String("any_film")).toBool(true);
            job.library = apptCfg.value(QLatin1String("library")).toString();
            for (const QJsonValue &tv : apptCfg.value(QLatin1String("titles")).toArray())
                if (tv.isString()) job.titles << tv.toString();
            for (const QJsonValue &gv : apptCfg.value(QLatin1String("genres")).toArray())
                if (gv.isString()) job.genres << gv.toString();
            for (const QJsonValue &cv : apptCfg.value(QLatin1String("collections")).toArray())
                if (cv.isString()) job.collections << cv.toString();
            for (const QJsonValue &mv : apptCfg.value(QLatin1String("match")).toArray())
                if (mv.isString()) job.match << mv.toString();
            serverJobs.append(job);
        }
    }
}

qint64 VirtualChannelsBackend::rotationAt(int channelNumber, qint64 t) {
    const ChannelSchedule &old = scheduleFor(channelNumber);
    if (!old.isValid()) return 0;

    qint64 aired = 0;
    for (const Slot &s : old.slotList()) {
        if (s.start >= t) break;
        if (s.kind == SlotKind::Programme) ++aired;
    }
    return old.rotation() + aired;
}

void VirtualChannelsBackend::marksAt(int channelNumber, qint64 t,
                                     QHash<QString, QString> *perSeries, QString *overall) {
    const ChannelSchedule &old = scheduleFor(channelNumber);
    if (!old.isValid()) return;

    // Carry forward what the last build was told, then replay everything that
    // has aired since, so the marks describe this moment rather than the moment
    // the window was written.
    if (perSeries) *perSeries = old.marks();
    if (overall)   *overall   = old.mark();

    for (const Slot &s : old.slotList()) {
        if (s.start >= t) break;
        if (s.kind != SlotKind::Programme || s.ref.isEmpty()) continue;
        if (overall) *overall = s.ref;
        if (perSeries) {
            const QString name = s.series.trimmed();
            perSeries->insert(name.isEmpty() ? unnamedSeriesKey() : name.toLower(),
                              s.ref);
        }
    }
}

void VirtualChannelsBackend::regenerate(int channelNumber) {
    if (m_genActive) {
        qWarning("[VirtualChannels] generation already running for channel %d", m_genChannel);

        if (m_rebuildTotal > 0) {
            m_rebuildQueue.prepend(channelNumber);
            return;
        }

        emit generationFinished(channelNumber, false,
                                QStringLiteral("Another channel is building"));
        return;
    }

    const QVariantMap raw = channelObject(channelNumber);
    if (raw.isEmpty()) {
        generationEnded(channelNumber, false, QStringLiteral("No such channel"));
        return;
    }
    const QJsonObject o = QJsonObject::fromVariantMap(raw);

    QVector<PoolJob> apptJobs;
    QVector<PoolJob> serverApptJobs;

    ChannelDef def;
    def.number       = channelNumber;
    def.name         = o.value(QLatin1String("name")).toString();
    def.seed         = sanitizedSeed(o.value(QLatin1String("seed")),
                                      static_cast<quint32>(channelNumber));
    def.horizonHours = double(schedule_days()) * 24.0;
    def.order        = orderingFromString(o.value(QLatin1String("order")).toString());
    def.rotation     = rotationAt(channelNumber, nowMs());
    marksAt(channelNumber, nowMs(), &def.marks, &def.mark);
    // Read only while the channel is set to air them. Switching away leaves the
    // plans in the file to come back to, and airs nothing from them.
    def.plans        = usesDayPlan(o) ? readPlans(o) : QVector<DayPlan>{};
    def.adsPerBreak  = o.value(QLatin1String("ads_per_break")).toInt(0);
    {
        const int grid = o.value(QLatin1String("grid_minutes")).toInt(0);
        def.gridMinutes = (grid >= kMinGridMinutes && grid <= kMaxGridMinutes) ? grid : 0;
        if (grid != 0 && def.gridMinutes == 0)
            qWarning("[VirtualChannels] channel %d: ignoring unusable grid of %d minutes",
                     channelNumber, grid);
    }

    // A movie channel decides these itself, so the sources screen carries no
    // ordering or timing row to disagree with. Its running order follows where
    // the films come from: a playlist airs in the order it was written, a
    // selection is shuffled. Films do not sit on a clock -- a two-hour film on
    // a half-hour grid is a card holding the remainder every time.
    if (isMovieChannel(o)) {
        if (playsAPlaylist(o)) {
            def.order = Ordering::AsListed;
        } else {
            const Ordering req = orderingFromString(o.value(QLatin1String("order")).toString());
            def.order = (req == Ordering::Broadcast) ? Ordering::Broadcast : Ordering::Shuffle;
        }
        def.gridMinutes = 0;
    }

    QVector<PoolJob> jobs = readPools(o, def);

    QVector<QPair<int, QStringList>> folderPools;
    QVector<QPair<int, QStringList>> localApptTitles;
    // Movie slots are read for every channel but a movie one, where booking a
    // film to a time means nothing because every programme is already a film.
    // The slots stay in the file untouched, so switching the channel back to TV
    // brings them back exactly as they were -- but nothing airs from them while
    // the sources screen is not showing them.
    if (!isMovieChannel(o))
        parseBookings(o, channelNumber, def, apptJobs, serverApptJobs, &folderPools,
                      &localApptTitles);

    m_genQueue.clear();
    m_genCursor = 0;
    const QString absRoot = QFileInfo(m_mediaRoot).canonicalFilePath();
    const auto enqueue = [&](const QStringList &dirs, SlotKind kind,
                             int apptIndex = -1, int pack = -1, int planBlock = -1) {
        for (const QString &d : dirs)
            for (const QString &rel : mediaFilesUnder(d))
                m_genQueue.push_back({ QDir(absRoot).filePath(rel), rel, kind,
                                       apptIndex, pack, planBlock });
    };
    m_localLibrary.setMediaRoot(m_mediaRoot);
    // The between-build check lists series/ and movies/ only, so it cannot see
    // an episode added inside a show it already knows.
    m_localLibrary.refresh();
    for (const auto &pool : std::as_const(localApptTitles)) {
        for (const QString &title : pool.second) {
            const QString rel = m_localLibrary.movieRefFor(title);
            if (rel.isEmpty()) {
                qWarning("[VirtualChannels] channel %d: slot film \"%s\" is not in the library",
                         channelNumber, qPrintable(title));
                continue;
            }
            m_genQueue.push_back({ QDir(absRoot).filePath(rel), rel,
                                   SlotKind::Programme, pool.first, -1 });
        }
    }

    // Films only here. Every other folder is taken as it is -- a bump named
    // "trailer" is a bump.
    for (const auto &pool : std::as_const(folderPools)) {
        for (const QString &d : pool.second)
            for (const QString &rel : mediaFilesUnder(d)) {
                if (vchan::LocalLibrary::isExtraPath(rel)) continue;
                m_genQueue.push_back({ QDir(absRoot).filePath(rel), rel,
                                       SlotKind::Programme, pool.first, -1 });
            }
    }

    QVector<PoolJob> plexJobs   = apptJobs;
    QVector<PoolJob> serverJobs = serverApptJobs;
    for (const PoolJob &job : std::as_const(jobs)) {
        switch (job.src) {
        case SlotSource::Local:
            if (!job.match.isEmpty() || !job.titles.isEmpty()) {
                // Library items resolve through the same scan the picker
                // browsed, so what was ticked is what airs.
                m_localLibrary.setMediaRoot(m_mediaRoot);
                QStringList refs;
                for (const QString &showName : job.match) {
                    const auto eps = m_localLibrary.episodesFor(
                        showName,
                        QStringList(job.excludeSeasons.cbegin(), job.excludeSeasons.cend()),
                        QStringList(job.excludeEpisodes.cbegin(), job.excludeEpisodes.cend()));
                    if (eps.isEmpty())
                        qWarning("[VirtualChannels] channel %d: local series '%s' matched nothing",
                                 channelNumber, qPrintable(showName));

                    // The show, not the season folder the file happens to sit
                    // in: grouping keys on this, and every "Season 1" would
                    // otherwise be treated as one programme.
                    QString display = showName;
                    qint64  showAir = 0;
                    for (const vchan::LocalShow &sh : m_localLibrary.shows()) {
                        if (!vchan::LocalLibrary::matchesName(sh.name, sh.year, sh.folder, showName))
                            continue;
                        display = sh.name;
                        showAir = airedAtMs(QString(), sh.year > 0 ? QVariant(sh.year) : QVariant());
                        break;
                    }
                    for (const vchan::LocalEpisode &ep : eps)
                        m_genQueue.push_back({ QDir(absRoot).filePath(ep.ref), ep.ref,
                                               job.pool, job.apptIndex, job.pack,
                                               job.planBlock,
                                               display, showAir, ep.season, ep.number });
                }
                for (const QString &film : job.titles) {
                    if (job.excludeEpisodes.contains(film)) continue;
                    const QString ref = m_localLibrary.movieRefFor(film);
                    if (ref.isEmpty()) {
                        qWarning("[VirtualChannels] channel %d: local film '%s' matched nothing",
                                 channelNumber, qPrintable(film));
                        continue;
                    }
                    // A film's year, so broadcast order can place it among the
                    // episodes rather than in the undated pile at the end.
                    qint64 filmAir = 0;
                    for (const vchan::LocalMovie &mv : m_localLibrary.movies()) {
                        if (mv.ref != ref) continue;
                        filmAir = airedAtMs(QString(), mv.year > 0 ? QVariant(mv.year) : QVariant());
                        break;
                    }
                    m_genQueue.push_back({ QDir(absRoot).filePath(ref), ref,
                                           job.pool, job.apptIndex, job.pack,
                                           job.planBlock,
                                           QString(), filmAir, -1, -1 });
                }
                for (const QString &rel : std::as_const(refs))
                    m_genQueue.push_back({ QDir(absRoot).filePath(rel), rel,
                                           job.pool, job.apptIndex, job.pack,
                                           job.planBlock });
            } else {
                enqueue({ job.library }, job.pool, job.apptIndex, job.pack, job.planBlock);
            }
            break;
        case SlotSource::Plex:
            if (!m_plex) {
                qWarning("[VirtualChannels] channel %d: Plex is not available for one of its pools",
                         channelNumber);
                break;
            }
            plexJobs.append(job);
            break;
        case SlotSource::Jellyfin:
        case SlotSource::Emby:
            if (!m_server->available(job.src)) {
                qWarning("[VirtualChannels] channel %d: %s is not available for one of its pools",
                         channelNumber, qPrintable(MediaServerSource::providerName(job.src)));
                break;
            }
            serverJobs.append(job);
            break;
        }
    }

    if (m_genQueue.isEmpty() && plexJobs.isEmpty() && serverJobs.isEmpty()) {
        generationEnded(channelNumber, false,
                        QStringLiteral("No media found for this channel"));
        return;
    }
    if (!m_genQueue.isEmpty() && !m_probe.isUsable()) {
        generationEnded(channelNumber, false,
                        QStringLiteral("No ffprobe or mpv available to read durations"));
        return;
    }

    if (!def.appointments.isEmpty())
        qDebug("[VirtualChannels] channel %d: %lld appointment(s) declared",
               channelNumber, static_cast<long long>(def.appointments.size()));

    m_genActive        = true;
    m_genChannel       = channelNumber;
    m_genDef           = def;
    m_pgApptJobs       = plexJobs;
    m_pgApptCursor     = 0;
    m_serverApptJobs   = serverJobs;
    m_serverApptCursor = 0;
    m_serverJobActive  = false;

    if (!m_genQueue.isEmpty()) {
        emit generationProgress(channelNumber, 0, m_genQueue.size());
        m_genTimer->start();
        return;
    }
    emit generationProgress(channelNumber, 0, 0);
    serverApptNext();
}

void VirtualChannelsBackend::onGenerationTick() {
    if (!m_genActive) { m_genTimer->stop(); return; }

    QElapsedTimer tick;
    tick.start();
    const int start = m_genCursor;
    const int end   = qMin(m_genCursor + kProbeBatchPerTick, m_genQueue.size());
    for (; m_genCursor < end; ++m_genCursor) {
        if (m_genCursor > start && tick.elapsed() > kProbeBudgetPerTickMs) break;

        const PendingItem &p = m_genQueue[m_genCursor];
        const qint64 dur = m_probe.durationMs(p.absPath);
        if (dur <= 0) {
            qWarning("[VirtualChannels] no usable duration, skipping: %s", qPrintable(p.rel));
            continue;
        }
        MediaItem m;
        m.ref   = p.rel;
        m.src   = SlotSource::Local;
        m.durMs = dur;
        m.title = QFileInfo(p.rel).completeBaseName();
        m.airMs     = p.airMs;
        m.seasonNo  = p.seasonNo;
        m.episodeNo = p.episodeNo;
        if (!p.series.isEmpty()) {
            m.series = p.series;
        } else {
            const QString parent = QFileInfo(p.rel).dir().dirName();
            if (!parent.isEmpty() && parent != QLatin1String(".")) m.series = parent;
        }

        if (p.apptIndex >= 0 && p.apptIndex < m_genDef.appointments.size()) {
            m_genDef.appointments[p.apptIndex].pool.append(m);
            continue;
        }

        const bool hasPack = p.pack >= 0 && p.pack < m_genDef.packs.size();
        if (hasPack && p.kind == SlotKind::Intro) {
            m_genDef.packs[p.pack].intros.append(m);
            continue;
        }
        if (hasPack && p.kind == SlotKind::Outro) {
            m_genDef.packs[p.pack].outros.append(m);
            continue;
        }
        if (hasPack && p.kind == SlotKind::Programme) m.pack = p.pack;
        m.planBlock = p.planBlock;

        switch (p.kind) {
        case SlotKind::Programme:  m_genDef.programmes.append(m);  break;
        case SlotKind::Intro:      m_genDef.intros.append(m);      break;
        case SlotKind::Outro:      m_genDef.outros.append(m);      break;
        case SlotKind::Commercial: m_genDef.commercials.append(m); break;
        case SlotKind::Bump:       m_genDef.bumps.append(m);       break;
        case SlotKind::Filler:
        case SlotKind::Unknown:    break;
        }
    }

    emit generationProgress(m_genChannel, m_genCursor, m_genQueue.size());
    if (m_genCursor < m_genQueue.size())
        return;

    m_genTimer->stop();
    m_probe.save();

    serverApptNext();
}

// One episode can reach the pool by more than one road -- picked as a series
// and again inside a collection that holds the same show. A pool holding it
// twice airs it twice as often as everything beside it, and the second copy
// sits one place along, so a rebuild resuming after the first lands straight
// back on it. The first arrival wins.
//
// Once per block, though, not once per channel: two blocks that draw on the
// same collection each need their own copy, and a channel-wide sweep would
// give every episode to whichever block asked first and leave the other
// holding nothing -- which airs as the card, for as long as the block runs.
// Nothing on a free-run channel belongs to a block, so there it is unchanged.
QVector<MediaItem>
VirtualChannelsBackend::keepEachProgrammeOnce(const QVector<MediaItem> &programmes) {
    QSet<QString> seen;
    QVector<MediaItem> once;
    once.reserve(programmes.size());
    for (const MediaItem &m : programmes) {
        if (m.ref.isEmpty()) { once.append(m); continue; }
        const QString key = QString::number(m.planBlock) + QLatin1Char('\x1f') + m.ref;
        if (seen.contains(key)) continue;
        seen.insert(key);
        once.append(m);
    }
    return once;
}

void VirtualChannelsBackend::finishLocalGeneration() {
    if (m_seedActive) { finishSeeding(); return; }
    {
        const QVector<MediaItem> once = keepEachProgrammeOnce(m_genDef.programmes);
        if (once.size() != m_genDef.programmes.size())
            qInfo("[VirtualChannels] channel %d: %lld programme(s) reached the pool "
                  "more than once and were kept once",
                  m_genChannel,
                  static_cast<long long>(m_genDef.programmes.size() - once.size()));
        m_genDef.programmes = once;
    }

    if (!m_genDef.isPlayable()) {
        finishGeneration(false, QStringLiteral("No programmes with a usable duration"));
        return;
    }

    const qint64 start = nowMs();
    const QVector<Slot> placed = generateSlots(m_genDef, start);
    if (placed.isEmpty()) {
        finishGeneration(false, QStringLiteral("Generated an empty timeline"));
        return;
    }

    const QString path = scheduleFilePath(m_genChannel);
    QDir().mkpath(QFileInfo(path).absolutePath());

    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        finishGeneration(false, QStringLiteral("Could not write the schedule"));
        return;
    }
    f.write(serializeSchedule(m_genDef, start - 1000, placed));
    if (!f.commit()) {
        finishGeneration(false, QStringLiteral("Could not commit the schedule"));
        return;
    }

    invalidateCache(m_genChannel);

    const double hours = double(placed.last().end() - start) / 3600000.0;
    QString summary = QStringLiteral("%1 slots over %2 hours")
                          .arg(placed.size())
                          .arg(hours, 0, 'f', 1);
    if (placed.size() >= kMaxSlotsPerChannel)
        summary += QStringLiteral(" (slot limit reached before %1 day(s) — "
                                  "this channel's programmes are very short)")
                       .arg(schedule_days());

    finishGeneration(true, summary);
}

void VirtualChannelsBackend::generationEnded(int channelNumber, bool ok,
                                            const QString &message) {
    if (m_seedActive) {
        // A seed pass that found nothing answers through its own signal, and
        // the channel stays put: the preset flow removes a channel it never
        // got content for rather than parking an empty one on the dial.
        m_seedActive = false;
        m_genActive = false;
        m_genChannel = -1;
        if (m_genTimer) m_genTimer->stop();
        m_genQueue.clear();
        reportSeedFailure(channelNumber, message);
        return;
    }
    emit generationFinished(channelNumber, ok, message);

    if (m_rebuildTotal > 0) {
        if (ok) ++m_rebuildOk;
        else    ++m_rebuildFailed;
    }
    rebuildNextOrFinish();
}

void VirtualChannelsBackend::rebuildNextOrFinish() {
    if (!m_rebuildQueue.isEmpty()) {
        const int next = m_rebuildQueue.takeFirst();
        if (m_rebuildTotal > 0) {
            const int done = m_rebuildOk + m_rebuildFailed;
            emit actionStatus(QStringLiteral("Rebuilding channel %1 — %2 of %3")
                                  .arg(next).arg(done + 1).arg(m_rebuildTotal));
        }
        QMetaObject::invokeMethod(this, [this, next] { regenerate(next); },
                                  Qt::QueuedConnection);
        return;
    }

    if (m_rebuildTotal <= 0) return;

    QString summary;
    if (m_rebuildFailed == 0)
        summary = QStringLiteral("Built %1 channel%2")
                      .arg(m_rebuildOk).arg(m_rebuildOk == 1 ? "" : "s");
    else if (m_rebuildOk == 0)
        summary = QStringLiteral("Could not rebuild any of %1 channels")
                      .arg(m_rebuildFailed);
    else
        summary = QStringLiteral("Built %1 of %2 channels — %3 had nothing to build")
                      .arg(m_rebuildOk).arg(m_rebuildOk + m_rebuildFailed).arg(m_rebuildFailed);

    qInfo("[VirtualChannels] rebuild all: %s", qPrintable(summary));
    emit actionStatus(summary);
    m_rebuildTotal = m_rebuildOk = m_rebuildFailed = 0;
}

void VirtualChannelsBackend::finishGeneration(bool ok, const QString &message) {
    const int ch = m_genChannel;
    m_genActive = false;
    m_genChannel = -1;
    m_genQueue.clear();
    m_genDef = ChannelDef{};
    m_genTimer->stop();
    if (ok) qInfo("[VirtualChannels] channel %d regenerated: %s", ch, qPrintable(message));
    else    qWarning("[VirtualChannels] channel %d generation failed: %s", ch, qPrintable(message));

    generationEnded(ch, ok, message);
}

// ---------------------------------------------------------------------------
// Plex enumeration
//
// Plex answers with one signal per kind (librariesLoaded / itemsLoaded /
// childrenLoaded) carrying no reference to the request that produced it. There
// is therefore no way to run several lookups at once and tell the replies
// apart, so enumeration is strictly serialised: issue one call, wait, advance.
// For a handful of series that is a few dozen round trips, which is fine as a
// one-off at generation time.
// ---------------------------------------------------------------------------

namespace {

constexpr int kPlexEnumTimeoutMs = 20000;

// One hop is one load_* request. The watchdog is a per-request timer restarted
// on every hop, so on its own it cannot stop a server that keeps answering a
// cycle. The total budget covers the largest legitimate walk: every show and
// every season gets one request, with slack for library/set lookups.
constexpr int kPlexEnumMaxHops = 3 * vchan::kMaxServerItems + 64;

struct PlexEnumGuard {
    QSet<QString> visited;
    int           hops = 0;

    void reset() { visited.clear(); hops = 0; }
    bool takeHop() { return ++hops <= kPlexEnumMaxHops; }
    // Mark before enqueueing: a reply that names an item already in flight
    // must not put it on a queue a second time.
    bool alreadySeen(const QString &key) {
        if (key.isEmpty()) return false;
        if (visited.contains(key)) return true;
        visited.insert(key);
        return false;
    }
};

// File-local on purpose: generation callbacks all land on the GUI thread, and
// the two-sided enumeration harness compiles this translation unit against the
// shipped header. Keeping the guard here leaves the class layout untouched.
PlexEnumGuard g_plexEnumGuard;
}

void VirtualChannelsBackend::ensurePlexTimer() {
    if (m_pgTimer) return;
    m_pgTimer = new QTimer(this);
    m_pgTimer->setSingleShot(true);
    m_pgTimer->setInterval(kPlexEnumTimeoutMs);
    connect(m_pgTimer, &QTimer::timeout, this, &VirtualChannelsBackend::onPlexEnumTimeout);
}

bool VirtualChannelsBackend::plexExcluded(const QString &ratingKey, bool isSeason) const {
    return isSeason ? m_pgExcludeSeasons.contains(ratingKey)
                    : m_pgExcludeEpisodes.contains(ratingKey);
}

bool VirtualChannelsBackend::plexItemToMedia(const QVariantMap &m, MediaItem *out) const {
    if (!out) return false;
    const QString key = m.value("ratingKey").toString();
    const qint64  dur = qint64(m.value("duration").toLongLong());
    if (key.isEmpty() || dur <= 0) return false;

    out->src    = SlotSource::Plex;
    out->ref    = key;
    out->durMs  = dur;
    out->title  = m.value("title").toString();
    out->series = m.value("grandparentTitle").toString();
    out->desc   = m.value("summary").toString();
    for (const char *k : { "thumb", "parentThumb", "grandparentThumb" }) {
        const QString v = m.value(QLatin1String(k)).toString();
        if (!v.isEmpty()) { out->art = v; break; }
    }
    const int season  = m.value("parentIndex").toInt();
    const int episode = m.value("index").toInt();
    out->seasonNo  = season  > 0 ? season  : -1;
    out->episodeNo = episode > 0 ? episode : -1;
    if (season > 0 && episode > 0)
        out->ep = QStringLiteral("S%1E%2")
                      .arg(season, 2, 10, QLatin1Char('0'))
                      .arg(episode, 2, 10, QLatin1Char('0'));

    QVariant year = m.value("year");
    if (!year.isValid() || year.toInt() <= 0) year = m.value("parentYear");
    out->airMs = airedAtMs(m.value("originallyAvailableAt").toString(), year);
    return true;
}

void VirtualChannelsBackend::plexEnumStart(int channelNumber,
                                           const ChannelDef &def,
                                           const QString &library,
                                           const QStringList &match,
                                           const QStringList &showIds,
                                           const QStringList &genres,
                                           const QStringList &studios) {
    if (!m_plex) { plexEnumFail(QStringLiteral("Plex is not available")); return; }

    m_pgChannel     = channelNumber;
    m_pgDef         = def;
    m_pgLibraryName = library;
    m_pgMatch       = match;
    m_pgShowIds     = showIds;
    m_pgGenres      = genres;
    m_pgStudios     = studios;
    m_pgSections.clear();
    m_pgShows.clear();
    m_pgSeasons.clear();
    m_pgEpisodes.clear();
    g_plexEnumGuard.reset();
    m_pgPendingCollections.clear();
    m_pgPendingPlaylists.clear();
    m_pgAskedCollections = false;
    m_pgAskedPlaylists   = false;

    ensurePlexTimer();

    m_pgStage = PlexStage::Libraries;
    m_pgTimer->start();
    emit generationProgress(channelNumber, 0, 0);
    QMetaObject::invokeMethod(m_plex, "load_libraries");
}

void VirtualChannelsBackend::plexEnumNext() {
    if (!g_plexEnumGuard.takeHop()) {
        m_pgTimer->stop();
        plexEnumFail(QStringLiteral("Plex enumeration exceeded its item budget"));
        return;
    }
    m_pgTimer->start();

    if (!m_pgPendingCollections.isEmpty()) {
        m_pgStage = PlexStage::CollectionItems;
        QMetaObject::invokeMethod(m_plex, "load_collection_items",
                                  Q_ARG(QString, m_pgPendingCollections.takeFirst()));
        return;
    }
    if (!m_pgPendingPlaylists.isEmpty()) {
        m_pgStage = PlexStage::PlaylistItems;
        QMetaObject::invokeMethod(m_plex, "load_playlist_items",
                                  Q_ARG(QString, m_pgPendingPlaylists.takeFirst()));
        return;
    }

    if (!m_pgShows.isEmpty()) {
        m_pgStage = PlexStage::Seasons;
        const QString key = m_pgShows.takeFirst();
        QMetaObject::invokeMethod(m_plex, "load_children", Q_ARG(QString, key));
        return;
    }
    if (!m_pgSeasons.isEmpty()) {
        m_pgStage = PlexStage::Episodes;
        const QString key = m_pgSeasons.takeFirst();
        QMetaObject::invokeMethod(m_plex, "load_children", Q_ARG(QString, key));
        return;
    }
    if (!m_pgSections.isEmpty()) {
        const QString sec = m_pgSections.takeFirst();
        if (!m_pgCollections.isEmpty() && !m_pgAskedCollections) {
            m_pgStage = PlexStage::Collections;
            m_pgSections.prepend(sec);
            m_pgAskedCollections = true;
            QMetaObject::invokeMethod(m_plex, "load_collections", Q_ARG(QString, sec));
            return;
        }
        if (!m_pgPlaylists.isEmpty() && !m_pgAskedPlaylists) {
            m_pgStage = PlexStage::Playlists;
            m_pgSections.prepend(sec);
            m_pgAskedPlaylists = true;
            QMetaObject::invokeMethod(m_plex, "load_playlists", Q_ARG(QString, sec));
            return;
        }
        m_pgStage = PlexStage::Shows;
        QMetaObject::invokeMethod(m_plex, "load_library_all", Q_ARG(QString, sec));
        return;
    }
    m_pgTimer->stop();
    plexEnumFinish();
}

void VirtualChannelsBackend::onPlexLibrariesLoaded(const QVariant &libraries) {
    if (m_pgStage == PlexStage::BrowseLibraries) {
        m_browseItems.clear();
        m_pgSections.clear();
        for (const QVariant &v : libraries.toList()) {
            const QVariantMap m = v.toMap();
            const QString type = m.value("sectionType").toString();
            if (!browseKeepsLibrary(m_browseKind, type)) continue;
            QString id = m.value("sectionId").toString();
            if (id.isEmpty()) id = m.value("key").toString();
            if (!id.isEmpty()) m_pgSections << id;
        }
        if (m_pgSections.isEmpty()) { browseFail(QStringLiteral("No matching libraries")); return; }

        const QString sec = m_pgSections.takeFirst();
        m_pgTimer->start();
        if (m_browseKind == QLatin1String("shows")) {
            m_pgStage = PlexStage::BrowseShows;
            QMetaObject::invokeMethod(m_plex, "load_library_all", Q_ARG(QString, sec));
        } else if (m_browseKind == QLatin1String("movies")
                   || m_browseKind == QLatin1String("moviegenres")
                   || m_browseKind == QLatin1String("moviestudios")) {
            m_pgStage = PlexStage::BrowseMovies;
            QMetaObject::invokeMethod(m_plex, "load_library_all", Q_ARG(QString, sec));
        } else if (m_browseKind == QLatin1String("collections")
                   || m_browseKind == QLatin1String("tvcollections")
                   || m_browseKind == QLatin1String("moviecollections")) {
            m_pgStage = PlexStage::BrowseCollections;
            QMetaObject::invokeMethod(m_plex, "load_collections", Q_ARG(QString, sec));
        } else {
            m_pgStage = PlexStage::BrowsePlaylists;
            QMetaObject::invokeMethod(m_plex, "load_playlists", Q_ARG(QString, sec));
        }
        return;
    }

    if (m_pgStage == PlexStage::ApptLibraries) {
        const PoolJob &job = m_pgApptJobs[m_pgApptCursor];
        for (const QVariant &v : libraries.toList()) {
            const QVariantMap m = v.toMap();
            if (m.value("sectionType").toString() != QLatin1String("movie")) continue;
            if (!job.library.isEmpty()
                && m.value("title").toString().compare(job.library, Qt::CaseInsensitive) != 0)
                continue;
            QString id = m.value("sectionId").toString();
            if (id.isEmpty()) id = m.value("key").toString();
            if (!id.isEmpty()) m_pgApptSections << id;
        }
        if (m_pgApptSections.isEmpty()) {
            qWarning("[VirtualChannels] no movie library found for a booking; it will not air");
            ++m_pgApptCursor;
            plexApptNext();
            return;
        }
        m_pgApptAllSections = m_pgApptSections;
        m_pgApptPhase = ApptPhase::Items;
        plexApptAdvance();
        return;
    }

    if (m_pgStage != PlexStage::Libraries) return;

    for (const QVariant &v : libraries.toList()) {
        const QVariantMap m = v.toMap();
        if (m.value("sectionType").toString() != QLatin1String("show")) continue;
        if (!m_pgLibraryName.isEmpty()
            && m.value("title").toString().compare(m_pgLibraryName, Qt::CaseInsensitive) != 0)
            continue;
        QString id = m.value("sectionId").toString();
        if (id.isEmpty()) id = m.value("key").toString();
        if (!id.isEmpty()) m_pgSections << id;
    }

    if (m_pgSections.isEmpty()) {
        plexEnumFail(m_pgLibraryName.isEmpty()
                         ? QStringLiteral("No TV libraries found on Plex")
                         : QStringLiteral("No TV library named %1").arg(m_pgLibraryName));
        return;
    }
    plexEnumNext();
}

void VirtualChannelsBackend::onPlexItemsLoaded(const QVariant &items) {
    if (m_pgStage == PlexStage::BrowseMovies) {
        const QString field = m_browseKind == QLatin1String("moviegenres")
                                  ? QStringLiteral("genres")
                                  : m_browseKind == QLatin1String("moviestudios")
                                      ? QStringLiteral("studios") : QString();

        for (const QVariant &v : items.toList()) {
            const QVariantMap m = v.toMap();
            if (m.value("type").toString() != QLatin1String("movie")) continue;

            QStringList values;
            if (field.isEmpty()) values << m.value("title").toString();
            else                 values = m.value(field).toStringList();

            for (const QString &value : std::as_const(values)) {
                if (value.isEmpty()) continue;
                // Tallied rather than de-duplicated by scanning what is already
                // there: the picker says how many films carry a genre, and a
                // genre with one film in it is worth seeing before you pick it.
                const int seen = ++m_browseTally[value];
                if (seen > 1) continue;
                m_browseItems.append(QVariantMap{{"id", value}, {"label", value},
                                                 {"sub", QString()}});
            }
        }
        if (!m_pgSections.isEmpty()) {
            m_pgTimer->start();
            QMetaObject::invokeMethod(m_plex, "load_library_all",
                                      Q_ARG(QString, m_pgSections.takeFirst()));
            return;
        }
        m_pgStage = PlexStage::Idle;
        m_pgTimer->stop();
        if (m_browseKind == QLatin1String("moviegenres")
            || m_browseKind == QLatin1String("moviestudios")) {
            for (QVariant &e : m_browseItems) {
                QVariantMap row = e.toMap();
                row["sub"] = countedAs(m_browseTally.value(row.value("label").toString()),
                                       "FILM", "FILMS");
                e = row;
            }
        }
        if (m_browseKind != QLatin1String("movies")) {
            std::sort(m_browseItems.begin(), m_browseItems.end(),
                      [](const QVariant &a, const QVariant &b) {
                          return a.toMap().value("label").toString().compare(
                                     b.toMap().value("label").toString(),
                                     Qt::CaseInsensitive) < 0;
                      });
        }
        const QString kind = m_browseKind; m_browseKind.clear();
        if (kind == QLatin1String("movies"))
            m_browseCache.insert(QStringLiteral("plex:movies"), m_browseItems);
        emit sourceBrowseReady(kind, m_browseItems);
        m_browseItems.clear();
        return;
    }

    if (m_pgStage == PlexStage::BrowseShows) {
        for (const QVariant &v : items.toList()) {
            const QVariantMap m = v.toMap();
            const QString key = m.value("ratingKey").toString();
            const QString title = m.value("title").toString();
            if (key.isEmpty() || title.isEmpty()) continue;
            m_browseItems.append(QVariantMap{{"id", key}, {"label", title}, {"sub", QString()}});
        }
        if (!m_pgSections.isEmpty()) {
            m_pgTimer->start();
            QMetaObject::invokeMethod(m_plex, "load_library_all",
                                      Q_ARG(QString, m_pgSections.takeFirst()));
            return;
        }
        m_pgStage = PlexStage::Idle;
        m_pgTimer->stop();
        const QString kind = m_browseKind; m_browseKind.clear();
        m_browseCache.insert(QStringLiteral("plex:shows"), m_browseItems);
        emit sourceBrowseReady(kind, m_browseItems);
        m_browseItems.clear();
        return;
    }

    if (m_pgStage == PlexStage::ApptItems) {
        QVariantList cachedMovies = m_browseCache.value(QStringLiteral("plex:movies"));
        if (m_pgApptCursor == 0 && cachedMovies.isEmpty()) {
            for (const QVariant &v : items.toList()) {
                const QVariantMap m = v.toMap();
                if (m.value("type").toString() != QLatin1String("movie")) continue;
                const QString key = m.value("ratingKey").toString();
                const QString title = m.value("title").toString();
                if (!key.isEmpty() && !title.isEmpty())
                    cachedMovies.append(QVariantMap{{"id", key}, {"label", title}, {"sub", QString()}});
            }
            if (!cachedMovies.isEmpty())
                m_browseCache.insert(QStringLiteral("plex:movies"), cachedMovies);
        }
        plexApptCollect(items.toList(), /*applyCriteria*/ true);
        plexApptAdvance();
        return;
    }

    if (m_pgStage == PlexStage::ApptCollectionItems
        || m_pgStage == PlexStage::ApptPlaylistItems) {
        plexApptCollect(items.toList(), /*applyCriteria*/ false);
        plexApptAdvance();
        return;
    }

    if (m_pgStage == PlexStage::CollectionItems || m_pgStage == PlexStage::PlaylistItems) {
        for (const QVariant &v : items.toList()) {
            const QVariantMap m = v.toMap();
            const QString type = m.value("type").toString();
            const QString key  = m.value("ratingKey").toString();
            if (key.isEmpty()) continue;

            if (type == QLatin1String("show")) {
                if (g_plexEnumGuard.alreadySeen(key)) continue;
                if (m_pgShows.size() >= vchan::kMaxServerItems) continue;
                m_pgShows << key;
                continue;
            }
            if (plexExcluded(key, /*isSeason*/ false)) continue;
            if (m_pgEpisodes.size() >= vchan::kMaxServerItems) continue;
            MediaItem item;
            if (plexItemToMedia(m, &item)) m_pgEpisodes.push_back(item);
        }
        emit generationProgress(m_pgChannel, m_pgEpisodes.size(),
                                m_pgEpisodes.size() + m_pgShows.size());
        plexEnumNext();
        return;
    }

    if (m_pgStage != PlexStage::Shows) return;

    // Naming nothing at all means the whole library, which is what a channel
    // pointed at a library asks for. A pass scoped to a collection or a playlist
    // has named something: its shows arrive from that listing, so taking them
    // from here as well would sweep the library in behind them.
    const bool takesWholeLibrary =
        m_pgMatch.isEmpty() && m_pgShowIds.isEmpty() && m_pgGenres.isEmpty()
        && m_pgStudios.isEmpty() && m_pgCollections.isEmpty() && m_pgPlaylists.isEmpty();

    if (m_seedActive) {
        QVariantList showsCache;
        for (const QVariant &v : items.toList()) {
            const QVariantMap m = v.toMap();
            const QString key = m.value("ratingKey").toString();
            const QString title = m.value("title").toString();
            if (!key.isEmpty() && !title.isEmpty())
                showsCache.append(QVariantMap{{"id", key}, {"label", title}, {"sub", QString()}});
        }
        if (!showsCache.isEmpty())
            m_browseCache.insert(QStringLiteral("plex:shows"), showsCache);
    }

    for (const QVariant &v : items.toList()) {
        const QVariantMap m = v.toMap();
        const QString title = m.value("title").toString();
        const QString key   = m.value("ratingKey").toString();

        // A show is taken by its id where the picker stored one, and otherwise
        // by its whole name. Matching a name as a substring made one entry
        // claim every show whose title began the same way, so "STAR TREK" took
        // the franchise. Jellyfin and Emby already compare a series in full.
        bool wanted = takesWholeLibrary;
        if (!wanted && !key.isEmpty()) wanted = m_pgShowIds.contains(key);
        for (const QString &want : m_pgMatch) {
            if (wanted) break;
            wanted = title.compare(want, Qt::CaseInsensitive) == 0;
        }
        if (!wanted && !m_pgGenres.isEmpty()) {
            const QStringList genres = m.value("genres").toStringList();
            for (const QString &want : std::as_const(m_pgGenres)) {
                for (const QString &has : genres) {
                    if (has.compare(want, Qt::CaseInsensitive) == 0) {
                        wanted = true;
                        break;
                    }
                }
                if (wanted) break;
            }
        }
        if (!wanted && !m_pgStudios.isEmpty()) {
            const QStringList studios = m.value("studios").toStringList();
            for (const QString &want : std::as_const(m_pgStudios)) {
                for (const QString &has : studios) {
                    if (has.compare(want, Qt::CaseInsensitive) == 0) {
                        wanted = true;
                        break;
                    }
                }
                if (wanted) break;
            }
        }
        if (!wanted) continue;
        if (g_plexEnumGuard.alreadySeen(key)) continue;
        if (m_pgShows.size() >= vchan::kMaxServerItems) break;
        m_pgShows << key;
    }

    emit generationProgress(m_pgChannel, 0, m_pgShows.size());
    plexEnumNext();
}

void VirtualChannelsBackend::onPlexChildrenLoaded(const QVariant &items) {
    if (m_pgStage == PlexStage::BrowseChildren) {
        QVariantList out;
        for (const QVariant &v : items.toList()) {
            const QVariantMap m = v.toMap();
            const QString key = m.value("ratingKey").toString();
            if (key.isEmpty()) continue;
            QString label = m.value("title").toString();
            QString sub;
            const int season  = m.value("parentIndex").toInt();
            const int episode = m.value("index").toInt();
            if (m.value("type").toString() == QLatin1String("episode")
                && season > 0 && episode > 0)
                sub = QStringLiteral("S%1E%2").arg(season, 2, 10, QLatin1Char('0'))
                                              .arg(episode, 2, 10, QLatin1Char('0'));
            if (label.isEmpty()) label = key;
            out.append(QVariantMap{{"id", key}, {"label", label}, {"sub", sub}});
        }
        m_pgStage = PlexStage::Idle;
        m_pgTimer->stop();
        const QString kind = m_browseKind; m_browseKind.clear();
        emit sourceBrowseReady(kind, out);
        return;
    }

    if (m_pgStage != PlexStage::Seasons && m_pgStage != PlexStage::Episodes) return;

    int skippedSeasons = 0, skippedEpisodes = 0;
    for (const QVariant &v : items.toList()) {
        const QVariantMap m = v.toMap();
        const QString type  = m.value("type").toString();
        const QString key   = m.value("ratingKey").toString();
        if (key.isEmpty()) continue;

        // A season inside a season is the cycle this guard exists for: Plex
        // happily returns a season as its own child. Only the Se stage asks
        // for seasons, so an Episodes-stage season is never worth enqueueing.
        const bool isSeason = type == QLatin1String("season");
        if (isSeason && m_pgStage == PlexStage::Episodes) continue;
        if (g_plexEnumGuard.alreadySeen(key)) continue;
        if (isSeason ? m_pgSeasons.size() >= vchan::kMaxServerItems
                     : m_pgEpisodes.size() >= vchan::kMaxServerItems)
            continue;

        if (isSeason) {
            if (plexExcluded(key, /*isSeason*/ true)) { ++skippedSeasons; continue; }
            m_pgSeasons << key;
            continue;
        }

        if (plexExcluded(key, /*isSeason*/ false)) { ++skippedEpisodes; continue; }

        MediaItem item;
        if (m_pgEpisodes.size() >= vchan::kMaxServerItems) continue;
        if (plexItemToMedia(m, &item)) m_pgEpisodes.push_back(item);
    }

    if (skippedSeasons || skippedEpisodes)
        qDebug("[VirtualChannels] skipped %d season(s) and %d episode(s) switched off for this channel",
               skippedSeasons, skippedEpisodes);

    emit generationProgress(m_pgChannel, m_pgEpisodes.size(),
                            m_pgEpisodes.size() + m_pgSeasons.size() + m_pgShows.size());
    plexEnumNext();
}

static bool matchesAny(const QString &title, const QStringList &wanted) {
    if (wanted.isEmpty()) return true;
    for (const QString &w : wanted)
        if (title.contains(w, Qt::CaseInsensitive)) return true;
    return false;
}

static void queueNamedSets(const QVariant &listing, const QStringList &wanted,
                           QStringList *keys) {
    for (const QVariant &v : listing.toList()) {
        const QVariantMap m = v.toMap();
        const QString title = m.value("title").toString();
        const QString key   = m.value("ratingKey").toString();
        if (title.isEmpty() || key.isEmpty()) continue;
        for (const QString &w : wanted) {
            if (title.compare(w, Qt::CaseInsensitive) == 0) {
                if (!keys->contains(key)) keys->append(key);
                break;
            }
        }
    }
}

void VirtualChannelsBackend::onPlexCollectionsLoaded(const QVariant &collections) {
    if (m_pgStage == PlexStage::ApptCollections) {
        if (m_pgApptCursor < m_pgApptJobs.size())
            queueNamedSets(collections, m_pgApptJobs[m_pgApptCursor].collections,
                           &m_pgApptSetKeys);
        plexApptAdvance();
        return;
    }

    if (m_pgStage == PlexStage::BrowseCollections) {
        for (const QVariant &v : collections.toList()) {
            const QVariantMap m = v.toMap();
            const QString title = m.value("title").toString();
            if (title.isEmpty()) continue;
            m_browseItems.append(QVariantMap{
                {"id", title}, {"label", title},
                {"sub", countedAs(m.value("childCount").toInt(), "ITEM", "ITEMS")}});
        }
        if (!m_pgSections.isEmpty()) {
            m_pgTimer->start();
            QMetaObject::invokeMethod(m_plex, "load_collections",
                                      Q_ARG(QString, m_pgSections.takeFirst()));
            return;
        }
        m_pgStage = PlexStage::Idle;
        m_pgTimer->stop();
        const QString kind = m_browseKind; m_browseKind.clear();
        emit sourceBrowseReady(kind, m_browseItems);
        m_browseItems.clear();
        return;
    }

    if (m_pgStage != PlexStage::Collections) return;
    int matched = 0;
    for (const QVariant &v : collections.toList()) {
        const QVariantMap m = v.toMap();
        const QString key = m.value("ratingKey").toString();
        if (key.isEmpty()) continue;
        if (!matchesAny(m.value("title").toString(), m_pgCollections)) continue;
        m_pgPendingCollections << key;
        ++matched;
    }
    qDebug("[VirtualChannels] %d collection(s) matched", matched);
    plexEnumNext();
}

void VirtualChannelsBackend::onPlexPlaylistsLoaded(const QVariant &playlists) {
    if (m_pgStage == PlexStage::ApptPlaylists) {
        if (m_pgApptCursor < m_pgApptJobs.size())
            queueNamedSets(playlists, m_pgApptJobs[m_pgApptCursor].playlists,
                           &m_pgApptSetKeys);
        plexApptAdvance();
        return;
    }

    if (m_pgStage == PlexStage::BrowsePlaylists) {
        for (const QVariant &v : playlists.toList()) {
            const QVariantMap m = v.toMap();
            const QString title = m.value("title").toString();
            if (title.isEmpty()) continue;
            m_browseItems.append(QVariantMap{
                {"id", title}, {"label", title},
                {"sub", countedAs(m.value("leafCount").toInt(), "ITEM", "ITEMS")}});
        }
        if (!m_pgSections.isEmpty()) {
            m_pgTimer->start();
            QMetaObject::invokeMethod(m_plex, "load_playlists",
                                      Q_ARG(QString, m_pgSections.takeFirst()));
            return;
        }
        m_pgStage = PlexStage::Idle;
        m_pgTimer->stop();
        const QString kind = m_browseKind; m_browseKind.clear();
        emit sourceBrowseReady(kind, m_browseItems);
        m_browseItems.clear();
        return;
    }

    if (m_pgStage != PlexStage::Playlists) return;
    int matched = 0;
    for (const QVariant &v : playlists.toList()) {
        const QVariantMap m = v.toMap();
        const QString key = m.value("ratingKey").toString();
        if (key.isEmpty()) continue;
        if (!matchesAny(m.value("title").toString(), m_pgPlaylists)) continue;
        m_pgPendingPlaylists << key;
        ++matched;
    }
    qDebug("[VirtualChannels] %d playlist(s) matched", matched);
    plexEnumNext();
}

void VirtualChannelsBackend::onPlexEnumTimeout() {
    if (m_pgStage == PlexStage::Idle) return;
    if (!m_browseKind.isEmpty()) { browseFail(QStringLiteral("Plex did not respond")); return; }
    plexEnumFail(QStringLiteral("Plex stopped responding while listing episodes"));
}

void VirtualChannelsBackend::serverApptNext() {
    while (m_serverApptCursor < m_serverApptJobs.size()) {
        const PoolJob job = m_serverApptJobs[m_serverApptCursor];

        MediaServerSource::Request req;
        req.src = job.src;
        req.wants = job.wants;
        if (!job.library.isEmpty()) req.libraries << job.library;
        req.anyFilm     = job.anyFilm;
        req.titles      = job.titles;
        req.genres      = job.genres;
        req.studios     = job.studios;
        req.collections = job.collections;
        req.showIds     = job.showIds;
        req.match       = job.match;

        m_serverJob       = job;
        m_serverJobActive = true;
        if (m_server->enumerate(req)) return;
        m_serverJobActive = false;

        qWarning("[VirtualChannels] channel %d: could not ask %s for a booking's films",
                 m_genChannel, qPrintable(MediaServerSource::providerName(job.src)));
        ++m_serverApptCursor;
    }

    m_serverJobActive = false;
    m_serverApptJobs.clear();
    m_serverApptCursor = 0;
    if (!m_pgApptJobs.isEmpty() && m_plex) {
        plexApptNext();
        return;
    }
    finishLocalGeneration();
}

void VirtualChannelsBackend::onServerEnumerationFinished(const QVector<MediaItem> &items) {
    if (!m_genActive) return;

    if (m_serverJobActive) {
        appendToPool(m_serverJob, items);
        m_serverJobActive = false;
        ++m_serverApptCursor;
        serverApptNext();
        return;
    }

    m_genDef.programmes = items;
    if (!m_serverApptJobs.isEmpty()) { serverApptNext(); return; }
    if (!m_pgApptJobs.isEmpty() && m_plex) { plexApptNext(); return; }
    finishLocalGeneration();
}

void VirtualChannelsBackend::onServerEnumerationFailed(const QString &reason) {
    if (!m_genActive) return;

    if (m_serverJobActive && !(m_serverJob.apptIndex < 0
                               && m_serverJob.pool == SlotKind::Programme)) {
        qWarning("[VirtualChannels] channel %d: a pool could not be listed: %s",
                 m_genChannel, qPrintable(reason));
        m_serverJobActive = false;
        ++m_serverApptCursor;
        serverApptNext();
        return;
    }
    m_serverJobActive = false;

    const int ch = m_genChannel;
    m_genActive  = false;
    m_genChannel = -1;
    m_genDef     = ChannelDef{};
    m_serverApptJobs.clear();
    m_serverApptCursor = 0;
    generationEnded(ch, false, reason);
}

int VirtualChannelsBackend::plexApptCollect(const QVariantList &items, bool applyCriteria) {
    if (m_pgApptCursor >= m_pgApptJobs.size()) return 0;
    const PoolJob &job = m_pgApptJobs[m_pgApptCursor];

    int added = 0;
    for (const QVariant &v : items) {
        const QVariantMap m = v.toMap();
        const QString title = m.value("title").toString();
        const QString key   = m.value("ratingKey").toString();
        const qint64 dur    = qint64(m.value("duration").toLongLong());
        if (key.isEmpty() || dur <= 0) continue;

        if (m.value("type").toString() != QLatin1String("movie")) continue;

        if (applyCriteria
            && !bookingWants(job, title, m.value("genres").toStringList(),
                             m.value("studios").toStringList()))
            continue;

        if (m_pgApptSeen.contains(key)) continue;
        m_pgApptSeen.insert(key);

        MediaItem mi;
        mi.src   = SlotSource::Plex;
        mi.ref   = key;
        mi.durMs = dur;
        mi.title = title;
        mi.desc  = m.value("summary").toString();
        mi.art   = m.value("thumb").toString();
        appendToPool(job, { mi });
        ++added;
        ++m_pgApptAdded;
    }
    emit generationProgress(m_genChannel, m_pgApptAdded, m_pgApptAdded);
    return added;
}

void VirtualChannelsBackend::plexApptAdvance() {
    if (m_pgApptCursor >= m_pgApptJobs.size()) { plexApptNext(); return; }
    const PoolJob &job = m_pgApptJobs[m_pgApptCursor];
    m_pgTimer->start();

    if (m_pgApptPhase == ApptPhase::Items) {
        const bool filtersLibrary = !job.titles.isEmpty() || !job.genres.isEmpty()
                                    || !job.match.isEmpty();
        const bool takesEverything = job.anyFilm && job.titles.isEmpty()
                                     && job.genres.isEmpty() && job.match.isEmpty()
                                     && job.collections.isEmpty() && job.playlists.isEmpty();
        if (filtersLibrary || takesEverything) {
            if (!m_pgApptSections.isEmpty()) {
                m_pgStage = PlexStage::ApptItems;
                QMetaObject::invokeMethod(m_plex, "load_library_all",
                                          Q_ARG(QString, m_pgApptSections.takeFirst()));
                return;
            }
        }
        m_pgApptPhase = ApptPhase::Collections;
        m_pgApptSections = m_pgApptAllSections;
        m_pgApptSetKeys.clear();
    }

    if (m_pgApptPhase == ApptPhase::Collections) {
        if (!job.collections.isEmpty()) {
            if (!m_pgApptSetKeys.isEmpty()) {
                m_pgStage = PlexStage::ApptCollectionItems;
                QMetaObject::invokeMethod(m_plex, "load_collection_items",
                                          Q_ARG(QString, m_pgApptSetKeys.takeFirst()));
                return;
            }
            if (!m_pgApptSections.isEmpty()) {
                m_pgStage = PlexStage::ApptCollections;
                QMetaObject::invokeMethod(m_plex, "load_collections",
                                          Q_ARG(QString, m_pgApptSections.takeFirst()));
                return;
            }
        }
        m_pgApptPhase = ApptPhase::Playlists;
        m_pgApptSections = m_pgApptAllSections;
        m_pgApptSetKeys.clear();
    }

    if (m_pgApptPhase == ApptPhase::Playlists) {
        if (!job.playlists.isEmpty()) {
            if (!m_pgApptSetKeys.isEmpty()) {
                m_pgStage = PlexStage::ApptPlaylistItems;
                QMetaObject::invokeMethod(m_plex, "load_playlist_items",
                                          Q_ARG(QString, m_pgApptSetKeys.takeFirst()));
                return;
            }
            if (!m_pgApptSections.isEmpty()) {
                m_pgStage = PlexStage::ApptPlaylists;
                QMetaObject::invokeMethod(m_plex, "load_playlists",
                                          Q_ARG(QString, m_pgApptSections.takeFirst()));
                return;
            }
        }
        m_pgApptPhase = ApptPhase::Done;
    }

    m_pgTimer->stop();
    if (job.apptIndex >= 0)
        qDebug("[VirtualChannels] booking %d filled with %d film(s)",
               job.apptIndex, m_pgApptAdded);
    else
        qDebug("[VirtualChannels] %s filled with %d item(s) from Plex",
               qPrintable(slotKindToString(job.pool)), m_pgApptAdded);
    ++m_pgApptCursor;
    plexApptNext();
}

void VirtualChannelsBackend::plexApptNext() {
    if (m_pgApptCursor >= m_pgApptJobs.size()) {
        m_pgStage = PlexStage::Idle;
        if (m_pgTimer) m_pgTimer->stop();
        m_pgApptJobs.clear();
        finishLocalGeneration();
        return;
    }
    const PoolJob &job = m_pgApptJobs[m_pgApptCursor];

    if (job.wants == MediaServerSource::Request::Wants::Episodes) {
        m_pgCollections     = job.collections;
        m_pgPlaylists       = job.playlists;
        m_pgExcludeSeasons  = job.excludeSeasons;
        m_pgExcludeEpisodes = job.excludeEpisodes;
        plexEnumStart(m_genChannel, m_genDef, job.library, job.match, job.showIds,
                      job.genres, job.studios);
        return;
    }

    ensurePlexTimer();
    m_pgApptSections.clear();
    m_pgApptAllSections.clear();
    m_pgApptSetKeys.clear();
    m_pgApptSeen.clear();
    m_pgApptAdded = 0;
    m_pgApptPhase = ApptPhase::Items;
    m_pgStage = PlexStage::ApptLibraries;
    m_pgTimer->start();
    QMetaObject::invokeMethod(m_plex, "load_libraries");
}

void VirtualChannelsBackend::plexEnumFail(const QString &why) {
    const int ch = m_pgChannel;
    m_pgStage = PlexStage::Idle;
    if (m_pgTimer) m_pgTimer->stop();
    m_pgEpisodes.clear();
    m_pgShows.clear();
    m_pgSeasons.clear();
    m_pgSections.clear();
    m_pgApptJobs.clear();
    m_pgApptCursor = 0;
    m_pgApptSetKeys.clear();
    m_pgApptAllSections.clear();
    m_pgApptSeen.clear();

    // Only a generation can be failed, and only if one is running: a browse
    // timing out must not end an unrelated build.
    if (!m_genActive) {
        qWarning("[VirtualChannels] Plex enumeration failed with nothing being built: %s",
                 qPrintable(why));
        return;
    }

    m_serverApptJobs.clear();
    m_serverApptCursor = 0;
    m_serverJobActive  = false;
    m_genActive = false;
    qWarning("[VirtualChannels] channel %d Plex enumeration failed: %s", ch, qPrintable(why));
    generationEnded(ch, false, why);
}

void VirtualChannelsBackend::plexEnumFinish() {
    m_pgStage = PlexStage::Idle;

    const bool isProgrammes = m_pgApptCursor < m_pgApptJobs.size()
                              && m_pgApptJobs[m_pgApptCursor].apptIndex < 0
                              && m_pgApptJobs[m_pgApptCursor].pool == SlotKind::Programme;

    if (m_pgEpisodes.isEmpty()) {
        if (isProgrammes) { plexEnumFail(QStringLiteral("No episodes matched")); return; }
        qWarning("[VirtualChannels] channel %d: a pool drew nothing from Plex", m_genChannel);
        ++m_pgApptCursor;
        plexApptNext();
        return;
    }

    // Stable, because films carry none of these: they compare equal on every
    // one and would otherwise come out in whatever order the sort happened to
    // leave them, throwing away the running order a playlist was written in.
    std::stable_sort(m_pgEpisodes.begin(), m_pgEpisodes.end(),
                     [](const MediaItem &a, const MediaItem &b) {
                         if (a.series != b.series) return a.series < b.series;
                         if (a.seasonNo  != b.seasonNo)  return a.seasonNo  < b.seasonNo;
                         if (a.episodeNo != b.episodeNo) return a.episodeNo < b.episodeNo;
                         return a.ep < b.ep;
                     });

    if (m_pgApptCursor < m_pgApptJobs.size())
        appendToPool(m_pgApptJobs[m_pgApptCursor], m_pgEpisodes);
    m_pgEpisodes.clear();

    ++m_pgApptCursor;
    plexApptNext();
}

// ---------------------------------------------------------------------------
// Settings-driven channel builder
//
// The settings system offers toggles, pickers, a directory browser and action
// buttons — but no text entry, because everything has to be reachable from a
// remote control. A channel is therefore assembled by choosing a source and
// pressing a button; its name comes from the folder or series it was built
// from, and its number is the next one free.
// ---------------------------------------------------------------------------

QVariant VirtualChannelsBackend::settingValue(const QString &key) const {
    // CFG-01: shared policy reader (was a silent-fallback config.json read).
    const QJsonObject cfg = cfgfile::load(m_dataRoot).doc;
    const QJsonObject mod = cfg["modules"].toObject()[kModuleId].toObject();

    const QStringList parts = key.split(QLatin1Char('.'));
    QJsonValue v = mod;
    for (const QString &p : parts) {
        if (!v.isObject()) return {};
        v = v.toObject().value(p);
    }
    return v.toVariant();
}

int VirtualChannelsBackend::nextFreeChannelNumber() const {
    int highest = -1;
    QFile f(channelsFilePath());
    if (f.open(QIODevice::ReadOnly)) {
        const QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();
        for (const QJsonValue &v : root.value(QLatin1String("channels")).toArray())
            highest = qMax(highest, v.toObject().value(QLatin1String("number")).toInt(0));
    }
    highest = qMax(highest, guide_channel_number());
    if (weather_channel_enabled()) highest = qMax(highest, weather_channel_number());
    return highest + 1;
}

bool VirtualChannelsBackend::appendChannel(const QJsonObject &channel, QString *error) {
    QJsonObject root;
    QJsonArray channels;

    QFile in(channelsFilePath());
    if (in.open(QIODevice::ReadOnly)) {
        root = QJsonDocument::fromJson(in.readAll()).object();
        channels = root.value(QLatin1String("channels")).toArray();
        in.close();
    }
    channels.append(channel);
    root["channels"] = channels;

    QDir().mkpath(QFileInfo(channelsFilePath()).absolutePath());
    QSaveFile out(channelsFilePath());
    if (!out.open(QIODevice::WriteOnly)) {
        if (error) *error = QStringLiteral("Could not open channels.json for writing");
        return false;
    }
    out.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    if (!out.commit()) {
        if (error) *error = QStringLiteral("Could not save channels.json");
        return false;
    }
    return true;
}

int VirtualChannelsBackend::schedule_days() const {
    bool ok = false;
    const int d = settingValue(QStringLiteral("schedule.days")).toString().toInt(&ok);
    if (!ok) return kDefaultScheduleDays;
    return qBound(kMinScheduleDays, d, kMaxScheduleDays);
}

void VirtualChannelsBackend::get_schedule_days_options() {
    QVariantList opts;
    for (int d = kMinScheduleDays; d <= kMaxScheduleDays; ++d)
        opts.append(QVariantMap{{"id", QString::number(d)},
                                {"label", d == 1 ? QStringLiteral("1 DAY")
                                                 : QStringLiteral("%1 DAYS").arg(d)}});
    emit dynamicOptionsReady(QStringLiteral("schedule.days"), opts);
}

static QVariantList languageOptions() {
    QVariantList opts;
    for (const Language &l : languages())
        opts.append(QVariantMap{{"id", QLatin1String(l.code)}, {"label", QLatin1String(l.label)}});
    return opts;
}

void VirtualChannelsBackend::get_audio_language_options() {
    QVariantList opts{QVariantMap{{"id", "source"}, {"label", "AS SET"}}};
    opts += languageOptions();
    emit dynamicOptionsReady(QStringLiteral("audio.language"), opts);
}

void VirtualChannelsBackend::get_subtitle_language_options() {
    emit dynamicOptionsReady(QStringLiteral("subtitles.language"), languageOptions());
}

// Unset reads the same as the manifest's defaults, which the settings screen
// shows but does not write until something is chosen.
TrackPreference VirtualChannelsBackend::trackPreference() const {
    TrackPreference p;
    const QString audio = settingValue(QStringLiteral("audio.language")).toString();
    if (audio != QLatin1String("source")) p.audioLanguage = audio;
    p.subtitleMode = subtitleModeFromString(settingValue(QStringLiteral("subtitles.mode")).toString());
    p.subtitleLanguage = settingValue(QStringLiteral("subtitles.language")).toString();
    if (p.subtitleLanguage.isEmpty()) p.subtitleLanguage = QStringLiteral("eng");
    return p;
}

// ---------------------------------------------------------------------------
// Keeping the dial ahead of the clock
// ---------------------------------------------------------------------------

void VirtualChannelsBackend::bumpSweepGeneration() {
    ++m_sweepGeneration;
    if (m_topUpRunner) m_topUpRunner->cancel();
}

void VirtualChannelsBackend::top_up_schedules() {
    if (m_genActive) {
        qDebug("[VirtualChannels] top-up skipped: channel %d is already building", m_genChannel);
        return;
    }
    if (m_rebuildTotal > 0) {
        qDebug("[VirtualChannels] top-up skipped: a rebuild of every channel is running");
        return;
    }

    const qint64 target = qint64(schedule_days()) * 24LL * 3600LL * 1000LL;
    const qint64 floorMs = qMin(target, 24LL * 3600LL * 1000LL);
    const qint64 now     = nowMs();
    m_topUpQueue.clear();

    // Cancel before snapshotting: a sweep already in flight is abandoned, not
    // queued behind this one.
    bumpSweepGeneration();

    vchan::ScanRequest request;
    request.generation = m_sweepGeneration;
    request.channelsPath = channelsFilePath();
    request.pathFor = [root = m_dataRoot](int channelNumber) {
        return root + QStringLiteral("/channels/schedule/%1.json").arg(channelNumber);
    };
    request.nowMs = now;
    request.floorMs = floorMs;
    request.tunedChannel = m_tunedChannel;
    request.maxChannelsJsonBytes = vchan::kDefaultMaxChannelsJsonBytes;

    m_sweepPreCached.clear();
    for (auto it = m_cache.cbegin(); it != m_cache.cend(); ++it) {
        m_sweepPreCached.insert(it.key());
        vchan::CacheView view;
        view.mtimeMs   = it->mtimeMs;
        view.horizonEnd = it->schedule.horizonEnd();
        view.valid     = it->schedule.isValid();
        request.cache.insert(it.key(), view);
    }
    m_sweepNow    = now;
    m_sweepFloorMs = floorMs;

    m_topUpRunner->submit(request);
}

void VirtualChannelsBackend::onSweepFinished(quint64 generation) {
    if (generation != m_sweepGeneration) return;

    vchan::ScanResult result;
    if (!m_topUpRunner->takeResult(generation, &result)) return;
    if (!result.completed || m_genActive || m_rebuildTotal > 0) return;

    if (!result.error.isEmpty())
        qWarning("[VirtualChannels] top-up scan: %s", qPrintable(result.error));

    QVector<int> dry;
    for (const vchan::RowResult &row : result.rows) {
        emitScheduleWarning(row.n, row);
        if (row.loaded) {
            CachedSchedule entry;
            entry.mtimeMs  = row.mtimeMs;
            entry.error    = row.warning;
            entry.schedule = row.schedule;
            m_cache.insert(row.n, entry);
        }
        if (!m_sweepPreCached.contains(row.n)) invalidateCache(row.n);
        const qint64 reach = row.valid ? row.horizonEnd - m_sweepNow : 0;
        if (reach < m_sweepFloorMs) dry.append(row.n);
    }

    if (dry.isEmpty()) {
        qDebug("[VirtualChannels] top-up: nothing is close to running dry");
        return;
    }

    qDebug("[VirtualChannels] top-up: %lld channel(s) within a day of running dry "
           "(building %d day(s) ahead)",
           static_cast<long long>(dry.size()), schedule_days());
    m_rebuildQueue = dry;
    m_topUpQueue.clear();
    regenerate(m_rebuildQueue.takeFirst());
}

void VirtualChannelsBackend::armNightlySweep() {
    if (!m_sweepTimer) {
        m_sweepTimer = new QTimer(this);
        m_sweepTimer->setSingleShot(true);
        connect(m_sweepTimer, &QTimer::timeout, this, [this] {
            top_up_schedules();
            armNightlySweep();
        });
    }

    const QDateTime now = QDateTime::currentDateTime();
    QDateTime next(now.date(), QTime(4, 0));
    if (next <= now) next = next.addDays(1);

    const qint64 wait = now.msecsTo(next);
    m_sweepTimer->start(int(qBound<qint64>(60000, wait, 24LL * 3600 * 1000)));
    qDebug("[VirtualChannels] next schedule top-up at %s", qPrintable(next.toString(Qt::ISODate)));
}

void VirtualChannelsBackend::get_resume_options() {
    QVariantList opts;
    for (int s : {5, 10, 15, 30, 60})
        opts.append(QVariantMap{{"id", QString::number(s)},
                                {"label", QStringLiteral("%1 SECONDS").arg(s)}});
    opts.append(QVariantMap{{"id", "0"}, {"label", "NEVER"}});
    emit dynamicOptionsReady(QStringLiteral("guide.resume_seconds"), opts);
}

void VirtualChannelsBackend::onServerBrowseReady(const QString &kind, const QVariantList &items) {
    if (!m_lastServerBrowseSource.isEmpty()
        && (kind == QLatin1String("shows") || kind == QLatin1String("movies"))) {
        m_browseCache.insert(m_lastServerBrowseSource + QLatin1Char(':') + kind, items);
    }
    emit sourceBrowseReady(kind, items);
}

void VirtualChannelsBackend::onServerBrowseFailed(const QString &kind, const QString &reason) {
    emit sourceBrowseFailed(kind, reason);
}

// ---- the library index walk --------------------------------------------------
// One queued walk per configured source per side of the dial. The walks share
// the source layer (single-flight), so they queue behind each other; an answer
// that never arrives is caught by the watchdog and handed an empty batch, which
// leaves that source's rows at their last known lineup.
void VirtualChannelsBackend::seedPresenceWalks() {
    // Offered every tick, not once: backends construct asynchronously, so a
    // single seed at one moment can drop a source that would auth moments
    // later (the Pi proved it — Plex absent from the 4s seed, its device
    // handshake lands after). Sources whose walk already ran stay out.
    if (m_presenceWalkStarted.size() >= 6) return;   // all three sources, both sides
    using S = vchan::SlotSource;
    for (S src : { S::Plex, S::Jellyfin, S::Emby }) {
        const QString name = (src == S::Plex) ? QStringLiteral("Plex")
                           : (src == S::Jellyfin) ? QStringLiteral("Jellyfin")
                                                  : QStringLiteral("Emby");
        bool queued = false;
        for (const auto &job : m_presenceQueue)
            if (job.first == src) { queued = true; break; }
        if (queued) continue;
        if (m_presenceWalkStarted.contains(name + QStringLiteral("/tv"))
            && m_presenceWalkStarted.contains(name + QStringLiteral("/movies")))
            continue;   // both sides walked or dropped this launch
        if (!m_server->available(src)) continue;   // auth gate inside presence()
        const bool tvDone = m_presenceWalkStarted.contains(name + QStringLiteral("/tv"));
        const bool mvDone = m_presenceWalkStarted.contains(name + QStringLiteral("/movies"));
        if (!tvDone)
            m_presenceQueue << QPair<S, QString>{ src, QStringLiteral("tv") };
        if (!mvDone)
            m_presenceQueue << QPair<S, QString>{ src, QStringLiteral("movies") };
    }
}

void VirtualChannelsBackend::startNextPresenceWalk() {
    seedPresenceWalks();
    if (m_presenceQueue.isEmpty()) {
        m_presenceWalkActive = false;
        return;
    }
    if (m_server->busy()) {
        // The head of the queue stays put: a busy server means the SAME job
        // runs again, not the next one — popping before the busy check used to
        // drop a source's whole side (walks logged as running that never did).
        m_urlTimer->start();
        return;
    }
    const QPair<vchan::SlotSource, QString> job = m_presenceQueue.takeFirst();
    m_presenceWalkActive = true;
    const bool started = m_server->presence(job.first, QStringList(), job.second);
    if (started) {
        const QString name = (job.first == vchan::SlotSource::Plex)       ? QStringLiteral("Plex")
                           : (job.first == vchan::SlotSource::Jellyfin)   ? QStringLiteral("Jellyfin")
                                                                          : QStringLiteral("Emby");
        m_presenceWalkStarted.insert(name + QStringLiteral("/") + job.second);
        m_walkTimer->start();
        return;
    }
    // Not free to start now (auth still in flight, or another job owns the
    // source): the head job gets its own bounded budget — five tries for
    // THIS job, never a budget shared with the job behind it.
    if (m_presenceRetriedJob != job) {
        m_presenceRetriedJob = job;
        m_presenceRetries = 0;
    }
    m_presenceQueue.insert(m_presenceQueue.begin(), job);
    const QString srcName = (job.first == vchan::SlotSource::Plex)       ? QStringLiteral("Plex")
                          : (job.first == vchan::SlotSource::Jellyfin)   ? QStringLiteral("Jellyfin")
                                                                         : QStringLiteral("Emby");
    if (++m_presenceRetries > 5) {
        // Auth never landed for this source this launch (Plex waiting for a
        // PIN is the common case): the WHOLE source drops, both sides —
        // the second side burning its own fresh budget was ten seconds of
        // doomed paging requests per dark module every boot. Standing rows
        // stay standing; the next launch walks again from the top.
        m_presenceQueue.removeIf([src = job.first](const QPair<vchan::SlotSource, QString> &pending) {
            return pending.first == src;
        });
        m_presenceWalkStarted.insert(srcName + QStringLiteral("/tv"));
        m_presenceWalkStarted.insert(srcName + QStringLiteral("/movies"));
        qWarning("[VirtualChannels] presence walk skipped for %s this launch — "
                 "the source never reached auth; its rows keep the last known lineup",
                 qPrintable(srcName));
        if (!m_presenceQueue.isEmpty())
            QTimer::singleShot(5000, this, [this] { startNextPresenceWalk(); });
        return;
    }
    m_presenceWalkActive = false;
    qInfo("[VirtualChannels] presence walk retry for %s/%s — source %s left standing "
          "(the index keeps its last-known lineup)",
          qPrintable(srcName), qPrintable(job.second), qPrintable(srcName));
    QTimer::singleShot(5000, this, [this] { startNextPresenceWalk(); });
}

void VirtualChannelsBackend::onPresenceReady(const QString &provider,
                                             const QVector<vchan::LibraryRecord> &records,
                                             const QVariantList &collectionRows) {
    m_walkTimer->stop();
    if (records.isEmpty() && collectionRows.isEmpty()) {
        // Nothing in hand: the source was unreachable or its walk failed. The
        // index keeps what it had; saying so is the whole report.
        if (!provider.isEmpty())
            qWarning("[VirtualChannels] presence walk for %s brought nothing back — its rows keep the last known lineup",
                     qPrintable(provider));
        startNextPresenceWalk();
        return;
    }
    QString why;
    if (!m_libraryDb.mergeAndRebuild(records, &why) && !why.isEmpty())
        qWarning("[VirtualChannels] index rejected the walk's rows: %s", qPrintable(why));
    if (!records.isEmpty())
        qInfo("[VirtualChannels] library index rebuilt: %d rows merged for %s",
              records.size(), qPrintable(provider));
    if (!collectionRows.isEmpty()
        && !m_libraryDb.applyPresenceRows(collectionRows, &why) && !why.isEmpty())
        qWarning("[VirtualChannels] index rejected the walk's collection rows: %s", qPrintable(why));
    startNextPresenceWalk();
}

// The walk is the module's own setting: the shelves are what the add-flow
// Always walk the library shelves at launch so presence counts and metadata
// stay current without exposing a manual toggle in settings.
bool VirtualChannelsBackend::libraryWalkEnabled() const {
    return true;
}

// What the shelves can actually air, in the shape the add-flow's option rows
// want: most present first, each row carrying its count. An index that has
// never been walked reads empty and the UI keeps the catalog list — presence
// only replaces a guess once the walk has sworn it knows.
QVariantList VirtualChannelsBackend::library_presence(const QString &subjectKind,
                                                      const QString &channel,
                                                      int limit) const {
    return m_libraryDb.presence(subjectKind, channel, limit);
}

// The count behind one option row, so a dial can say what a category would
// actually fill.
int VirtualChannelsBackend::library_count_for(const QString &subjectKind,
                                              const QString &value,
                                              const QString &channel) const {
    return m_libraryDb.countFor(subjectKind, value, channel);
}

bool VirtualChannelsBackend::library_index_known() const {
    return !m_libraryDb.isEmpty();
}

void VirtualChannelsBackend::rebuild_all() {
    if (m_genActive || m_rebuildTotal > 0) {
        emit actionStatus(QStringLiteral("A rebuild is already running"));
        emit generationFinished(-1, false, QStringLiteral("A rebuild is already running"));
        return;
    }

    QFile f(channelsFilePath());
    if (!f.open(QIODevice::ReadOnly)) {
        emit actionStatus(QStringLiteral("No channels to rebuild"));
        emit generationFinished(-1, false, QStringLiteral("No channels to rebuild"));
        return;
    }
    const QJsonArray arr = QJsonDocument::fromJson(f.readAll())
                               .object().value(QLatin1String("channels")).toArray();
    if (arr.isEmpty()) {
        emit actionStatus(QStringLiteral("No channels to rebuild"));
        emit generationFinished(-1, false, QStringLiteral("No channels to rebuild"));
        return;
    }
    m_rebuildQueue.clear();
    for (const QJsonValue &v : arr) {
        const int n = v.toObject().value(QLatin1String("number")).toInt(-1);
        if (n >= 0) m_rebuildQueue.append(n);
    }
    if (m_rebuildQueue.isEmpty()) {
        emit actionStatus(QStringLiteral("No channels have a number"));
        emit generationFinished(-1, false, QStringLiteral("No channels have a number"));
        return;
    }

    m_rebuildTotal  = int(m_rebuildQueue.size());
    bumpSweepGeneration();   // a sweep finishing now must not add to this rebuild
    m_rebuildOk     = 0;
    m_rebuildFailed = 0;
    qInfo("[VirtualChannels] rebuild all: %d channels", m_rebuildTotal);

    rebuildNextOrFinish();
}

// ---------------------------------------------------------------------------
// Channel management
//
// A channel's number is its identity: its timeline lives at schedule/<n>.json.
// Renumbering therefore has to move the schedule file too, or the channel
// arrives at its new number with someone else's programming — or none.
// ---------------------------------------------------------------------------

QJsonArray VirtualChannelsBackend::readChannels() const {
    QFile f(channelsFilePath());
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(f.readAll()).object()
               .value(QLatin1String("channels")).toArray();
}

bool VirtualChannelsBackend::writeChannels(const QJsonArray &channels) {
    QJsonObject root;
    root["channels"] = channels;
    QDir().mkpath(QFileInfo(channelsFilePath()).absolutePath());
    QSaveFile out(channelsFilePath());
    if (!out.open(QIODevice::WriteOnly)) return false;
    out.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    return out.commit();
}

QVariantList VirtualChannelsBackend::list_channels() {
    QVector<QVariantMap> rows;

    for (const QJsonValue &v : readChannels()) {
        const QJsonObject o = v.toObject();
        const int n = o.value(QLatin1String("number")).toInt(-1);
        if (n < 0) continue;
        QVariantMap m;
        m["number"]      = n;
        m["name"]        = o.value(QLatin1String("name")).toString(
                               QStringLiteral("Channel %1").arg(n));
        m["source"]      = slotSourceToString(sourceOf(o));
        m["hasSchedule"] = QFileInfo::exists(scheduleFilePath(n));
        m["special"]     = QString();
        rows.push_back(m);
    }

    if (weather_channel_enabled()) {
        QVariantMap wx;
        wx["number"]      = weather_channel_number();
        wx["name"]        = QStringLiteral("Weather");
        wx["source"]      = QStringLiteral("built-in");
        wx["hasSchedule"] = true;
        wx["special"]     = QStringLiteral("weather");
        rows.push_back(wx);
    }

    std::sort(rows.begin(), rows.end(), [](const QVariantMap &a, const QVariantMap &b) {
        return a.value("number").toInt() < b.value("number").toInt();
    });

    QVariantList out;
    for (const QVariantMap &m : rows) out.append(m);
    return out;
}

bool VirtualChannelsBackend::rename_channel(int number, const QString &name) {
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty()) return false;

    QJsonArray channels = readChannels();
    bool found = false;
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != number) continue;
        o["name"] = trimmed;
        channels[i] = o;
        found = true;
        break;
    }
    if (!found) return false;
    if (!writeChannels(channels)) return false;
    qDebug("[VirtualChannels] channel %d renamed", number);
    return true;
}

bool VirtualChannelsBackend::move_channel(int number, int direction) {
    if (direction == 0) return false;

    if (m_genActive) {
        qWarning("[VirtualChannels] refused to move channel %d: channel %d is still building",
                 number, m_genChannel);
        return false;
    }

    const QVariantList dial = list_channels();
    int at = -1, sharing = 0;
    for (int i = 0; i < dial.size(); ++i)
        if (dial[i].toMap().value("number").toInt() == number) {
            if (at < 0) at = i;
            ++sharing;
        }
    if (at < 0) return false;

    // Two things on one dial position: the guide or the weather station landing
    // on the same number as a channel. Whichever is found first would be moved,
    // which is not necessarily the one the viewer is pointing at, and the swap
    // would leave the pair still sharing a number. Refuse and say so, rather
    // than move the wrong one.
    if (sharing > 1) {
        qWarning("[VirtualChannels] dial position %d is held by %d entries; "
                 "move refused until they are apart", number, sharing);
        return false;
    }

    const int other = at + (direction < 0 ? -1 : 1);
    if (other < 0 || other >= dial.size()) return false;

    const QVariantMap a = dial[at].toMap();
    const QVariantMap b = dial[other].toMap();
    const int na = a.value("number").toInt();
    const int nb = b.value("number").toInt();
    const QString sa = a.value("special").toString();
    const QString sb = b.value("special").toString();

    const QString tmp = scheduleFilePath(na) + QStringLiteral(".swap");
    QFile::remove(tmp);
    const bool aHasFile = sa.isEmpty() && QFileInfo::exists(scheduleFilePath(na));
    const bool bHasFile = sb.isEmpty() && QFileInfo::exists(scheduleFilePath(nb));

    if (aHasFile && !QFile::rename(scheduleFilePath(na), tmp)) return false;
    if (bHasFile && !QFile::rename(scheduleFilePath(nb), scheduleFilePath(na))) {
        if (aHasFile) QFile::rename(tmp, scheduleFilePath(na));
        return false;
    }
    if (aHasFile && !QFile::rename(tmp, scheduleFilePath(nb))) {
        if (bHasFile) QFile::rename(scheduleFilePath(na), scheduleFilePath(nb));
        QFile::rename(tmp, scheduleFilePath(na));
        return false;
    }

    if (!sa.isEmpty()) setSpecialNumber(sa, nb);
    if (!sb.isEmpty()) setSpecialNumber(sb, na);

    if (sa.isEmpty() || sb.isEmpty()) {
        QJsonArray channels = readChannels();
        for (int i = 0; i < channels.size(); ++i) {
            QJsonObject o = channels[i].toObject();
            const int n = o.value(QLatin1String("number")).toInt(-1);
            if (sa.isEmpty() && n == na)      o["number"] = nb;
            else if (sb.isEmpty() && n == nb) o["number"] = na;
            else continue;
            channels[i] = o;
        }
        QVector<QJsonObject> sorted;
        for (const QJsonValue &v : channels) sorted.push_back(v.toObject());
        std::sort(sorted.begin(), sorted.end(), [](const QJsonObject &x, const QJsonObject &y) {
            return x.value(QLatin1String("number")).toInt() < y.value(QLatin1String("number")).toInt();
        });
        QJsonArray reordered;
        for (const QJsonObject &o : sorted) reordered.append(o);
        if (!writeChannels(reordered)) return false;
    }

    invalidateCache(na);
    invalidateCache(nb);
    qDebug("[VirtualChannels] swapped dial positions %d and %d", na, nb);
    return true;
}

bool VirtualChannelsBackend::delete_channel(int number) {
    if (m_genActive) {
        qWarning("[VirtualChannels] refused to delete channel %d: channel %d is still building",
                 number, m_genChannel);
        return false;
    }

    QJsonArray channels = readChannels();
    QJsonArray kept;
    bool found = false;
    for (const QJsonValue &v : channels) {
        if (v.toObject().value(QLatin1String("number")).toInt(-1) == number) { found = true; continue; }
        kept.append(v);
    }
    if (!found) return false;
    if (!writeChannels(kept)) return false;

    QFile::remove(scheduleFilePath(number));
    invalidateCache(number);

    if (!renumberDial())
        qWarning("[VirtualChannels] channel %d deleted but the dial could not be renumbered", number);

    qDebug("[VirtualChannels] deleted channel %d", number);
    return true;
}

// ---------------------------------------------------------------------------
// The dial, including the built-in stops
//
// The guide and the weather station are positions on the dial rather than
// schedules, but they still have to sit somewhere in the order — and the viewer
// should be able to move them like anything else. Their numbers therefore live
// in settings rather than being fixed at 0 and 1.
// ---------------------------------------------------------------------------

int VirtualChannelsBackend::guide_channel_number() const {
    const QVariant v = settingValue(QStringLiteral("channels.guide_number"));
    bool ok = false;
    const int n = v.toString().toInt(&ok);
    return ok ? n : 0;
}

int VirtualChannelsBackend::weather_channel_number() const {
    const QVariant v = settingValue(QStringLiteral("channels.weather_number"));
    bool ok = false;
    const int n = v.toString().toInt(&ok);
    return ok ? n : 1;
}

// The dial's Manage row is a utility slot, not a broadcast: it carries the
// channel editor instead of a schedule, and sits at the end of the order
// until a viewer moves it.
int VirtualChannelsBackend::manage_channel_number() const {
    const QVariant v = settingValue(QStringLiteral("channels.manage_number"));
    bool ok = false;
    const int n = v.toString().toInt(&ok);
    return ok ? n : 99;
}

bool VirtualChannelsBackend::weather_channel_enabled() const {
    const QVariant v = settingValue(QStringLiteral("channels.weather"));
    if (!v.isValid()) return false;
    if (v.typeId() == QMetaType::QString)
        return v.toString().compare(QLatin1String("ON"), Qt::CaseInsensitive) == 0;
    return v.toBool();
}

// A built-in channel found on a number something else already has is moved
// to the lowest number nothing has. A channel made while the weather was off
// could take the weather's number, and switching the weather on then put two
// things on one number the dial could not reorder; a hand-edited file can do
// the same. Each built-in is placed against everything but itself, so mending
// one never shoves the other.
void VirtualChannelsBackend::repairSpecialNumbers() {
    QSet<int> channels;
    for (const QVariant &v : list_channels()) {
        const QVariantMap row = v.toMap();
        if (row.value(QStringLiteral("special")).toString().isEmpty())
            channels.insert(row.value(QStringLiteral("number")).toInt());
    }
    // The guide is the anchor and only a channel can push it; the weather
    // gives way to the guide as well. A weather that is off keeps its number
    // until it is switched on, when this runs again.
    const auto place = [&](const char *which, int mine, int other, bool yields) {
        if (!channels.contains(mine) && !(yields && mine == other)) return;
        int n = 0;
        while (channels.contains(n) || n == other) ++n;
        if (setSpecialNumber(QLatin1String(which), n))
            qWarning("[VirtualChannels] the %s channel shared number %d; moved to %d", which, mine, n);
        else
            qWarning("[VirtualChannels] the %s channel shares number %d and could not be moved", which, mine);
    };
    place("guide", guide_channel_number(), weather_channel_number(), false);
    if (weather_channel_enabled())
        place("weather", weather_channel_number(), guide_channel_number(), true);
}

bool VirtualChannelsBackend::setSpecialNumber(const QString &which, int number) {
    // CFG-01: shared policy reader + guarded atomic writer (was an unchecked
    // QSaveFile::commit — the fifth config.json writer implementation).
    QJsonObject cfg = cfgfile::load(m_dataRoot).doc;

    QJsonObject modules = cfg["modules"].toObject();
    QJsonObject mine    = modules[kModuleId].toObject();
    QJsonObject channels = mine["channels"].toObject();
    channels[which + "_number"] = QString::number(number);
    mine["channels"] = channels;
    modules[kModuleId] = mine;
    cfg["modules"] = modules;

    return cfgfile::save(m_dataRoot, cfg);
}

bool VirtualChannelsBackend::moveScheduleFile(int fromNumber, int toNumber) {
    if (fromNumber == toNumber) return true;
    const QString from = scheduleFilePath(fromNumber);
    if (!QFileInfo::exists(from)) return true;
    const QString to = scheduleFilePath(toNumber);
    QFile::remove(to);
    return QFile::rename(from, to);
}

bool VirtualChannelsBackend::renumberDial() {
    const QVariantList dial = list_channels();
    if (dial.isEmpty()) return true;

    bool contiguous = true;
    for (int i = 0; i < dial.size(); ++i)
        if (dial[i].toMap().value("number").toInt() != i) { contiguous = false; break; }
    if (contiguous) return true;

    struct Staged { QString tmp; int newNumber; };
    QVector<Staged> staged;
    QJsonArray channels = readChannels();

    bool ok = true;
    for (int i = 0; i < dial.size() && ok; ++i) {
        const QVariantMap row = dial[i].toMap();
        const int oldNumber = row.value("number").toInt();
        if (oldNumber == i) continue;
        if (!row.value("special").toString().isEmpty()) continue;

        const QString from = scheduleFilePath(oldNumber);
        if (!QFileInfo::exists(from)) continue;
        const QString tmp = from + QStringLiteral(".tidy");
        QFile::remove(tmp);
        if (QFile::rename(from, tmp)) staged.push_back({ tmp, i });
        else                          ok = false;
    }

    if (!ok) {
        for (const Staged &st : staged) {
            const QString back = st.tmp;
            QFile::rename(back, back.left(back.size() - 5));
        }
        qWarning("[VirtualChannels] tidy aborted: could not stage a schedule file");
        return false;
    }

    for (int i = 0; i < dial.size(); ++i) {
        const QVariantMap row = dial[i].toMap();
        const int oldNumber   = row.value("number").toInt();
        const QString special = row.value("special").toString();
        if (oldNumber == i) continue;

        if (!special.isEmpty()) {
            setSpecialNumber(special, i);
            continue;
        }
        for (int c = 0; c < channels.size(); ++c) {
            QJsonObject o = channels[c].toObject();
            if (o.value(QLatin1String("number")).toInt(-1) != oldNumber) continue;
            o["number"] = i;
            channels[c] = o;
            break;
        }
    }

    QVector<QJsonObject> sorted;
    for (const QJsonValue &v : channels) sorted.push_back(v.toObject());
    std::sort(sorted.begin(), sorted.end(), [](const QJsonObject &x, const QJsonObject &y) {
        return x.value(QLatin1String("number")).toInt() < y.value(QLatin1String("number")).toInt();
    });
    QJsonArray reordered;
    for (const QJsonObject &o : sorted) reordered.append(o);
    if (!writeChannels(reordered)) {
        for (const Staged &st : staged)
            QFile::rename(st.tmp, st.tmp.left(st.tmp.size() - 5));
        qWarning("[VirtualChannels] tidy aborted: could not write channels.json");
        return false;
    }

    for (const Staged &st : staged) {
        const QString dest = scheduleFilePath(st.newNumber);
        QFile::remove(dest);
        if (!QFile::rename(st.tmp, dest))
            qWarning("[VirtualChannels] tidy: a schedule is left at %s", qPrintable(st.tmp));
    }

    m_cache.clear();
    qDebug("[VirtualChannels] dial renumbered 0..%lld", static_cast<long long>(dial.size() - 1));
    return true;
}

// ---------------------------------------------------------------------------
// Plex browsing for the builder
//
// The builder needs to show what is in the library so the viewer can pick from
// it rather than type names. These share the serialised machine with generation
// but use their own stages, so a browse can never be mistaken for a step in a
// build — and a browse is refused outright while a build is running, because
// both would be reading the same replies with no way to tell them apart.
// ---------------------------------------------------------------------------

void VirtualChannelsBackend::browseStart(const QString &kind) {
    m_browseKind = kind;
    m_browseTally.clear();
    ensurePlexTimer();
    m_pgTimer->start();
}

// Pure keep rule for browse section enumeration: which Plex library type
// feeds which browse kind. Unit-tested in VirtualChannelsBackendTest.cpp.
bool VirtualChannelsBackend::browseKeepsLibrary(const QString &kind,
                                                const QString &sectionType)
{
    const bool showsOnly  = (kind == QStringLiteral("shows")
                             || kind == QStringLiteral("tvcollections"));
    const bool moviesOnly = kind.startsWith(QLatin1String("movie"));
    if (showsOnly)  return sectionType == QLatin1String("show");
    if (moviesOnly) return sectionType == QLatin1String("movie");
    return sectionType == QLatin1String("show")
        || sectionType == QLatin1String("movie");
}

void VirtualChannelsBackend::browseFail(const QString &reason) {
    const QString kind = m_browseKind;
    m_browseKind.clear();
    m_pgStage = PlexStage::Idle;
    if (m_pgTimer) m_pgTimer->stop();
    qWarning("[VirtualChannels] browse %s failed: %s", qPrintable(kind), qPrintable(reason));
    emit sourceBrowseFailed(kind, reason);
}

// ---------------------------------------------------------------------------
// Movie slots
// ---------------------------------------------------------------------------

QString VirtualChannelsBackend::bundled_logos_dir() const {
    const QString rel = QStringLiteral("/modules/virtual_channels/assets/logos");
    const QString appDir = QCoreApplication::applicationDirPath();
    const QStringList candidates = {
        m_appRoot.isEmpty() ? QString() : m_appRoot + rel,
        appDir + QStringLiteral("/../share/240mp") + rel,
        appDir + QStringLiteral("/../Resources") + rel,
        appDir + rel,
    };
    for (const QString &dir : candidates) {
        if (!dir.isEmpty() && QDir(dir).exists())
            return dir;
    }
    return QString();
}

QVariantList VirtualChannelsBackend::list_logos() {
    QVariantList out;
    QDir dir(logos_dir());
    if (!dir.exists())
        QDir().mkpath(logos_dir());

    static const QStringList kPatterns = { QStringLiteral("*.png"),  QStringLiteral("*.gif"),
                                           QStringLiteral("*.jpg"),  QStringLiteral("*.jpeg"),
                                           QStringLiteral("*.webp"), QStringLiteral("*.bmp") };
    QSet<QString> seen;
    auto scanDir = [&](const QDir &d, bool bundled) {
        if (!d.exists()) return;
        const QFileInfoList files = d.entryInfoList(kPatterns, QDir::Files, QDir::Name);
        for (const QFileInfo &fi : files) {
            if (!isSafeLogoName(fi.fileName())) {
                qWarning("[VirtualChannels] skipping logo '%s' — letters, digits, spaces and "
                         "._()- only", qPrintable(fi.fileName()));
                continue;
            }
            const QString key = fi.fileName().toLower();
            if (seen.contains(key)) continue;
            seen.insert(key);
            out.append(QVariantMap{
                {"name",     fi.completeBaseName()},
                {"file",     fi.fileName()},
                {"animated", fi.suffix().compare(QLatin1String("gif"), Qt::CaseInsensitive) == 0},
                {"bundled",  bundled}});
        }
    };

    scanDir(dir, false);
    const QString bundledDir = bundled_logos_dir();
    if (!bundledDir.isEmpty())
        scanDir(QDir(bundledDir), true);

    std::sort(out.begin(), out.end(), [](const QVariant &a, const QVariant &b) {
        return a.toMap().value(QStringLiteral("name")).toString()
                   .compare(b.toMap().value(QStringLiteral("name")).toString(), Qt::CaseInsensitive) < 0;
    });
    return out;
}

QString VirtualChannelsBackend::logo_path(const QString &file) const {
    if (file.trimmed().isEmpty()) return QString();
    if (!isSafeLogoName(file)) {
        qWarning("[VirtualChannels] refused logo name '%s' — letters, digits, spaces and "
                 "._()- only", qPrintable(file));
        return QString();
    }
    const QString full = logos_dir() + QLatin1Char('/') + file;
    if (QFileInfo(full).isFile()) return full;
    const QString bundledDir = bundled_logos_dir();
    if (!bundledDir.isEmpty()) {
        const QString bundled = bundledDir + QLatin1Char('/') + file;
        if (QFileInfo(bundled).isFile()) return bundled;
    }
    return QString();
}

static QString normalizeLogoSubject(const QString &raw) {
    QString s = raw.trimmed().toLower();
    s.replace(QLatin1Char('&'), QLatin1String(" and "));
    QString out;
    out.reserve(s.size());
    bool prevSpace = true;
    for (const QChar ch : s) {
        if (ch.isLetterOrNumber()) {
            out.append(ch);
            prevSpace = false;
        } else if (!prevSpace) {
            out.append(QLatin1Char(' '));
            prevSpace = true;
        }
    }
    return out.trimmed();
}

QString VirtualChannelsBackend::preset_logo_for_subject(int kind, const QString &name) const {
    if (kind != static_cast<int>(SubjectKind::Network))
        return QString();
    const QString norm = normalizeLogoSubject(name);
    if (norm.isEmpty()) return QString();

    static const QHash<QString, QString> kAliases = {
        {QStringLiteral("abc"), QStringLiteral("abc.png")},
        {QStringLiteral("american broadcasting company"), QStringLiteral("abc.png")},
        {QStringLiteral("cbs"), QStringLiteral("cbs.png")},
        {QStringLiteral("nbc"), QStringLiteral("nbc.png")},
        {QStringLiteral("fox"), QStringLiteral("fox.png")},
        {QStringLiteral("fox broadcasting"), QStringLiteral("fox.png")},
        {QStringLiteral("fox broadcasting company"), QStringLiteral("fox.png")},
        {QStringLiteral("fox television"), QStringLiteral("fox.png")},
        {QStringLiteral("fox television studios"), QStringLiteral("fox.png")},
        {QStringLiteral("the cw"), QStringLiteral("the-cw.png")},
        {QStringLiteral("cw"), QStringLiteral("the-cw.png")},
        {QStringLiteral("pbs"), QStringLiteral("pbs.png")},
        {QStringLiteral("hbo"), QStringLiteral("hbo.png")},
        {QStringLiteral("home box office"), QStringLiteral("hbo.png")},
        {QStringLiteral("showtime"), QStringLiteral("showtime.png")},
        {QStringLiteral("amc"), QStringLiteral("amc.png")},
        {QStringLiteral("amc studios"), QStringLiteral("amc.png")},
        {QStringLiteral("fx"), QStringLiteral("fx.png")},
        {QStringLiteral("fx networks"), QStringLiteral("fx.png")},
        {QStringLiteral("fx productions"), QStringLiteral("fx.png")},
        {QStringLiteral("comedy central"), QStringLiteral("comedy-central.png")},
        {QStringLiteral("cartoon network"), QStringLiteral("cartoon-network.png")},
        {QStringLiteral("cartoon network studios"), QStringLiteral("cartoon-network.png")},
        {QStringLiteral("adult swim"), QStringLiteral("adult-swim.png")},
        {QStringLiteral("williams street"), QStringLiteral("adult-swim.png")},
        {QStringLiteral("nickelodeon"), QStringLiteral("nickelodeon.png")},
        {QStringLiteral("nickelodeon productions"), QStringLiteral("nickelodeon.png")},
        {QStringLiteral("nickelodeon animation"), QStringLiteral("nickelodeon.png")},
        {QStringLiteral("nickelodeon animation studio"), QStringLiteral("nickelodeon.png")},
        {QStringLiteral("cnn"), QStringLiteral("cnn.png")},
        {QStringLiteral("espn"), QStringLiteral("espn.png")},
        {QStringLiteral("discovery"), QStringLiteral("discovery.png")},
        {QStringLiteral("discovery channel"), QStringLiteral("discovery.png")},
        {QStringLiteral("syfy"), QStringLiteral("syfy.png")},
        {QStringLiteral("sci fi"), QStringLiteral("syfy.png")},
        {QStringLiteral("bbc"), QStringLiteral("bbc.png")},
        {QStringLiteral("bbc studios"), QStringLiteral("bbc.png")},
        {QStringLiteral("bbc studios natural history unit"), QStringLiteral("bbc.png")},
        {QStringLiteral("channel 4"), QStringLiteral("channel-4.png")},
        {QStringLiteral("channel 4 television"), QStringLiteral("channel-4.png")},
        {QStringLiteral("hanna barbera"), QStringLiteral("hanna-barbera.png")},
        {QStringLiteral("hanna barbera cartoons"), QStringLiteral("hanna-barbera.png")},
        {QStringLiteral("disney"), QStringLiteral("disney.png")},
        {QStringLiteral("disney channel"), QStringLiteral("disney.png")},
        {QStringLiteral("walt disney"), QStringLiteral("disney.png")},
        {QStringLiteral("walt disney pictures"), QStringLiteral("disney.png")},
        {QStringLiteral("walt disney productions"), QStringLiteral("disney.png")},
        {QStringLiteral("walt disney animation"), QStringLiteral("disney.png")},
        {QStringLiteral("walt disney animation studios"), QStringLiteral("disney.png")},
        {QStringLiteral("walt disney feature animation"), QStringLiteral("disney.png")},
        {QStringLiteral("warner bros"), QStringLiteral("warner-bros.png")},
        {QStringLiteral("warner bros television"), QStringLiteral("warner-bros.png")},
        {QStringLiteral("warner bros pictures"), QStringLiteral("warner-bros.png")},
        {QStringLiteral("warner bros animation"), QStringLiteral("warner-bros.png")},
        {QStringLiteral("warner brothers"), QStringLiteral("warner-bros.png")},
        {QStringLiteral("paramount"), QStringLiteral("paramount.png")},
        {QStringLiteral("paramount television"), QStringLiteral("paramount.png")},
        {QStringLiteral("paramount pictures"), QStringLiteral("paramount.png")},
        {QStringLiteral("universal"), QStringLiteral("universal.png")},
        {QStringLiteral("universal television"), QStringLiteral("universal.png")},
        {QStringLiteral("universal pictures"), QStringLiteral("universal.png")},
        {QStringLiteral("20th century fox"), QStringLiteral("20th-century-fox.png")},
        {QStringLiteral("20th century fox television"), QStringLiteral("20th-century-fox.png")},
        {QStringLiteral("20th century studios"), QStringLiteral("20th-century-fox.png")},
        {QStringLiteral("twentieth century fox"), QStringLiteral("20th-century-fox.png")},
        {QStringLiteral("columbia"), QStringLiteral("columbia.png")},
        {QStringLiteral("columbia pictures"), QStringLiteral("columbia.png")},
        {QStringLiteral("sony pictures"), QStringLiteral("columbia.png")},
        {QStringLiteral("sony pictures television"), QStringLiteral("columbia.png")},
        {QStringLiteral("marvel"), QStringLiteral("marvel.png")},
        {QStringLiteral("marvel studios"), QStringLiteral("marvel.png")},
        {QStringLiteral("marvel entertainment"), QStringLiteral("marvel.png")},
        {QStringLiteral("pixar"), QStringLiteral("pixar.png")},
        {QStringLiteral("pixar animation studios"), QStringLiteral("pixar.png")},
        {QStringLiteral("lucasfilm"), QStringLiteral("lucasfilm.png")},
        {QStringLiteral("lucasfilm ltd"), QStringLiteral("lucasfilm.png")},
        {QStringLiteral("dreamworks"), QStringLiteral("dreamworks.png")},
        {QStringLiteral("dreamworks animation"), QStringLiteral("dreamworks.png")},
        {QStringLiteral("dreamworks pictures"), QStringLiteral("dreamworks.png")},
        {QStringLiteral("dreamworks skg"), QStringLiteral("dreamworks.png")},
        {QStringLiteral("mgm"), QStringLiteral("mgm.png")},
        {QStringLiteral("metro goldwyn mayer"), QStringLiteral("mgm.png")},
        {QStringLiteral("new line cinema"), QStringLiteral("new-line-cinema.png")},
        {QStringLiteral("new line"), QStringLiteral("new-line-cinema.png")},
        {QStringLiteral("studio ghibli"), QStringLiteral("studio-ghibli.png")},
        {QStringLiteral("ghibli"), QStringLiteral("studio-ghibli.png")},
        {QStringLiteral("toho"), QStringLiteral("toho.png")},
        {QStringLiteral("lionsgate"), QStringLiteral("lionsgate.png")},
        {QStringLiteral("lionsgate films"), QStringLiteral("lionsgate.png")},
        {QStringLiteral("lions gate"), QStringLiteral("lionsgate.png")},
        {QStringLiteral("miramax"), QStringLiteral("miramax.png")},
        {QStringLiteral("miramax films"), QStringLiteral("miramax.png")},
        {QStringLiteral("a24"), QStringLiteral("a24.png")},
    };

    QString candidate = kAliases.value(norm);
    if (candidate.isEmpty()) {
        QString slug = norm;
        slug.replace(QLatin1Char(' '), QLatin1Char('-'));
        candidate = slug + QStringLiteral(".png");
    }
    return logo_path(candidate).isEmpty() ? QString() : candidate;
}

// ---------------------------------------------------------------------------
// Interstitials
// ---------------------------------------------------------------------------

QVariantList VirtualChannelsBackend::channel_interstitials(int channelNumber) {
    const QJsonObject o = QJsonObject::fromVariantMap(channelObject(channelNumber));
    QVariantList out;
    for (const QString &kind : kInterstitialKinds) {
        QStringList folders;
        int fromServer = 0;
        // Both shapes: the bare strings older channel files hold, and the entry
        // objects every pool is written as now.
        for (const QJsonValue &v : o.value(kind).toArray()) {
            if (v.isString()) { folders << v.toString(); continue; }
            if (!v.isObject()) continue;
            const QJsonObject e = v.toObject();
            const QString folder = e.value(QLatin1String("folder")).toString();
            if (!folder.isEmpty()) folders << folder;
            else if (!e.value(QLatin1String("name")).toString().isEmpty()) ++fromServer;
        }

        int count = 0;
        for (const QString &f : std::as_const(folders)) count += mediaFilesUnder(f).size();

        out.append(QVariantMap{{"kind", kind}, {"folders", folders},
                               {"count", count},
                               // A server's clips are not on disk to be counted,
                               // so they are reported as sources instead of
                               // vanishing from the total. Reported on their own
                               // as well, because a folder that holds nothing is
                               // a counted nothing, and saying "a source" of it
                               // reads as content that is not there.
                               {"server", fromServer},
                               {"sources", folders.size() + fromServer}});
    }
    return out;
}

QString VirtualChannelsBackend::relativeMediaFolder(const QString &folder,
                                                    QString *why) const {
    const auto fail = [&](const QString &reason) {
        if (why) *why = reason;
        return QString();
    };
    if (why) why->clear();

    const QString wanted = folder.trimmed();
    if (wanted.isEmpty()) return fail(QStringLiteral("No folder given"));

    const QString absRoot = QFileInfo(m_mediaRoot).canonicalFilePath();
    if (absRoot.isEmpty())
        return fail(QStringLiteral("The media folder is not set or does not exist"));

    const QString canon = QFileInfo(QDir(absRoot).filePath(wanted)).canonicalFilePath();
    if (canon.isEmpty() || !isWithinRoot(canon, absRoot))
        return fail(QStringLiteral("Folder must be inside the media directory"));
    if (!QFileInfo(canon).isDir())
        return fail(QStringLiteral("That is a file, not a folder"));

    return (canon == absRoot) ? QStringLiteral(".")
                              : QDir(absRoot).relativeFilePath(canon);
}

int VirtualChannelsBackend::create_channel(const QString &name) {
    const QString wanted = name.trimmed();
    if (wanted.isEmpty()) {
        qWarning("[VirtualChannels] refused to create a channel with no name");
        return -1;
    }

    const int number = nextFreeChannelNumber();
    QFile::remove(scheduleFilePath(number));

    QJsonObject ch;
    ch["number"]        = number;
    ch["name"]          = wanted;
    ch["seed"]          = number;
    ch["order"]         = QStringLiteral("broadcast");
    ch["ads_per_break"] = 0;

    const QString absRoot = QFileInfo(m_mediaRoot).canonicalFilePath();
    if (!absRoot.isEmpty()) {
        const QVector<QPair<const char *, const char *>> conventional = {
            { "commercials", "interstitials/commercial" },
            { "bumps",       "interstitials/bump" },
            { "intros",      "interstitials/intro" },
            { "outros",      "interstitials/outro" },
        };
        for (const auto &c : conventional)
            if (QFileInfo::exists(absRoot + QLatin1Char('/') + QLatin1String(c.second)))
                ch[QLatin1String(c.first)] = QJsonArray{ QLatin1String(c.second) };
    }

    QString err;
    if (!appendChannel(ch, &err)) {
        qWarning("[VirtualChannels] could not create channel: %s", qPrintable(err));
        return -1;
    }
    qDebug("[VirtualChannels] created channel %d \"%s\"", number, qPrintable(wanted));
    return number;
}

// A subject list from TheTVDB becomes the [{id, label}] shape the QML picker
// expects: id is the stable TheTVDB id, label is what the viewer reads.
static QVariantList subjectsToOptions(const QVector<Subject> &subjects) {
    QVariantList out;
    out.reserve(subjects.size());
    for (const Subject &s : subjects)
        out.append(QVariantMap{{"id", s.id}, {"label", s.name}});
    return out;
}

// The TVDB resolver is built lazily: it needs the stored apikey, which may not
// exist yet. Returns nullptr (caller reports "apikey not set") rather than a
// resolver that could never fetch.
TVDBNetworkResolver *VirtualChannelsBackend::resolver() {
    if (m_resolver) return m_resolver;
    vchan::TVDBAuth auth(vchan::TVDBAuth::defaultPath(m_dataRoot));
    const QString key = auth.apikey();
    if (key.isEmpty()) return nullptr;
    m_resolver = new vchan::TVDBNetworkResolver(key);
    // Persist lookups across boots (the "database of relevant results"): a
    // seed must never re-pay TheTVDB for titles a previous session resolved.
    m_resolver->loadCache(m_dataRoot + QStringLiteral("/tvdb-network-cache.json"));
    // The presence index answers an even bigger share: a show the shelves
    // already named a network for never pays TheTVDB at all, cold or warm.
    m_resolver->useIndex(&m_libraryDb);
    return m_resolver;
}

void VirtualChannelsBackend::load_catalog(const QString &kind) {
    // The shelves answer first when a walk has run. Presence is not a guess
    // wrapped in the old path — it replaces a list the catalog cannot prove,
    // and the count per row is what lets a dial prefer a rich category.
    // A fresh app (never walked) and a viewer who turned the walk off keep
    // the catalog path below, byte for byte.
    // Collections and studios were always the library's own answer; the walk
    // makes that answer cheap (no browse at all) and adds the counts.
    if (libraryWalkEnabled() && !m_libraryDb.isEmpty()) {
        // A network preset still needs TheTVDB's id to seed the channel, so
        // the network kind joins presence onto the one listing it pays — what
        // it stops paying is a search per title at seed time, and the
        // resolver's index join does that per show instead.
        const bool networkKind = (kind == QLatin1String("network"));
        const bool genreKind = (kind == QLatin1String("genre")
                                || kind == QLatin1String("moviegenres"));
        const bool collectionKind = (kind == QLatin1String("moviecollections")
                                     || kind == QLatin1String("tvcollections"));
        const bool studioKind = (kind == QLatin1String("studio")
                                 || kind == QLatin1String("tvstudios"));
        if (networkKind || genreKind || collectionKind || studioKind) {
            const QString subjectKind = networkKind ? QStringLiteral("network")
                                  : (studioKind ? QStringLiteral("studio")
                                                : (collectionKind ? QStringLiteral("collection")
                                                                  : QStringLiteral("genre")));
            const QString chan = (kind == QLatin1String("genre")
                                  || kind == QLatin1String("network")
                                  || kind == QLatin1String("tvstudios")
                                  || kind == QLatin1String("tvcollections"))
                                     ? QStringLiteral("tv") : QStringLiteral("movies");
            QVariantList rows = m_libraryDb.presence(subjectKind, chan, 60);
            if (networkKind && !rows.isEmpty()) {
                TVDBNetworkResolver *res = resolver();
                if (res) {
                    const QVector<Subject> listing = res->listNetworks();
                    res->noteNetworkCatalog(listing);
                    QHash<QString, QString> ids;
                    for (const Subject &s : listing) ids.insert(s.name.toLower(), s.id);
                    QVariantList joined;
                    for (const QVariant &row : rows) {
                        QVariantMap m = row.toMap();
                        const QString id = ids.value(
                            m.value(QStringLiteral("id")).toString().toLower());
                        if (id.isEmpty()) continue;  // the shelves name it, TheTVDB cannot seed it
                        m.insert(QStringLiteral("id"), id);
                        joined.append(m);
                    }
                    if (!joined.isEmpty()) {
                        emit catalogReady(kind, joined);
                        return;
                    }
                }
            } else if (!rows.isEmpty()) {
                emit catalogReady(kind, rows);
                return;
            }
        }
    }

    // Collections have no TheTVDB list endpoint; they come from the connected
    // media server. Kick off the existing browse and let onCatalogBrowseReady
    // deliver the result once it lands.
    if (kind == QStringLiteral("collection")
        || kind == QStringLiteral("tvcollections")
        || kind == QStringLiteral("moviecollections")) {
        if (!m_plex)      { emit catalogFailed(kind, "No media server connected"); return; }
        if (browse_busy()){ emit catalogFailed(kind, "Media server is busy"); return; }
        m_catalogPending = kind;
        // "collection" stays the legacy union; the preset flows ask for the
        // type-specific kinds and those walk only that library type.
        browse_plex_collections(kind == QLatin1String("collection")
                                    ? QStringLiteral("collections") : kind);
        return;
    }

    // Studios have no list endpoint anywhere — TheTVDB's company list is a
    // different name space. The library IS the answer: browse the films and
    // tally the studios they carry, Plex first, then the other servers.
    if (kind == QLatin1String("studio") || kind == QLatin1String("tvstudios")) {
        if (!m_plex && !m_jellyfin && !m_emby) {
            emit catalogFailed(kind, "No media server connected"); return;
        }
        if (kind == QLatin1String("tvstudios")) {
            emit catalogFailed(kind, "Library index is still building — try again in a moment");
            return;
        }
        if (browse_busy()){ emit catalogFailed(kind, "Media server is busy"); return; }
        m_catalogPending = kind;
        if (m_plex)           browse_plex_movies(QStringLiteral("moviestudios"));
        else if (m_jellyfin)  m_server->browse(SlotSource::Jellyfin, QStringLiteral("moviestudios"), QString());
        else                  m_server->browse(SlotSource::Emby, QStringLiteral("moviestudios"), QString());
        return;
    }

    TVDBNetworkResolver *res = resolver();
    if (!res) { emit catalogFailed(kind, "TheTVDB apikey is not set"); return; }

    QVector<Subject> subjects;
    if (kind == QStringLiteral("genre") || kind == QLatin1String("moviegenres"))
        subjects = res->listGenres();
    else if (kind == QStringLiteral("network")) {
        subjects = res->listNetworks();
        // The network listing is the only place a network's name meets its
        // id. Handing it to the resolver makes the join free for every
        // later network question, including the ones behind the walks.
        res->noteNetworkCatalog(subjects);
    }
    else { emit catalogFailed(kind, "Unknown recipe"); return; }

    emit catalogReady(kind, subjectsToOptions(subjects));
}

void VirtualChannelsBackend::onCatalogBrowseReady(const QString &, const QVariantList &items) {
    if (m_catalogPending.isEmpty()) return;
    qInfo("[VirtualChannels] catalog browse ready: %d subjects for '%s' from the connected library",
          items.size(), qPrintable(m_catalogPending));
    emit catalogReady(m_catalogPending, items);
    m_catalogPending.clear();
}

void VirtualChannelsBackend::onCatalogBrowseFailed(const QString &, const QString &reason) {
    if (m_catalogPending.isEmpty()) return;
    emit catalogFailed(m_catalogPending, reason);
    m_catalogPending.clear();
}

int VirtualChannelsBackend::create_preset_channel(int kind, const QString &id,
                                                  const QString &name,
                                                  const QString &wants) {
    // The identity is auto-derived from the subject: a "by network" preset for
    // AMC becomes the "AMC" channel, a "by genre" preset for Action becomes
    // "Action". There is nothing for the viewer to name.
    QString wanted = name.trimmed();
    if (wanted.isEmpty())
        wanted = QStringLiteral("Channel %1").arg(nextFreeChannelNumber());

    const int number = nextFreeChannelNumber();
    QFile::remove(scheduleFilePath(number));

    QJsonObject ch;
    ch["number"]        = number;
    ch["name"]          = wanted;
    ch["seed"]          = number;
    // Multi-show preset channels interleave series so each show gets a turn;
    // broadcast order would let the single oldest show monopolize the horizon.
    ch["order"]         = QStringLiteral("interleaved");
    ch["ads_per_break"] = 0;
    // The viewer's preset flow asks TV or movies, and the channel is built as
    // one from the start: the recipe's content is looked for among shows or
    // among films accordingly.
    if (wants.trimmed().toLower() == QLatin1String("movies"))
        ch["kind"] = QStringLiteral("movies");
    // The recipe, so the channel is recognisably a preset and "Seed from
    // recipe" can rebuild it from the subject (kind/id/name).
    // kind is a JSON NUMBER. It used to be QString::number(kind): QJsonValue
    // ::toInt() on a JSON STRING returns 0, so every Network (kind "1") and
    // Collection (kind "2") preset read back as Genre on the next reload
    // — the identity filter never ran, a bogus genres block rode into the
    // server blocks, and ABC harvested all 21,615 items into 259 picks.
    // Read it back with presetKindOf(), which also accepts legacy strings.
    ch["preset"] = QJsonObject{{"kind", kind},
                               {"id", id},
                               {"name", name}};

    // A preset selects its own content at creation time, so the channel airs the
    // moment it is built instead of dropping the viewer on an empty source screen.
    // The tuner reads these back at tune time (buildPoolJobs):
    //   Collection -> browse the Plex collection on demand (instant, any size).
    //   Genre      -> let the media server filter by that genre.
    //   Studio     -> let the media server filter films by studio; every server
    //                 carries the string (Plex Studio, Jellyfin Studios, Emby
    //                 Studio), so this is a server-side filter like genre.
    // TV networks have no server-side filter, so their shows are resolved later
    // by a TheTVDB-backed generator (needs the stored apikey); the recipe is
    // recorded under `preset` above for that generator to rebuild from.
    const bool studioPreset = (kind == static_cast<int>(SubjectKind::Network));
    if (kind == static_cast<int>(SubjectKind::Collection)
     || kind == static_cast<int>(SubjectKind::Genre)
     || studioPreset) {
        const QString field
            = kind == static_cast<int>(SubjectKind::Collection)
                ? QStringLiteral("collections")
                : studioPreset ? QStringLiteral("studios")
                               : QStringLiteral("genres");
        SlotSource defaultSrc = SlotSource::Plex;
        if (!sourceSignedIn(m_plex)) {
            if      (sourceSignedIn(m_jellyfin)) defaultSrc = SlotSource::Jellyfin;
            else if (sourceSignedIn(m_emby))     defaultSrc = SlotSource::Emby;
        }
        const QString srcName = slotSourceToString(defaultSrc);
        QJsonObject block = ch.value(srcName).toObject();
        QJsonArray items;
        items.append(wanted);
        block[field] = items;
        ch[srcName] = block;
        ch["source"] = srcName;
    }

    const QString absRoot = QFileInfo(m_mediaRoot).canonicalFilePath();
    if (!absRoot.isEmpty()) {
        const QVector<QPair<const char *, const char *>> conventional = {
            { "commercials", "interstitials/commercial" },
            { "bumps",       "interstitials/bump" },
            { "intros",      "interstitials/intro" },
            { "outros",      "interstitials/outro" },
        };
        for (const auto &c : conventional)
            if (QFileInfo::exists(absRoot + QLatin1Char('/') + QLatin1String(c.second)))
                ch[QLatin1String(c.first)] = QJsonArray{ QLatin1String(c.second) };
    }

    const QString autoLogo = preset_logo_for_subject(kind, wanted);
    if (!autoLogo.isEmpty())
        ch["logo"] = autoLogo;

    QString err;
    if (!appendChannel(ch, &err)) {
        qWarning("[VirtualChannels] could not create preset channel: %s", qPrintable(err));
        return -1;
    }
    qDebug("[VirtualChannels] created preset channel %d \"%s\" (kind=%d id=%s)",
           number, qPrintable(wanted), kind, qPrintable(id));
    return number;
}

// Every failed seed answer, whether it came from an early refusal, a server
// timeout, or a recipe that found nothing, takes this road. The add-preset
// view normally deletes the channel on failure; when the viewer left during
// the seed that view is already destroyed, so the backend does it here.
void VirtualChannelsBackend::reportSeedFailure(int channelNumber,
                                               const QString &message) {
    const bool discard = m_seedDiscardOnEmpty;
    m_seedDiscardOnEmpty = false;
    emit presetSeeded(channelNumber, false, message);
    if (discard) delete_channel(channelNumber);
}

void VirtualChannelsBackend::cancel_preset_seed(int channelNumber) {
    if (m_seedActive && m_genChannel == channelNumber) {
        m_seedDiscardOnEmpty = true;
        return;
    }
    // The answer may already have landed on its way here. Only remove a
    // channel that is still the empty shell the add flow created.
    const QJsonObject o = QJsonObject::fromVariantMap(channelObject(channelNumber));
    const bool hasPicks = !o.value(QLatin1String("programmes")).toArray().isEmpty();
    const bool hasSchedule = QFileInfo::exists(scheduleFilePath(channelNumber));
    if (!hasPicks && !hasSchedule) delete_channel(channelNumber);
}

// The seed pass: the recipe's content becomes the channel's picks, so the
// builder opens with everything already ticked and the viewer's work is
// removing what they don't want. It rides the generation machinery — same
// enumeration, same busy state, same timeouts — with the recipe written into
// EVERY connected source's block, so each server is asked and the union deduped
// by title is what lands. The channel's own entries are set aside for the run
// (a channel with entries would be read through the entry-pool path, which
// ignores the recipe fields) and put back once the picks are in.
void VirtualChannelsBackend::seed_preset_channel(int channelNumber) {
    const QVariantMap raw = channelObject(channelNumber);
    if (raw.isEmpty()) {
        reportSeedFailure(channelNumber, QStringLiteral("No such channel"));
        return;
    }
    const QJsonObject o = QJsonObject::fromVariantMap(raw);
    const QJsonObject preset = o.value(QLatin1String("preset")).toObject();
    if (preset.isEmpty()) {
        reportSeedFailure(channelNumber, QStringLiteral("This channel has no recipe"));
        return;
    }
    if (m_genActive) {
        reportSeedFailure(channelNumber, QStringLiteral("Another channel is building"));
        return;
    }

    m_seedActive = true;
    // kind read via presetKindOf: channels written before the number fix
    // carry it as the string "1"; the recipe key must match those entries'
    // stored "1:5" or re-seeding a legacy channel would orphan its own
    // picks instead of replacing them.
    m_seedRecipeKey = QString::number(presetKindOf(preset)) + QLatin1Char(':')
                    + preset.value(QLatin1String("id")).toString();
    m_seedPriorProgrammes = o.value(QLatin1String("programmes")).toArray();

    const QString subject = preset.value(QLatin1String("name")).toString().trimmed();
    const int presetKind = presetKindOf(preset);
    // Both TV and movie "by studio" presets (SubjectKind::Network = 1) filter
    // server-side by studios across Plex, Jellyfin, and Emby — no TheTVDB needed.
    const QString field = presetKind == int(SubjectKind::Collection)
                              ? QStringLiteral("collections")
                              : (presetKind == int(SubjectKind::Network)
                                     ? QStringLiteral("studios")
                                     : QStringLiteral("genres"));

    QJsonArray channels = readChannels();
    bool found = false;
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject c = channels[i].toObject();
        if (c.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;
        c.remove(QLatin1String("programmes"));
        for (const SlotSource src : { SlotSource::Plex, SlotSource::Jellyfin, SlotSource::Emby }) {
            if (!(src == SlotSource::Plex ? bool(m_plex)
                              : (m_server && m_server->available(src))))
                continue;
            QJsonObject block = c.value(sourceBlockName(src)).toObject();
            block[field] = QJsonArray{ subject };
            c.insert(sourceBlockName(src), block);
        }
        channels[i] = c;
        found = true;
        break;
    }
    if (!found) {
        m_seedActive = false;
        reportSeedFailure(channelNumber, QStringLiteral("Could not start the seed"));
        return;
    }
    if (!writeChannels(channels)) {
        m_seedActive = false;
        reportSeedFailure(channelNumber, QStringLiteral("Could not start the seed"));
        return;
    }

    regenerate(channelNumber);
}

void VirtualChannelsBackend::finishSeeding() {
    const int channelNumber = m_genChannel;
    const QString recipeKey = m_seedRecipeKey;
    m_seedActive = false;
    m_genActive = false;
    m_genChannel = -1;
    if (m_genTimer) m_genTimer->stop();
    m_genQueue.clear();

    const QVariantMap raw = channelObject(channelNumber);
    const QJsonObject o = raw.isEmpty() ? QJsonObject()
                                         : QJsonObject::fromVariantMap(raw);
    const QJsonObject preset = o.value(QLatin1String("preset")).toObject();
    const bool movies = isMovieChannel(o);

    QJsonArray picks;
    QSet<QString> seen;
    int harvestTried = 0;
    for (const MediaItem &m : std::as_const(m_genDef.programmes)) {
        const QString name = movies ? m.title : (m.series.isEmpty() ? m.title : m.series);
        if (name.trimmed().isEmpty()) continue;
        ++harvestTried;
        const QString key = name.trimmed().toLower();
        if (seen.contains(key)) continue;
        seen.insert(key);
        QJsonObject e;
        e["name"]  = name.trimmed();
        e["kind"]  = movies ? QStringLiteral("movie") : QStringLiteral("series");
        e["src"]   = slotSourceToString(m.src);
        e["preset"] = recipeKey;
        picks.append(e);
    }
    qInfo("[VirtualChannels] seed harvest: %d tried, %lld unique picks",
          harvestTried, static_cast<long long>(seen.size()));

    QJsonArray channels = readChannels();
    bool found = false;
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject c = channels[i].toObject();
        if (c.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;
        // The recipe's block fields go out whether or not anything landed: a
        // preset channel's shows are the entries, so the recipe never decides
        // what airs on its own.
        for (const SlotSource src : { SlotSource::Plex, SlotSource::Jellyfin, SlotSource::Emby }) {
            const QString block = sourceBlockName(src);
            if (!c.contains(block)) continue;
            QJsonObject cfg = c.value(block).toObject();
            cfg.remove(QStringLiteral("genres"));
            cfg.remove(QStringLiteral("studios"));
            cfg.remove(QStringLiteral("collections"));
            if (cfg.isEmpty()) c.remove(block);
            else               c.insert(block, cfg);
        }
        // Put the viewer's own entries back, keeping the ones that still match
        // what the recipe resolves (their ids and bumpers survive), retiring
        // this recipe's previous picks, and honouring what the viewer switched
        // off by leaving it out of the new picks once they have removed it.
        QJsonArray kept;
        QSet<QString> onNames;
        QJsonObject presetNow = preset;
        QStringList off;
        for (const QJsonValue &v : presetNow.value(QLatin1String("off")).toArray())
            if (v.isString()) off << v.toString();
        for (const QJsonValue &v : std::as_const(m_seedPriorProgrammes)) {
            if (!v.isObject()) { kept.append(v); continue; }
            const QJsonObject e = v.toObject();
            const bool mine = e.value(QLatin1String("preset")).toString() == recipeKey;
            if (mine) continue;                    // replaced by this run's picks
            kept.append(e);
            if (!e.value(QLatin1String("name")).toString().isEmpty())
                onNames.insert(e.value(QLatin1String("name")).toString().toLower());
        }
        // NO untick-inference pass here. The old one (hadPicks) scanned THIS
        // recipe's prior picks — which the loop above just removed, so every
        // one of them looked "un-ticked" — and pushed the whole pick set into
        // off. Any re-seed of a preset channel therefore zeroed it: Horror
        // seeded 61, the edit-session re-seed landed 0. The UI remembers
        // un-ticks authoritatively in preset.off (read above: toggle
        // remembers, re-tick forgets); honour that alone.
        QJsonArray out = kept;
        int added = 0;
        for (const QJsonValue &v : std::as_const(picks)) {
            const QJsonObject e = v.toObject();
            const QString n = e.value(QLatin1String("name")).toString();
            if (onNames.contains(n.toLower())) continue;      // viewer has it already
            if (off.contains(n.toLower())) continue;          // viewer switched it off
            out.append(e);
            ++added;
        }
        if (out.isEmpty()) c.remove(QLatin1String("programmes"));
        else               c.insert(QLatin1String("programmes"), out);
        // If the channel's default source produced no picks (e.g. only
        // Jellyfin or Emby is connected), point source at the first pick's
        // server so ChannelSources shows those picks immediately.
        if (!out.isEmpty()) {
            const QString curSrc = c.value(QLatin1String("source")).toString();
            bool hasCur = false;
            QString firstPickSrc;
            for (const QJsonValue &v : out) {
                const QString ps = v.toObject().value(QLatin1String("src")).toString();
                if (firstPickSrc.isEmpty() && !ps.isEmpty()) firstPickSrc = ps;
                if (ps == curSrc) { hasCur = true; break; }
            }
            if (!hasCur && !firstPickSrc.isEmpty())
                c[QLatin1String("source")] = firstPickSrc;
        }
        if (off.isEmpty()) presetNow.remove(QLatin1String("off"));
        else               presetNow.insert(QLatin1String("off"), QJsonArray::fromStringList(off));
        if (presetNow.isEmpty()) c.remove(QLatin1String("preset"));
        else                     c.insert(QLatin1String("preset"), presetNow);
        channels[i] = c;
        found = true;

        const int total = int(onNames.size()) + added;
        qInfo("[VirtualChannels] channel %d seeded from its recipe: %d pick(s) on the dial",
              channelNumber, total);
        if (!writeChannels(channels)) {
            reportSeedFailure(channelNumber, QStringLiteral("Could not save the picks"));
            return;
        }
        if (total > 0) {
            m_seedDiscardOnEmpty = false;
            emit presetSeeded(channelNumber, true,
                              QStringLiteral("%1 %2")
                                  .arg(total)
                                  .arg(movies ? (total == 1 ? "film" : "films")
                                              : (total == 1 ? "show" : "shows")));
        } else {
            reportSeedFailure(channelNumber,
                              QStringLiteral("Nothing on your library for this recipe"));
        }
        break;
    }
    if (!found) reportSeedFailure(channelNumber, QStringLiteral("Could not save the picks"));
}

QVariantList VirtualChannelsBackend::media_folders(int maxDepth) {
    QVariantList out;
    const QString absRoot = QFileInfo(m_mediaRoot).canonicalFilePath();
    if (absRoot.isEmpty()) return out;

    const int depth = qBound(1, maxDepth, 4);

    QDirIterator it(absRoot, QDir::Dirs | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    QStringList rels;
    while (it.hasNext() && rels.size() < kMaxFolderChoices) {
        const QString rel = QDir(absRoot).relativeFilePath(it.next());
        if (rel.isEmpty() || rel.startsWith(QLatin1String(".."))) continue;
        if (rel.count(QLatin1Char('/')) + 1 > depth) continue;
        rels << rel;
    }
    rels.sort();

    for (const QString &rel : std::as_const(rels)) {
        out.append(QVariantMap{{"path", rel},
                               {"depth", rel.count(QLatin1Char('/'))},
                               {"name", rel.section(QLatin1Char('/'), -1)},
                               {"count", mediaFilesUnder(rel).size()}});
    }
    return out;
}

QVariantMap VirtualChannelsBackend::channel_timing(int channelNumber) {
    const QJsonObject o = QJsonObject::fromVariantMap(channelObject(channelNumber));
    const int grid = o.value(QLatin1String("grid_minutes")).toInt(0);
    return QVariantMap{
        {"gridMinutes", (grid >= kMinGridMinutes && grid <= kMaxGridMinutes) ? grid : 0},
        {"adsPerBreak", o.value(QLatin1String("ads_per_break")).toInt(0)},
        {"order",       orderingToString(orderingFromString(
                            o.value(QLatin1String("order")).toString()))}};
}

// One writer for both of the movie channel's switches: each takes a small set
// of words and refuses anything else rather than writing a value the generator
// would have to guess at later.
static bool writeChannelWord(QJsonArray &channels, int channelNumber,
                             const char *field, const QString &value,
                             const QStringList &allowed) {
    const QString clean = value.trimmed().toLower();
    if (!allowed.contains(clean)) return false;
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;
        o[QLatin1String(field)] = clean;
        channels[i] = o;
        return true;
    }
    return false;
}

bool VirtualChannelsBackend::set_channel_kind(int channelNumber, const QString &kind) {
    QJsonArray channels = readChannels();
    if (!writeChannelWord(channels, channelNumber, "kind", kind,
                          { QStringLiteral("tv"), QStringLiteral("movies") })) {
        qWarning("[VirtualChannels] refused channel kind '%s'", qPrintable(kind));
        return false;
    }
    return writeChannels(channels);
}

bool VirtualChannelsBackend::set_channel_films_from(int channelNumber, const QString &from) {
    QJsonArray channels = readChannels();
    if (!writeChannelWord(channels, channelNumber, "films_from", from,
                          { QStringLiteral("playlist"), QStringLiteral("selection") })) {
        qWarning("[VirtualChannels] refused films-from '%s'", qPrintable(from));
        return false;
    }
    return writeChannels(channels);
}

bool VirtualChannelsBackend::set_channel_order(int channelNumber, const QString &order) {
    const QString clean = orderingToString(orderingFromString(order));
    if (clean.compare(order.trimmed(), Qt::CaseInsensitive) != 0) {
        qWarning("[VirtualChannels] refused ordering '%s'", qPrintable(order));
        return false;
    }

    QJsonArray channels = readChannels();
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;
        o["order"] = clean;
        channels[i] = o;
        return writeChannels(channels);
    }
    return false;
}

bool VirtualChannelsBackend::set_channel_grid(int channelNumber, int minutes) {
    if (minutes != 0 && (minutes < kMinGridMinutes || minutes > kMaxGridMinutes)) {
        qWarning("[VirtualChannels] refused a grid of %d minutes", minutes);
        return false;
    }
    QJsonArray channels = readChannels();
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;
        if (minutes == 0) o.remove(QLatin1String("grid_minutes"));
        else              o["grid_minutes"] = minutes;
        channels[i] = o;
        return writeChannels(channels);
    }
    return false;
}

bool VirtualChannelsBackend::set_channel_ads(int channelNumber, int adsPerBreak) {
    if (adsPerBreak < 0 || adsPerBreak > 8) {
        qWarning("[VirtualChannels] refused %d ads per break", adsPerBreak);
        return false;
    }
    QJsonArray channels = readChannels();
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;
        o["ads_per_break"] = adsPerBreak;
        channels[i] = o;
        return writeChannels(channels);
    }
    return false;
}

QString VirtualChannelsBackend::channel_logo(int channelNumber) {
    const QJsonObject o = QJsonObject::fromVariantMap(channelObject(channelNumber));
    return o.value(QLatin1String("logo")).toString();
}

bool VirtualChannelsBackend::set_channel_logo(int channelNumber, const QString &file) {
    const QString wanted = file.trimmed();
    if (!wanted.isEmpty() && logo_path(wanted).isEmpty()) {
        qWarning("[VirtualChannels] refused logo '%s' for channel %d", qPrintable(wanted), channelNumber);
        return false;
    }

    QJsonArray channels = readChannels();
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;
        if (wanted.isEmpty()) o.remove(QLatin1String("logo"));
        else                  o["logo"] = wanted;
        channels[i] = o;
        return writeChannels(channels);
    }
    return false;
}

// What a logo style may say and how far: the one range the screen clamps to
// and the file is held to, whichever side a value comes from.
static const QHash<QString, QPair<double, double>> &logoStyleRanges() {
    static const QHash<QString, QPair<double, double>> ranges = {
        {QStringLiteral("size"),     {4, 33}},
        {QStringLiteral("opacity"),  {10, 100}},
        {QStringLiteral("offset_x"), {-20, 20}},
        {QStringLiteral("offset_y"), {-20, 20}},
    };
    return ranges;
}

static bool logoStyleAllows(const QString &key, double value) {
    const auto &ranges = logoStyleRanges();
    return ranges.contains(key) && !std::isnan(value)
           && value >= ranges[key].first && value <= ranges[key].second;
}

QVariantMap VirtualChannelsBackend::logo_style_range(const QString &key) const {
    const auto &ranges = logoStyleRanges();
    if (!ranges.contains(key)) return {};
    return QVariantMap{{"min", ranges[key].first}, {"max", ranges[key].second}};
}

// Read as strictly as written: a hand-edited value the screen could not have
// set is dropped here, with a word in the log, rather than drawn.
QVariantMap VirtualChannelsBackend::channel_logo_style(int channelNumber) {
    const QJsonObject o = QJsonObject::fromVariantMap(channelObject(channelNumber));
    const QJsonObject style = o.value(QLatin1String("logo_style")).toObject();
    QVariantMap out;
    for (auto it = style.constBegin(); it != style.constEnd(); ++it) {
        if (it.value().isDouble() && logoStyleAllows(it.key(), it.value().toDouble())) {
            out.insert(it.key(), it.value().toDouble());
        } else {
            qWarning("[VirtualChannels] channel %d: ignoring logo style %s=%s",
                     channelNumber, qPrintable(it.key()),
                     qPrintable(QJsonDocument(QJsonObject{{"v", it.value()}}).toJson(QJsonDocument::Compact)));
        }
    }
    return out;
}

bool VirtualChannelsBackend::set_channel_logo_style(int channelNumber, const QString &key,
                                                    double value) {
    if (!logoStyleAllows(key, value)) {
        qWarning("[VirtualChannels] refused logo style %s=%g for channel %d",
                 qPrintable(key), value, channelNumber);
        return false;
    }

    QJsonArray channels = readChannels();
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;
        QJsonObject style = o.value(QLatin1String("logo_style")).toObject();
        style[key] = value;
        o[QLatin1String("logo_style")] = style;
        channels[i] = o;
        return writeChannels(channels);
    }
    return false;
}

bool VirtualChannelsBackend::clear_channel_logo_style(int channelNumber) {
    QJsonArray channels = readChannels();
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;
        if (!o.contains(QLatin1String("logo_style"))) return true;
        o.remove(QLatin1String("logo_style"));
        channels[i] = o;
        return writeChannels(channels);
    }
    return false;
}

QString VirtualChannelsBackend::bookingPoolKey(int channelNumber) const {
    return sourceBlockName(channelSource(channelNumber));
}

QJsonArray VirtualChannelsBackend::bookingsOf(int channelNumber) {
    const QJsonObject o = QJsonObject::fromVariantMap(channelObject(channelNumber));
    return o.value(QLatin1String("appointments")).toArray();
}

bool VirtualChannelsBackend::editBooking(int channelNumber, int index,
                                         const std::function<void(QJsonObject &)> &edit) {
    if (index < 0) return false;

    QJsonArray channels = readChannels();
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;

        QJsonArray bookings = o.value(QLatin1String("appointments")).toArray();
        if (index >= bookings.size()) return false;

        QJsonObject b = bookings[index].toObject();
        edit(b);
        bookings[index] = b;
        o["appointments"] = bookings;
        channels[i] = o;
        return writeChannels(channels);
    }
    return false;
}

QVariantList VirtualChannelsBackend::channel_bookings(int channelNumber) {
    QVariantList out;
    const QString poolKey = bookingPoolKey(channelNumber);
    const bool local = (poolKey == QLatin1String("local"));

    const QJsonArray bookings = bookingsOf(channelNumber);
    for (const QJsonValue &bv : bookings) {
        const QJsonObject b = bv.toObject();
        const QString at = b.value(QLatin1String("at")).toString();
        const int minuteOfDay = minuteOfDayFromString(at);

        QStringList days;
        for (const QJsonValue &dv : b.value(QLatin1String("days")).toArray())
            if (dv.isString()) days << dv.toString().toLower();

        QStringList titles, genres, collections, playlists, match;
        QString folder;
        if (local) {
            folder = b.value(QLatin1String("folder")).toString();
            for (const QJsonValue &v : b.value(QLatin1String("local")).toObject()
                                        .value(QLatin1String("titles")).toArray())
                if (v.isString()) titles << v.toString();
        } else {
            const QJsonObject pool = b.value(poolKey).toObject();
            const auto listOf = [&pool](const char *key) {
                QStringList l;
                for (const QJsonValue &v : pool.value(QLatin1String(key)).toArray())
                    if (v.isString()) l << v.toString();
                return l;
            };
            titles      = listOf("titles");
            genres      = listOf("genres");
            collections = listOf("collections");
            playlists   = listOf("playlists");
            match       = listOf("match");
        }

        out.append(QVariantMap{
            {"anyFilm",  b.value(QLatin1String("any_film")).toBool(true)},
            {"name",     b.value(QLatin1String("name")).toString()},
            {"at",       at},
            {"hour",     minuteOfDay >= 0 ? minuteOfDay / 60 : 20},
            {"minute",   minuteOfDay >= 0 ? minuteOfDay % 60 : 0},
            {"valid",    minuteOfDay >= 0},
            {"days",     days},
            {"everyDay", days.isEmpty()},
            {"titles",      titles},
            {"genres",      genres},
            {"collections", collections},
            {"playlists",   playlists},
            {"match",       match},
            {"films",       titles.size()},
            {"criteria",    titles.size() + genres.size() + collections.size()
                            + playlists.size() + match.size()},
            {"source",   poolKey},
            {"folder",   folder}});
    }
    return out;
}

int VirtualChannelsBackend::add_booking(int channelNumber) {
    QJsonArray channels = readChannels();
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;

        QJsonArray bookings = o.value(QLatin1String("appointments")).toArray();
        if (bookings.size() >= kMaxBookingsPerChannel) {
            qWarning("[VirtualChannels] channel %d already has the most movie slots it can take",
                     channelNumber);
            return -1;
        }

        QJsonObject b;
        b["name"] = QStringLiteral("Movie Slot");
        b["at"]   = QStringLiteral("20:00");
        b["any_film"] = false;
        bookings.append(b);
        o["appointments"] = bookings;
        channels[i] = o;
        if (!writeChannels(channels)) return -1;
        qDebug("[VirtualChannels] channel %d: added movie slot %lld",
               channelNumber, static_cast<long long>(bookings.size() - 1));
        return int(bookings.size()) - 1;
    }
    return -1;
}

bool VirtualChannelsBackend::delete_booking(int channelNumber, int index) {
    if (index < 0) return false;
    QJsonArray channels = readChannels();
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;

        QJsonArray bookings = o.value(QLatin1String("appointments")).toArray();
        if (index >= bookings.size()) return false;
        bookings.removeAt(index);
        if (bookings.isEmpty()) o.remove(QLatin1String("appointments"));
        else                    o["appointments"] = bookings;
        channels[i] = o;
        return writeChannels(channels);
    }
    return false;
}

bool VirtualChannelsBackend::set_booking_name(int channelNumber, int index,
                                              const QString &name) {
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty()) return false;
    return editBooking(channelNumber, index, [&](QJsonObject &b) { b["name"] = trimmed; });
}

bool VirtualChannelsBackend::set_booking_time(int channelNumber, int index,
                                              const QString &hhmm) {
    if (minuteOfDayFromString(hhmm) < 0) {
        qWarning("[VirtualChannels] refused movie slot time '%s'", qPrintable(hhmm));
        return false;
    }
    return editBooking(channelNumber, index, [&](QJsonObject &b) { b["at"] = hhmm; });
}

bool VirtualChannelsBackend::set_booking_days(int channelNumber, int index,
                                              const QStringList &days) {
    QJsonArray arr;
    for (const QString &d : days) {
        if (dayOfWeekFromString(d) <= 0) {
            qWarning("[VirtualChannels] refused movie slot day '%s'", qPrintable(d));
            return false;
        }
        arr.append(d.toLower());
    }
    return editBooking(channelNumber, index, [&](QJsonObject &b) {
        if (arr.isEmpty()) b.remove(QLatin1String("days"));
        else               b["days"] = arr;
    });
}

static const QStringList kBookingFields = { QStringLiteral("titles"),
                                            QStringLiteral("genres"),
                                            QStringLiteral("collections"),
                                            QStringLiteral("playlists") };

QStringList VirtualChannelsBackend::booking_list(int channelNumber, int index,
                                                 const QString &field) {
    if (!kBookingFields.contains(field)) return {};
    const QJsonArray bookings = bookingsOf(channelNumber);
    if (index < 0 || index >= bookings.size()) return {};
    const QJsonObject pool = bookings[index].toObject()
                                 .value(bookingPoolKey(channelNumber)).toObject();
    QStringList out;
    for (const QJsonValue &v : pool.value(field).toArray())
        if (v.isString()) out << v.toString();
    return out;
}

bool VirtualChannelsBackend::set_booking_list(int channelNumber, int index,
                                              const QString &field,
                                              const QStringList &values) {
    if (!kBookingFields.contains(field)) {
        qWarning("[VirtualChannels] refused unknown movie slot field '%s'", qPrintable(field));
        return false;
    }
    const QString poolKey = bookingPoolKey(channelNumber);
    if (poolKey == QLatin1String("local") && field != QLatin1String("titles")) {
        qWarning("[VirtualChannels] channel %d draws on local files, which have no %s",
                 channelNumber, qPrintable(field));
        return false;
    }
    QJsonArray arr;
    for (const QString &v : values) if (!v.trimmed().isEmpty()) arr.append(v);

    return editBooking(channelNumber, index, [&](QJsonObject &b) {
        QJsonObject pool = b.value(poolKey).toObject();
        if (arr.isEmpty()) pool.remove(field);
        else               pool[field] = arr;
        b[poolKey] = pool;
    });
}

bool VirtualChannelsBackend::set_booking_any_film(int channelNumber, int index, bool any) {
    return editBooking(channelNumber, index,
                       [any](QJsonObject &b) { b["any_film"] = any; });
}

bool VirtualChannelsBackend::set_booking_folder(int channelNumber, int index,
                                                const QString &folder) {
    // Checked now: an unresolvable folder is otherwise dropped in silence when
    // the schedule is built, hours later.
    QString rel;
    if (!folder.trimmed().isEmpty()) {
        QString why;
        rel = relativeMediaFolder(folder, &why);
        if (rel.isEmpty()) {
            qWarning("[VirtualChannels] refused slot folder '%s': %s",
                     qPrintable(folder), qPrintable(why));
            return false;
        }
    }

    return editBooking(channelNumber, index, [&](QJsonObject &b) {
        if (rel.isEmpty()) b.remove(QLatin1String("folder"));
        else               b["folder"] = rel;
    });
}

QString VirtualChannelsBackend::sourceBlockName(SlotSource src) {
    switch (src) {
    case SlotSource::Plex:     return QStringLiteral("plex");
    case SlotSource::Jellyfin: return QStringLiteral("jellyfin");
    case SlotSource::Emby:     return QStringLiteral("emby");
    case SlotSource::Local:    break;
    }
    return QStringLiteral("local");
}

SlotSource VirtualChannelsBackend::sourceOf(const QJsonObject &o) {
    // What the channel was last set to, when it says so. The two rules below
    // are guesses -- a channel moved off a server still holds that server's
    // entries -- and are kept only for channels written before this key.
    const QString stated = o.value(QLatin1String("source")).toString().trimmed().toLower();
    if (!stated.isEmpty()) {
        const SlotSource src = slotSourceFromString(stated);
        if (slotSourceToString(src) == stated) return src;
        qWarning("[VirtualChannels] channel names an unknown source '%s'; working it out instead",
                 qPrintable(stated));
    }

    for (const SlotSource src : { SlotSource::Plex, SlotSource::Jellyfin, SlotSource::Emby })
        if (o.contains(sourceBlockName(src))) return src;

    for (const QJsonValue &v : o.value(QLatin1String("programmes")).toArray()) {
        if (!v.isObject()) continue;
        const SlotSource src =
            slotSourceFromString(v.toObject().value(QLatin1String("src")).toString());
        if (src != SlotSource::Local) return src;
    }
    return SlotSource::Local;
}

bool VirtualChannelsBackend::usesEntryPools(const QJsonObject &o) {
    for (const QJsonValue &v : o.value(QLatin1String("programmes")).toArray())
        if (v.isObject()) return true;
    return false;
}

// A channel's day plans, as written. A plan or a block the file cannot make
// sense of is dropped rather than refused: one bad row must not cost a viewer
// the whole schedule.
QVector<DayPlan> VirtualChannelsBackend::readPlans(const QJsonObject &channel) {
    QVector<DayPlan> plans;
    int nextId = 1;
    for (const QJsonValue &pv : channel.value(QLatin1String("plans")).toArray()) {
        if (!pv.isObject()) continue;
        const QJsonObject po = pv.toObject();

        DayPlan plan;
        plan.name = po.value(QLatin1String("name")).toString();
        for (const QJsonValue &dv : po.value(QLatin1String("days")).toArray()) {
            const int d = dv.toInt(-1);
            if (d >= 1 && d <= 7) plan.days.append(d);
        }
        const int grid = po.value(QLatin1String("grid_minutes")).toInt(30);
        plan.gridMinutes = (grid >= kMinGridMinutes && grid <= kMaxGridMinutes) ? grid : 30;
        // No start time: a day begins at midnight, and what the blocks do not
        // reach is no content.
        plan.startsAtMinute = 0;

        for (const QJsonValue &bv : po.value(QLatin1String("blocks")).toArray()) {
            if (!bv.isObject()) continue;
            const QJsonObject bo = bv.toObject();

            PlanBlock block;
            block.id      = nextId++;
            block.name    = bo.value(QLatin1String("name")).toString().trimmed();
            block.ref     = bo.value(QLatin1String("ref")).toString().trimmed();
            // Persisted JSON is hand-editable and survives restart, so the UI
            // edit path's bound can be bypassed. Clamp oversized minutes here
            // too. Leave non-positive values alone: a missing key's toInt(0)
            // default must still be rejected by PlanBlock::isValid(), rather
            // than promoted into a phantom 1-minute block.
            const int rawMinutes = bo.value(QLatin1String("minutes")).toInt(0);
            block.minutes = rawMinutes > 0 ? qBound(1, rawMinutes, 24 * 60) : rawMinutes;
            for (const QJsonValue &f : bo.value(QLatin1String("intros")).toArray())
                if (!f.toString().trimmed().isEmpty()) block.intros << f.toString().trimmed();
            for (const QJsonValue &f : bo.value(QLatin1String("outros")).toArray())
                if (!f.toString().trimmed().isEmpty()) block.outros << f.toString().trimmed();
            block.shuffled = bo.value(QLatin1String("order")).toString().trimmed().toLower()
                             == QLatin1String("shuffle");

            block.exclude = bo.value(QLatin1String("exclude")).toObject().toVariantMap();

            const QString type = bo.value(QLatin1String("type")).toString().trimmed().toLower();
            if      (type == QLatin1String("collection")) block.draws = PlanBlock::Draws::Collection;
            else if (type == QLatin1String("genre"))      block.draws = PlanBlock::Draws::Genre;
            else if (type == QLatin1String("movie"))      block.draws = PlanBlock::Draws::Movie;
            else if (type == QLatin1String("random")
                     || type == QLatin1String("anything")) block.draws = PlanBlock::Draws::Anything;
            else                                           block.draws = PlanBlock::Draws::Series;

            if (!block.isValid()) {
                qWarning("[VirtualChannels] dropping an unusable block in plan '%s'",
                         qPrintable(plan.name));
                continue;
            }
            plan.blocks.append(block);
        }

        // A plan with no blocks is a day of breaks, not a broken plan: it is
        // what every day looks like until the first block is added, and the
        // screen that adds them cannot show a day it is never handed. Dropping
        // it here also loses it on the next save, because that screen writes
        // back the days it was given. Only a plan that airs on no day at all
        // goes, since nothing can reach it to put a day on it.
        if (plan.days.isEmpty()) {
            qWarning("[VirtualChannels] dropping plan '%s': it airs on no day",
                     qPrintable(plan.name));
            continue;
        }
        plans.append(plan);
    }
    return plans;
}

namespace {

QString drawsToString(PlanBlock::Draws d) {
    switch (d) {
    case PlanBlock::Draws::Collection: return QStringLiteral("collection");
    case PlanBlock::Draws::Genre:      return QStringLiteral("genre");
    case PlanBlock::Draws::Movie:      return QStringLiteral("movie");
    case PlanBlock::Draws::Anything:   return QStringLiteral("random");
    case PlanBlock::Draws::Series:     break;
    }
    return QStringLiteral("series");
}

}  // namespace

QVariantList VirtualChannelsBackend::channel_plans(int channelNumber, bool withCounts) {
    QVariantList out;
    const QJsonObject o = QJsonObject::fromVariantMap(channelObject(channelNumber));
    for (const DayPlan &p : readPlans(o)) {
        QVariantMap plan;
        plan["name"]        = p.name;
        plan["gridMinutes"] = p.gridMinutes;
        plan["totalMinutes"] = p.totalMinutes();
        QVariantList days;
        for (int d : p.days) days.append(d);
        plan["days"] = days;

        QVariantList blocks;
        qint64 at = 0;
        for (const PlanBlock &b : p.blocks) {
            QVariantMap m;
            m["type"]    = drawsToString(b.draws);
            m["name"]    = b.name;
            m["ref"]     = b.ref;
            m["minutes"] = b.minutes;
            m["intros"]  = QVariant(b.intros);
            m["outros"]  = QVariant(b.outros);
            m["order"]   = b.shuffled ? QStringLiteral("shuffle")
                                      : QStringLiteral("broadcast");
            // Handed back whole, so a screen that saves the block returns it
            // whole. The screens read what they need out of it.
            if (!b.exclude.isEmpty()) m["exclude"] = b.exclude;
            // Counted the same way a pool row's are, so the screen that sets
            // them can say how many clips a folder holds -- and can say when it
            // holds none, which otherwise looks the same as working.
            const auto clipsIn = [this](const QStringList &folders) {
                int n = 0;
                for (const QString &f : folders) n += mediaFilesUnder(f).size();
                return n;
            };
            if (withCounts) {
                m["intros_count"] = b.intros.isEmpty() ? -1 : clipsIn(b.intros);
                m["outros_count"] = b.outros.isEmpty() ? -1 : clipsIn(b.outros);
            }
            // The start each block falls on, so the screen can show a time it
            // never has to be told.
            const int mins = int((at / 60000LL) % (24 * 60));
            m["startsAtMinute"] = mins;
            blocks.append(m);
            at += qint64(b.minutes) * 60000LL;
        }
        plan["blocks"] = blocks;
        out.append(plan);
    }
    return out;
}

// One exclusion switched on or off inside an exclude object. The object is the
// same shape wherever it hangs -- on a channel's source block, or on one block
// of a day -- so where it came from and where it goes back are the caller's
// business and none of this.
//
// Seasons are a flat list. Episodes are kept under the season they belong to,
// so switching a whole season off does not have to know which of its episodes
// were already off.
static QJsonObject excludeWith(QJsonObject excl, const QString &kind,
                               const QString &itemKey, bool excluded,
                               const QString &seasonKey) {
    const auto edited = [&](QStringList keys) {
        if (excluded) { if (!keys.contains(itemKey)) keys << itemKey; }
        else          { keys.removeAll(itemKey); }
        QJsonArray arr;
        for (const QString &k : keys) arr.append(k);
        return arr;
    };

    if (kind == QLatin1String("episodes")) {
        QJsonObject bySeason = excl.value(kind).toObject();
        const QString under = seasonKey.trimmed();
        QStringList keys;
        for (const QJsonValue &v : bySeason.value(under).toArray())
            if (v.isString()) keys << v.toString();
        const QJsonArray arr = edited(keys);
        if (arr.isEmpty()) bySeason.remove(under);
        else               bySeason[under] = arr;
        if (bySeason.isEmpty()) excl.remove(kind);
        else                    excl[kind] = bySeason;
        return excl;
    }

    QStringList keys;
    for (const QJsonValue &v : excl.value(kind).toArray())
        if (v.isString()) keys << v.toString();
    const QJsonArray arr = edited(keys);
    if (arr.isEmpty()) excl.remove(kind);
    else               excl[kind] = arr;
    return excl;
}

// The two words an exclusion can be about, checked once for both callers.
static bool isExclusionKind(const QString &kind) {
    if (kind == QLatin1String("seasons") || kind == QLatin1String("episodes")) return true;
    qWarning("[VirtualChannels] refused unknown exclusion kind '%s'", qPrintable(kind));
    return false;
}

bool VirtualChannelsBackend::set_block_source(int channelNumber, int planIndex,
                                              int blockIndex, const QString &name,
                                              const QString &ref) {
    QJsonArray channels = readChannels();
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;

        QJsonArray plans = o.value(QLatin1String("plans")).toArray();
        if (planIndex < 0 || planIndex >= plans.size()) return false;
        QJsonObject plan = plans[planIndex].toObject();
        QJsonArray blocks = plan.value(QLatin1String("blocks")).toArray();
        if (blockIndex < 0 || blockIndex >= blocks.size()) return false;

        QJsonObject block = blocks[blockIndex].toObject();
        const QString was = block.value(QLatin1String("name")).toString();
        const QString now = name.trimmed();

        if (now.isEmpty()) block.remove(QLatin1String("name"));
        else               block[QLatin1String("name")] = now;
        if (ref.trimmed().isEmpty()) block.remove(QLatin1String("ref"));
        else                         block[QLatin1String("ref")] = ref.trimmed();

        // Seasons and episodes belong to the show they were switched off in.
        if (was.compare(now, Qt::CaseInsensitive) != 0)
            block.remove(QLatin1String("exclude"));

        blocks[blockIndex] = block;
        plan[QLatin1String("blocks")] = blocks;
        plans[planIndex] = plan;
        o[QLatin1String("plans")] = plans;
        channels[i] = o;
        return writeChannels(channels);
    }
    return false;
}

bool VirtualChannelsBackend::clear_block_episode_exclusions(int channelNumber, int planIndex,
                                                            int blockIndex,
                                                            const QString &seasonKey) {
    QJsonArray channels = readChannels();
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;

        QJsonArray plans = o.value(QLatin1String("plans")).toArray();
        if (planIndex < 0 || planIndex >= plans.size()) return false;
        QJsonObject plan = plans[planIndex].toObject();
        QJsonArray blocks = plan.value(QLatin1String("blocks")).toArray();
        if (blockIndex < 0 || blockIndex >= blocks.size()) return false;

        QJsonObject block = blocks[blockIndex].toObject();
        QJsonObject excl = block.value(QLatin1String("exclude")).toObject();
        QJsonObject bySeason = excl.value(QLatin1String("episodes")).toObject();
        bySeason.remove(seasonKey.trimmed());
        if (bySeason.isEmpty()) excl.remove(QLatin1String("episodes"));
        else                    excl[QLatin1String("episodes")] = bySeason;
        if (excl.isEmpty()) block.remove(QLatin1String("exclude"));
        else                block[QLatin1String("exclude")] = excl;

        blocks[blockIndex] = block;
        plan[QLatin1String("blocks")] = blocks;
        plans[planIndex] = plan;
        o[QLatin1String("plans")] = plans;
        channels[i] = o;
        return writeChannels(channels);
    }
    return false;
}

bool VirtualChannelsBackend::set_block_excluded(int channelNumber, int planIndex,
                                               int blockIndex, const QString &kind,
                                               const QString &itemKey, bool excluded,
                                               const QString &seasonKey) {
    if (!isExclusionKind(kind) || itemKey.trimmed().isEmpty()) return false;

    QJsonArray channels = readChannels();
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;

        QJsonArray plans = o.value(QLatin1String("plans")).toArray();
        if (planIndex < 0 || planIndex >= plans.size()) return false;
        QJsonObject plan = plans[planIndex].toObject();
        QJsonArray blocks = plan.value(QLatin1String("blocks")).toArray();
        if (blockIndex < 0 || blockIndex >= blocks.size()) return false;

        QJsonObject block = blocks[blockIndex].toObject();
        const QJsonObject excl = excludeWith(block.value(QLatin1String("exclude")).toObject(),
                                             kind, itemKey, excluded, seasonKey);
        if (excl.isEmpty()) block.remove(QLatin1String("exclude"));
        else                block[QLatin1String("exclude")] = excl;

        blocks[blockIndex] = block;
        plan[QLatin1String("blocks")] = blocks;
        plans[planIndex] = plan;
        o[QLatin1String("plans")] = plans;
        channels[i] = o;
        return writeChannels(channels);
    }
    return false;
}

bool VirtualChannelsBackend::set_channel_plans(int channelNumber,
                                               const QVariantList &plans) {
    static const QStringList kTypes = { QStringLiteral("series"),
                                        QStringLiteral("collection"),
                                        QStringLiteral("genre"),
                                        QStringLiteral("movie"),
                                        QStringLiteral("random") };
    QJsonArray written;
    for (const QVariant &pv : plans) {
        const QVariantMap pm = pv.toMap();

        QJsonObject plan;
        plan["name"] = pm.value(QStringLiteral("name")).toString().trimmed();
        const int grid = pm.value(QStringLiteral("gridMinutes")).toInt();
        plan["grid_minutes"] = (grid >= kMinGridMinutes && grid <= kMaxGridMinutes) ? grid : 30;

        QJsonArray days;
        for (const QVariant &dv : pm.value(QStringLiteral("days")).toList()) {
            const int d = dv.toInt();
            if (d >= 1 && d <= 7) days.append(d);
        }
        plan["days"] = days;

        QJsonArray blocks;
        for (const QVariant &bv : pm.value(QStringLiteral("blocks")).toList()) {
            const QVariantMap bm = bv.toMap();
            const QString type = bm.value(QStringLiteral("type")).toString().trimmed().toLower();
            if (!kTypes.contains(type)) {
                // Kept out rather than written through: a type the generator
                // does not know would read back as a series block naming
                // nothing, which airs as a held card for its whole length.
                qWarning("[VirtualChannels] refused a block of unknown type '%s'",
                         qPrintable(type));
                continue;
            }
            QJsonObject block;
            block["type"]    = type;
            block["minutes"] = qBound(1, bm.value(QStringLiteral("minutes")).toInt(), 24 * 60);
            const QString name = bm.value(QStringLiteral("name")).toString().trimmed();
            const QString ref  = bm.value(QStringLiteral("ref")).toString().trimmed();
            if (!name.isEmpty()) block["name"] = name;
            if (!ref.isEmpty())  block["ref"]  = ref;
            // A block's own bumpers. Written only when it has some, so a block
            // that falls back to the channel's says nothing rather than saying
            // nothing at length.
            const auto folders = [&bm](const char *key) {
                QJsonArray out;
                for (const QVariant &fv : bm.value(QLatin1String(key)).toList()) {
                    const QString f = fv.toString().trimmed();
                    if (!f.isEmpty()) out.append(f);
                }
                return out;
            };
            const QJsonArray intros = folders("intros");
            const QJsonArray outros = folders("outros");
            if (!intros.isEmpty()) block["intros"] = intros;
            if (!outros.isEmpty()) block["outros"] = outros;
            // Written only when it is not the default, so a plan file stays
            // readable and a block that runs in order says nothing about it.
            if (bm.value(QStringLiteral("order")).toString().trimmed().toLower()
                == QLatin1String("shuffle"))
                block["order"] = QStringLiteral("shuffle");
            // Written through as it came: seasons as a list, episodes keyed by
            // the season they belong to, which is the shape a pool row's have.
            const QVariantMap bexcl = bm.value(QStringLiteral("exclude")).toMap();
            if (!bexcl.isEmpty()) {
                QJsonObject excl = QJsonObject::fromVariantMap(bexcl);
                if (excl.value(QLatin1String("seasons")).toArray().isEmpty())
                    excl.remove(QLatin1String("seasons"));
                if (excl.value(QLatin1String("episodes")).toObject().isEmpty())
                    excl.remove(QLatin1String("episodes"));
                if (!excl.isEmpty()) block["exclude"] = excl;
            }
            blocks.append(block);
        }
        plan["blocks"] = blocks;
        written.append(plan);
    }

    QJsonArray channels = readChannels();
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;
        if (written.isEmpty()) o.remove(QLatin1String("plans"));
        else                   o[QLatin1String("plans")] = written;
        channels[i] = o;
        return writeChannels(channels);
    }
    return false;
}

bool VirtualChannelsBackend::usesDayPlan(const QJsonObject &channel) {
    return channel.value(QLatin1String("schedule")).toString().trimmed().toLower()
           == QLatin1String("day_plan");
}

bool VirtualChannelsBackend::set_channel_schedule(int channelNumber, const QString &schedule) {
    QJsonArray channels = readChannels();
    if (!writeChannelWord(channels, channelNumber, "schedule", schedule,
                          { QStringLiteral("free"), QStringLiteral("day_plan") })) {
        qWarning("[VirtualChannels] refused schedule '%s'", qPrintable(schedule));
        return false;
    }
    return writeChannels(channels);
}

bool VirtualChannelsBackend::isMovieChannel(const QJsonObject &channel) {
    return channel.value(QLatin1String("kind")).toString().trimmed().toLower()
           == QLatin1String("movies");
}

// Preset recipe kind as stored. Channels written before the type fix carry it
// as a JSON STRING ("1"), newer ones as a number — and QJsonValue::toInt() on
// a string is 0, which re-typed every Network/Collection preset into Genre on
// the next reload: the identity filter never ran and a bogus genres block
// rode into the server blocks (ABC harvested 21,615 items into 259 picks of
// the WHOLE library). Read kind with this, never a bare toInt().
int VirtualChannelsBackend::presetKindOf(const QJsonObject &preset) {
    const QJsonValue k = preset.value(QLatin1String("kind"));
    return k.isString() ? k.toString().trimmed().toInt() : k.toInt();
}

// A selection is the default: a channel that has never been told otherwise
// shuffles what it was given rather than waiting for a playlist to be set.
bool VirtualChannelsBackend::playsAPlaylist(const QJsonObject &channel) {
    return isMovieChannel(channel)
           && channel.value(QLatin1String("films_from")).toString().trimmed().toLower()
              == QLatin1String("playlist");
}

SlotSource VirtualChannelsBackend::channelSource(int channelNumber) const {
    return sourceOf(QJsonObject::fromVariantMap(channelObject(channelNumber)));
}

bool VirtualChannelsBackend::sourceSignedIn(QObject *backend) const {
    if (!backend) return false;
    if (backend->metaObject()->indexOfMethod("get_auth_state()") < 0) return true;
    QString state;
    if (!QMetaObject::invokeMethod(backend, "get_auth_state", Q_RETURN_ARG(QString, state)))
        return true;
    return state == QLatin1String("authed");
}

QStringList VirtualChannelsBackend::availableSources() const {
    QStringList out{ QStringLiteral("local") };
    if (sourceSignedIn(m_plex))     out << QStringLiteral("plex");
    if (sourceSignedIn(m_jellyfin)) out << QStringLiteral("jellyfin");
    if (sourceSignedIn(m_emby))     out << QStringLiteral("emby");
    return out;
}

bool VirtualChannelsBackend::browse_busy() const {
    return m_pgStage != PlexStage::Idle || (m_server && m_server->busy());
}

void VirtualChannelsBackend::browse_source(int channelNumber, const QString &kind,
                                           const QString &parentKey) {
    browse_from(slotSourceToString(channelSource(channelNumber)), kind, parentKey);
}

void VirtualChannelsBackend::browse_from(const QString &source, const QString &kind,
                                         const QString &parentKey) {
    static const QStringList kKinds = { QStringLiteral("shows"),
                                        QStringLiteral("movies"),
                                        QStringLiteral("moviegenres"),
                                        QStringLiteral("moviestudios"),
                                        QStringLiteral("moviecollections"),
                                        QStringLiteral("movieplaylists"),
                                        QStringLiteral("collections"),
                                        QStringLiteral("playlists"),
                                        QStringLiteral("seasons"),
                                        QStringLiteral("episodes") };
    if (!kKinds.contains(kind)) {
        qWarning("[VirtualChannels] refused unknown browse kind '%s'", qPrintable(kind));
        emit sourceBrowseFailed(kind, QStringLiteral("Unknown"));
        return;
    }
    if (browse_busy()) { emit sourceBrowseFailed(kind, QStringLiteral("Busy")); return; }

    const SlotSource src = slotSourceFromString(source);
    if (parentKey.isEmpty() && (kind == QLatin1String("shows") || kind == QLatin1String("movies"))) {
        const QString cacheKey = source + QLatin1Char(':') + kind;
        if (m_browseCache.contains(cacheKey)) {
            const QVariantList cached = m_browseCache.value(cacheKey);
            QMetaObject::invokeMethod(this, [this, kind, cached] {
                emit sourceBrowseReady(kind, cached);
            }, Qt::QueuedConnection);
            return;
        }
        if (src != SlotSource::Local) {
            const QString side = (kind == QLatin1String("movies"))
                                     ? QStringLiteral("movies") : QStringLiteral("tv");
            const QVariantList dbItems = m_libraryDb.browseItems(
                MediaServerSource::providerName(src), side);
            if (!dbItems.isEmpty()) {
                QMetaObject::invokeMethod(this, [this, kind, dbItems] {
                    emit sourceBrowseReady(kind, dbItems);
                }, Qt::QueuedConnection);
                return;
            }
        }
    }
    if (src == SlotSource::Plex) {
        if (kind == QLatin1String("shows"))            browse_plex_shows();
        else if (kind.startsWith(QLatin1String("movie"))) browse_plex_movies(kind);
        else if (kind == QLatin1String("collections")) browse_plex_collections(QStringLiteral("collections"));
        else if (kind == QLatin1String("playlists"))   browse_plex_playlists();
        else if (kind == QLatin1String("seasons"))     browse_plex_seasons(parentKey);
        else                                           browse_plex_episodes(parentKey);
        return;
    }
    if (src == SlotSource::Jellyfin || src == SlotSource::Emby) {
        if (kind == QLatin1String("playlists")) {
            emit sourceBrowseFailed(kind, QStringLiteral("Playlists are not available here"));
            return;
        }
        m_lastServerBrowseSource = source;
        if (!m_server->browse(src, kind, parentKey))
            emit sourceBrowseFailed(kind,
                QStringLiteral("%1 unavailable").arg(MediaServerSource::providerName(src)));
        return;
    }
    if (kind == QLatin1String("moviestudios")) {
        // Folders carry no studio metadata — only a real library can answer.
        emit sourceBrowseFailed(kind, QStringLiteral("Studios need a connected server"));
        return;
    }
    browse_local(kind, parentKey);
}

// Local files, browsed exactly like a server's library.
//
// Synchronous, unlike the server paths: reading a directory is immediate, so
// there is nothing to wait for and no busy state to hold. The rows carry the
// same two fields the browser reads from every other source, which is what lets
// one view drive all four.
void VirtualChannelsBackend::browse_local(const QString &kind, const QString &parentKey) {
    m_localLibrary.setMediaRoot(m_mediaRoot);

    if (!m_localLibrary.hasLibraryFolders()) {
        // Normally impossible -- the folders are made at startup -- but a media
        // root on a drive that has not mounted lands here, and saying which
        // folder is missing beats an empty list.
        emit sourceBrowseFailed(kind,
            QStringLiteral("No series or movies folder in %1").arg(m_mediaRoot));
        return;
    }

    QVariantList rows;

    if (kind == QLatin1String("shows")) {
        for (const vchan::LocalShow &show : m_localLibrary.shows()) {
            QVariantMap m;
            m["id"]    = vchan::LocalLibrary::showKey(show);
            m["label"] = show.year > 0
                             ? QStringLiteral("%1 (%2)").arg(show.name).arg(show.year)
                             : show.name;
            rows.append(m);
        }
    } else if (kind.startsWith(QLatin1String("movie"))) {
        // Local files have no genres, collections or playlists to group films
        // by, so every movie kind resolves to the one flat list rather than
        // failing and leaving the viewer at a dead end.
        for (const vchan::LocalMovie &mv : m_localLibrary.movies()) {
            QVariantMap m;
            m["id"]    = mv.ref;
            m["label"] = mv.year > 0
                             ? QStringLiteral("%1 (%2)").arg(mv.name).arg(mv.year)
                             : mv.name;
            rows.append(m);
        }
    } else if (kind == QLatin1String("seasons")) {
        const vchan::LocalShow show = m_localLibrary.showByKey(parentKey);
        for (const vchan::LocalSeason &season : show.seasons) {
            QVariantMap m;
            m["id"]    = vchan::LocalLibrary::seasonKey(show.folder, season.number);
            m["count"] = season.episodes.size();
            m["label"] = season.episodes.size() == 1
                             ? QStringLiteral("%1 (1 episode)").arg(season.label)
                             : QStringLiteral("%1 (%2 episodes)")
                                   .arg(season.label).arg(season.episodes.size());
            rows.append(m);
        }
    } else if (kind == QLatin1String("episodes")) {
        QString showFolder;
        int season = -1;
        if (!vchan::LocalLibrary::splitSeasonKey(parentKey, &showFolder, &season)) {
            emit sourceBrowseFailed(kind, QStringLiteral("Unreadable season"));
            return;
        }
        for (const vchan::LocalEpisode &ep : m_localLibrary.episodesOf(showFolder, season)) {
            QVariantMap m;
            m["id"] = ep.ref;
            // Numbered when the name said so, plain otherwise: inventing a
            // number for a file that never carried one would misrepresent it.
            m["label"] = ep.number >= 0
                             ? QStringLiteral("%1. %2").arg(ep.number).arg(ep.title)
                             : ep.title;
            rows.append(m);
        }
    } else {
        // collections and playlists have no local equivalent.
        emit sourceBrowseFailed(kind, QStringLiteral("Not available for local files"));
        return;
    }

    if (rows.isEmpty()) {
        // The folder exists and is empty, which is what a fresh install looks
        // like. Name the layout rather than leaving someone to guess it.
        emit sourceBrowseFailed(kind,
            kind.startsWith(QLatin1String("movie"))
                ? QStringLiteral("Nothing in %1/movies yet — add films as "
                                 "movies/Film Name (Year).mp4").arg(m_mediaRoot)
                : QStringLiteral("Nothing in %1/series yet — add shows as "
                                 "series/Show Name/Season 1/Show S01E01.mp4").arg(m_mediaRoot));
        return;
    }

    emit sourceBrowseReady(kind, rows);
}

// ---------------------------------------------------------------------------
// Pools
// ---------------------------------------------------------------------------

QVariantList VirtualChannelsBackend::channel_pool(int channelNumber, const QString &pool) {
    QVariantList out;
    const QJsonObject o = QJsonObject::fromVariantMap(channelObject(channelNumber));

    const char *field = nullptr;
    for (const auto &f : poolFields())
        if (slotKindToString(f.first) + QLatin1Char('s') == pool
            || QLatin1String(f.second) == pool) { field = f.second; break; }
    if (!field) return out;

    for (const QJsonValue &v : o.value(QLatin1String(field)).toArray()) {
        QVariantMap e;
        if (v.isString()) {
            e["src"]    = slotSourceToString(SlotSource::Local);
            e["kind"]   = QStringLiteral("folder");
            e["name"]   = v.toString();
            e["count"]  = mediaFilesUnder(v.toString()).size();
        } else if (v.isObject()) {
            const QJsonObject j = v.toObject();
            const SlotSource src = slotSourceFromString(j.value(QLatin1String("src")).toString());
            e["src"] = slotSourceToString(src);
            // A local entry is a folder of clips or a show from the library.
            const QString localFolder = j.value(QLatin1String("folder")).toString();
            if (src == SlotSource::Local && !localFolder.isEmpty()) {
                e["kind"]  = QStringLiteral("folder");
                e["name"]  = localFolder;
                e["count"] = mediaFilesUnder(localFolder).size();
            } else {
                e["kind"] = j.value(QLatin1String("kind")).toString();
                e["name"] = j.value(QLatin1String("name")).toString();
                e["count"] = -1;
            }
            // Carried out and back so that a screen editing the pool returns
            // the show's id rather than dropping it.
            const QString ref = j.value(QLatin1String("ref")).toString();
            if (!ref.isEmpty()) e["ref"] = ref;
            for (const char *k : { "intros", "outros" }) {
                QStringList folders;
                for (const QJsonValue &f : j.value(QLatin1String(k)).toArray())
                    if (f.isString()) folders << f.toString();
                if (folders.isEmpty()) continue;
                e[QLatin1String(k)] = folders;
                int clips = 0;
                for (const QString &f : std::as_const(folders))
                    clips += mediaFilesUnder(f).size();
                e[QLatin1String(k) + QStringLiteral("_count")] = clips;
            }
        } else {
            continue;
        }
        out.append(e);
    }
    return out;
}

bool VirtualChannelsBackend::set_channel_pool(int channelNumber, const QString &pool,
                                              const QVariantList &entries) {
    const char *field = nullptr;
    for (const auto &f : poolFields())
        if (QLatin1String(f.second) == pool) { field = f.second; break; }
    if (!field) {
        qWarning("[VirtualChannels] refused unknown pool '%s'", qPrintable(pool));
        return false;
    }

    QJsonArray arr;
    for (const QVariant &v : entries) {
        const QVariantMap m = v.toMap();
        const SlotSource src = slotSourceFromString(m.value(QStringLiteral("src")).toString());
        QJsonObject e;
        e["src"] = slotSourceToString(src);

        const QString localKind = m.value(QStringLiteral("kind")).toString();
        const bool localIsFolder = (src == SlotSource::Local)
                                   && (localKind.isEmpty()
                                       || localKind == QLatin1String("folder"));

        if (localIsFolder) {
            QString why;
            const QString raw = m.value(QStringLiteral("name")).toString();
            const QString rel = relativeMediaFolder(raw, &why);
            if (rel.isEmpty()) {
                // Kept rather than refused: failing the list would stop every
                // other row being edited, and say only "could not save".
                qWarning("[VirtualChannels] channel %d keeps an unresolved pool "
                         "folder '%s': %s", channelNumber, qPrintable(raw), qPrintable(why));
                if (raw.trimmed().isEmpty()) continue;
                e["folder"] = raw;
            } else {
                e["folder"] = rel;
            }
        } else {
            // Must agree with what the picker offers and the generator plays.
            static const QStringList kKinds = { QStringLiteral("library"),
                                                QStringLiteral("series"),
                                                QStringLiteral("movie"),
                                                QStringLiteral("genre"),
                                                QStringLiteral("collection"),
                                                QStringLiteral("playlist") };
            const QString kind = m.value(QStringLiteral("kind")).toString();
            const QString name = m.value(QStringLiteral("name")).toString().trimmed();
            if (name.isEmpty()) {
                qWarning("[VirtualChannels] dropped a nameless pool entry of kind '%s'",
                         qPrintable(kind));
                continue;
            }
            if (!kKinds.contains(kind)) {
                // Kept, not refused, for the same reason as an unresolved
                // folder above.
                qWarning("[VirtualChannels] channel %d keeps a pool entry '%s' of "
                         "unknown kind '%s'", channelNumber, qPrintable(name), qPrintable(kind));
            }
            e["kind"] = kind;
            e["name"] = name;
            const QString ref = m.value(QStringLiteral("ref")).toString().trimmed();
            if (!ref.isEmpty()) e["ref"] = ref;
        }

        for (const char *k : { "intros", "outros" }) {
            QJsonArray folders;
            for (const QVariant &fv : m.value(QLatin1String(k)).toList()) {
                QString why;
                const QString rel = relativeMediaFolder(fv.toString(), &why);
                if (rel.isEmpty()) {
                    qWarning("[VirtualChannels] refused ident folder for channel %d: %s",
                             channelNumber, qPrintable(why));
                    return false;
                }
                folders.append(rel);
            }
            if (!folders.isEmpty()) e[QLatin1String(k)] = folders;
        }
        arr.append(e);
    }

    QJsonArray channels = readChannels();
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;
        if (arr.isEmpty()) o.remove(QLatin1String(field));
        else               o[QLatin1String(field)] = arr;
        // Writing entries retires only the legacy whole-channel series list,
        // which would otherwise air the same shows a second time. The rest of
        // the block stays: it holds the seasons and episodes switched off, and
        // the collections and playlists, none of which the entries carry.
        // Removing the block outright discarded all of it.
        if (QLatin1String(field) == QLatin1String("programmes") && !arr.isEmpty())
            for (const SlotSource sb : { SlotSource::Plex, SlotSource::Jellyfin, SlotSource::Emby }) {
                const QString block = sourceBlockName(sb);
                if (!o.contains(block)) continue;
                QJsonObject b = o.value(block).toObject();
                b.remove(QLatin1String("match"));
                if (b.isEmpty()) o.remove(block);
                else             o[block] = b;
            }
        channels[i] = o;
        return writeChannels(channels);
    }
    return false;
}

void VirtualChannelsBackend::browse_plex_shows() {
    if (!m_plex)            { emit sourceBrowseFailed("shows", "Plex unavailable"); return; }
    if (browse_busy())      { emit sourceBrowseFailed("shows", "Plex is busy"); return; }
    m_pgSections.clear();
    browseStart(QStringLiteral("shows"));
    m_pgStage = PlexStage::BrowseLibraries;
    QMetaObject::invokeMethod(m_plex, "load_libraries");
}

void VirtualChannelsBackend::browse_plex_movies(const QString &kind) {
    if (!m_plex)       { emit sourceBrowseFailed(kind, "Plex unavailable"); return; }
    if (browse_busy()) { emit sourceBrowseFailed(kind, "Plex is busy"); return; }
    m_pgSections.clear();
    browseStart(kind);
    m_pgStage = PlexStage::BrowseLibraries;
    QMetaObject::invokeMethod(m_plex, "load_libraries");
}

void VirtualChannelsBackend::browse_plex_collections(const QString &kind) {
    if (!m_plex)       { emit sourceBrowseFailed(kind, "Plex unavailable"); return; }
    if (browse_busy()) { emit sourceBrowseFailed(kind, "Plex is busy"); return; }
    m_pgSections.clear();
    browseStart(kind);
    m_pgStage = PlexStage::BrowseLibraries;
    QMetaObject::invokeMethod(m_plex, "load_libraries");
}

void VirtualChannelsBackend::browse_plex_playlists() {
    if (!m_plex)       { emit sourceBrowseFailed("playlists", "Plex unavailable"); return; }
    if (browse_busy()) { emit sourceBrowseFailed("playlists", "Plex is busy"); return; }
    m_pgSections.clear();
    browseStart(QStringLiteral("playlists"));
    m_pgStage = PlexStage::BrowseLibraries;
    QMetaObject::invokeMethod(m_plex, "load_libraries");
}

void VirtualChannelsBackend::browse_plex_seasons(const QString &showRatingKey) {
    if (!m_plex)                 { emit sourceBrowseFailed("seasons", "Plex unavailable"); return; }
    if (browse_busy())           { emit sourceBrowseFailed("seasons", "Plex is busy"); return; }
    if (showRatingKey.isEmpty()) { emit sourceBrowseFailed("seasons", "No series given"); return; }
    browseStart(QStringLiteral("seasons"));
    m_pgStage = PlexStage::BrowseChildren;
    QMetaObject::invokeMethod(m_plex, "load_children", Q_ARG(QString, showRatingKey));
}

void VirtualChannelsBackend::browse_plex_episodes(const QString &seasonRatingKey) {
    if (!m_plex)                   { emit sourceBrowseFailed("episodes", "Plex unavailable"); return; }
    if (browse_busy())             { emit sourceBrowseFailed("episodes", "Plex is busy"); return; }
    if (seasonRatingKey.isEmpty()) { emit sourceBrowseFailed("episodes", "No season given"); return; }
    browseStart(QStringLiteral("episodes"));
    m_pgStage = PlexStage::BrowseChildren;
    QMetaObject::invokeMethod(m_plex, "load_children", Q_ARG(QString, seasonRatingKey));
}

// ---------------------------------------------------------------------------
// Reading and editing a channel's Plex sources
// ---------------------------------------------------------------------------

bool VirtualChannelsBackend::source_supports_playlists(const QString &source) const {
    // Only Plex serves playlists; browse_from refuses them for the others.
    return slotSourceFromString(source) == SlotSource::Plex;
}

QVariantMap VirtualChannelsBackend::channel_source_config(int channelNumber) {
    QVariantMap out;
    const QJsonObject o = QJsonObject::fromVariantMap(channelObject(channelNumber));
    const SlotSource src = channelSource(channelNumber);
    const QJsonObject plex = o.value(sourceBlockName(src)).toObject();

    const auto listOf = [](const QJsonObject &parent, const char *key) {
        QStringList l;
        for (const QJsonValue &v : parent.value(QLatin1String(key)).toArray())
            if (v.isString()) l << v.toString();
        return l;
    };

    out["source"]      = slotSourceToString(src);
    out["sourceName"]  = src == SlotSource::Local ? QStringLiteral("Local Files")
                                                  : MediaServerSource::providerName(src);
    QStringList choices = availableSources();
    const QString here = slotSourceToString(src);
    if (!choices.contains(here)) choices << here;
    out["available"]   = choices;
    out["supportsPlaylists"] = source_supports_playlists(slotSourceToString(src));
    out["usesEntryPools"] = usesEntryPools(o);
    out["kind"]        = isMovieChannel(o) ? QStringLiteral("movies") : QStringLiteral("tv");
    // A preset channel says what built it, so the screen can offer to run that
    // recipe again and keep faith with what the viewer took out of it.
    const QJsonObject preset = o.value(QLatin1String("preset")).toObject();
    out["preset"]      = preset.value(QLatin1String("name")).toString();
    out["presetOff"]   = int(preset.value(QLatin1String("off")).toArray().size());
    out["schedule"]    = usesDayPlan(o) ? QStringLiteral("day_plan") : QStringLiteral("free");
    out["planCount"]   = int(readPlans(o).size());
    out["filmsFrom"]   = playsAPlaylist(o) ? QStringLiteral("playlist")
                                           : QStringLiteral("selection");
    const QStringList programmes = listOf(o, "programmes");
    out["folder"] = programmes.isEmpty() ? QString() : programmes.first();
    int folderCount = 0;
    for (const QString &f : programmes) folderCount += mediaFilesUnder(f).size();
    out["folderCount"] = folderCount;

    out["library"]     = plex.value(QLatin1String("library")).toString();
    // Picks live in the programmes array as entry objects, so each one can also
    // carry its own idents. The legacy per-source "match" array is still read
    // for channels written before that, and is retired the next time the list
    // is saved.
    // Split by kind, so the screen can count shows, films and genres apart. A
    // pool holding all three would otherwise report every entry as a show.
    QStringList picked, films, genres;
    for (const QJsonValue &v : o.value(QLatin1String("programmes")).toArray()) {
        if (!v.isObject()) continue;
        const QJsonObject e = v.toObject();
        if (slotSourceFromString(e.value(QLatin1String("src")).toString()) != src) continue;
        const QString name = e.value(QLatin1String("name")).toString().trimmed();
        if (name.isEmpty()) continue;
        const QString kind = e.value(QLatin1String("kind")).toString();
        if      (kind == QLatin1String("movie")) films  << name;
        else if (kind == QLatin1String("genre")) genres << name;
        else if (kind == QLatin1String("series")
                 || kind.isEmpty())              picked << name;
    }
    // A preset genre channel keeps its recipe as the server-side filter in the
    // block, not as entry rows — the hand-ticked genres are entries. Say both:
    // the filter is what airs, and the screen must not answer NONE under a
    // channel that named the genre when it was built.
    for (const QJsonValue &v : plex.value(QLatin1String("genres")).toArray()) {
        if (!v.isString()) continue;
        const QString g = v.toString().trimmed();
        if (g.isEmpty()) continue;
        bool known = false;
        for (const QString &e : genres)
            if (e.toLower() == g.toLower()) { known = true; break; }
        if (!known) genres << g;
    }
    if (picked.isEmpty() && films.isEmpty() && genres.isEmpty())
        picked = listOf(plex, "match");
    out["match"]       = picked;
    out["films"]       = films;
    out["genres"]      = genres;
    out["studios"]     = listOf(plex, "studios");
    out["collections"] = listOf(plex, "collections");
    out["playlists"]   = listOf(plex, "playlists");

    const QJsonObject excl = plex.value(QLatin1String("exclude")).toObject();
    out["excludedSeasons"]  = listOf(excl, "seasons");
    out["excludedEpisodes"] = excludedEpisodesIn(excl);

    QVariantMap bySeason;
    const QJsonObject epsBySeason = excl.value(QLatin1String("episodes")).toObject();
    for (auto it = epsBySeason.constBegin(); it != epsBySeason.constEnd(); ++it) {
        QStringList refs;
        for (const QJsonValue &v : it.value().toArray())
            if (v.isString()) refs << v.toString();
        if (!refs.isEmpty()) bySeason.insert(it.key(), refs);
    }
    out["excludedBySeason"] = bySeason;
    return out;
}

bool VirtualChannelsBackend::set_channel_source(int channelNumber, const QString &source) {
    const QString wanted = source.trimmed().toLower();

    if (wanted == slotSourceToString(channelSource(channelNumber)))
        return true;

    if (!availableSources().contains(wanted)) {
        qWarning("[VirtualChannels] refused to set channel %d to unavailable source '%s'",
                 channelNumber, qPrintable(wanted));
        return false;
    }

    QJsonArray channels = readChannels();
    bool found = false;
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;

        for (const SlotSource src : { SlotSource::Plex, SlotSource::Jellyfin, SlotSource::Emby })
            o.remove(sourceBlockName(src));
        if (wanted != QLatin1String("local"))
            o[wanted] = QJsonObject{};
        // Stated, so entries left by the previous source do not decide it.
        // They are kept: a round trip should not lose what the channel played.
        o[QStringLiteral("source")] = wanted;

        channels[i] = o;
        found = true;
        break;
    }
    if (!found) return false;
    if (!writeChannels(channels)) return false;
    qDebug("[VirtualChannels] channel %d source set to %s", channelNumber, qPrintable(wanted));
    return true;
}

bool VirtualChannelsBackend::set_channel_list(int channelNumber, const QString &field,
                                              const QStringList &values,
                                              const QStringList &refs) {
    // "match" is the shows list, kept under that name because that is what the
    // screen and the older channel files call it. Films and genres are the same
    // shape of list, differing only in the kind each entry is written as.
    static const QHash<QString, QString> kEntryKinds = {
        { QStringLiteral("match"),  QStringLiteral("series") },
        { QStringLiteral("films"),  QStringLiteral("movie")  },
        { QStringLiteral("genres"), QStringLiteral("genre")  },
    };
    static const QStringList kAllowed = { QStringLiteral("match"),
                                          QStringLiteral("films"),
                                          QStringLiteral("genres"),
                                          QStringLiteral("collections"),
                                          QStringLiteral("studios"),
                                          QStringLiteral("playlists") };
    if (!kAllowed.contains(field)) {
        qWarning("[VirtualChannels] refused to set unknown source field '%s'", qPrintable(field));
        return false;
    }

    QJsonArray channels = readChannels();
    bool found = false;
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;

        const QString block = sourceBlockName(channelSource(channelNumber));
        QJsonObject plex = o.value(block).toObject();

        if (kEntryKinds.contains(field)) {
            const QString entryKind = kEntryKinds.value(field);
            // Only this source's SERIES entries are ours to rewrite. Another
            // source's entries, collections, folders and the bare strings an
            // older channel file uses are carried across untouched.
            const SlotSource src = channelSource(channelNumber);
            QJsonArray kept;
            QHash<QString, QJsonObject> existing;
            for (const QJsonValue &v : o.value(QLatin1String("programmes")).toArray()) {
                if (!v.isObject()) { kept.append(v); continue; }
                const QJsonObject e = v.toObject();
                const bool mine =
                    slotSourceFromString(e.value(QLatin1String("src")).toString()) == src
                    && e.value(QLatin1String("kind")).toString() == entryKind;
                if (!mine) { kept.append(e); continue; }
                existing.insert(e.value(QLatin1String("name")).toString(), e);
            }

            QJsonArray out;
            for (const QJsonValue &v : kept) out.append(v);
            for (int n = 0; n < values.size(); ++n) {
                const QString name = values[n];
                if (name.trimmed().isEmpty()) continue;
                QJsonObject e = existing.value(name);
                e["name"] = name;
                e["kind"] = entryKind;
                e["src"]  = slotSourceToString(src);
                const QString ref = refs.value(n).trimmed();
                if (!ref.isEmpty()) e["ref"] = ref;
                out.append(e);
            }
            o[QLatin1String("programmes")] = out;
            // The legacy array is retired rather than left to disagree. Only
            // the shows list ever had one.
            if (field == QLatin1String("match")) plex.remove(QLatin1String("match"));

            // A preset channel keeps a memory of what the viewer switched off
            // so "Seed from recipe" cannot quietly put it back. Ticking it
            // again here is the viewer saying otherwise, so it forgets.
            if (o.contains(QLatin1String("preset"))) {
                QJsonObject presetNow = o.value(QLatin1String("preset")).toObject();
                QJsonArray off = presetNow.value(QLatin1String("off")).toArray();
                if (!off.isEmpty()) {
                    QJsonArray keptOff;
                    for (const QJsonValue &v : off) {
                        if (!v.isString()) { keptOff.append(v); continue; }
                        const QString n = v.toString().trimmed();
                        bool reticked = false;
                        for (const QString &w : values) {
                            if (w.compare(n, Qt::CaseInsensitive) == 0) {
                                reticked = true;
                                break;
                            }
                        }
                        if (!reticked) keptOff.append(v);
                    }
                    if (keptOff.isEmpty()) presetNow.remove(QLatin1String("off"));
                    else                   presetNow.insert(QLatin1String("off"), keptOff);
                    o.insert(QLatin1String("preset"), presetNow);
                }
            }
        } else {
            QJsonArray arr;
            for (const QString &v : values) if (!v.trimmed().isEmpty()) arr.append(v);
            if (arr.isEmpty()) plex.remove(field);
            else               plex[field] = arr;
        }

        o[block] = plex;

        channels[i] = o;
        found = true;
        break;
    }
    if (!found) return false;
    if (!writeChannels(channels)) return false;
    qDebug("[VirtualChannels] channel %d %s set to %lld entry(s)",
           channelNumber, qPrintable(field), static_cast<long long>(values.size()));
    return true;
}

bool VirtualChannelsBackend::clear_episode_exclusions(int channelNumber,
                                                     const QString &seasonKey) {
    if (seasonKey.trimmed().isEmpty()) return false;
    QJsonArray channels = readChannels();
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;

        const QString block = sourceBlockName(channelSource(channelNumber));
        QJsonObject plex = o.value(block).toObject();
        QJsonObject excl = plex.value(QLatin1String("exclude")).toObject();
        QJsonObject bySeason = excl.value(QLatin1String("episodes")).toObject();
        if (!bySeason.contains(seasonKey)) return true;

        bySeason.remove(seasonKey);
        if (bySeason.isEmpty()) excl.remove(QLatin1String("episodes"));
        else                    excl[QLatin1String("episodes")] = bySeason;
        if (excl.isEmpty()) plex.remove(QLatin1String("exclude"));
        else                plex[QLatin1String("exclude")] = excl;
        o[block] = plex;
        channels[i] = o;
        return writeChannels(channels);
    }
    return false;
}

bool VirtualChannelsBackend::set_channel_excluded(int channelNumber, const QString &kind,
                                                  const QString &itemKey, bool excluded,
                                                  const QString &seasonKey) {
    if (!isExclusionKind(kind) || itemKey.trimmed().isEmpty()) return false;

    QJsonArray channels = readChannels();
    bool found = false;
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o.value(QLatin1String("number")).toInt(-1) != channelNumber) continue;

        // The channel's exclusions hang off its source block; a day's block
        // keeps its own. Same object, same edit, different pocket.
        const QString name = sourceBlockName(channelSource(channelNumber));
        QJsonObject src = o.value(name).toObject();
        const QJsonObject excl = excludeWith(src.value(QLatin1String("exclude")).toObject(),
                                             kind, itemKey, excluded, seasonKey);
        if (excl.isEmpty()) src.remove(QLatin1String("exclude"));
        else                src[QLatin1String("exclude")] = excl;

        o[name] = src;
        channels[i] = o;
        found = true;
        break;
    }
    if (!found) return false;
    return writeChannels(channels);
}
