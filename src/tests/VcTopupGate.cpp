// Single-binary two-sided gate for VC-TOPUP-SCAN-STALL-01.
//
// gate::red   runs the sha256-pinned verbatim 7703a5e bodies.
// gate::green runs the same bodies extracted at build time from the working
// tree, linked against the real TopUpScanRunner / probeSchedule seam.
// Both arms use identical shims and the same real ChannelSchedule parser.
#include <QCoreApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLatin1String>
#include <QList>
#include <QSet>
#include <QString>
#include <QTimer>
#include <QVector>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>

#include "ChannelSchedule.h"
#include "TopUpScanRunner.h"

using namespace vchan;

namespace gate {

struct Counters {
    std::atomic<qint64> loads{0};
    std::atomic<qint64> parses{0};
    std::atomic<qint64> resolutions{0};
    std::atomic<qint64> invalidations{0};
    std::atomic<qint64> regenerates{0};
    std::atomic<qint64> channelsJsonReads{0};
    std::atomic<qint64> warnings{0};
    std::atomic<qint64> debugs{0};
    std::atomic<qint64> finishes{0};
};
static Counters g_c;
static void resetCounters() {
    g_c.loads = 0; g_c.parses = 0; g_c.resolutions = 0;
    g_c.invalidations = 0; g_c.regenerates = 0; g_c.channelsJsonReads = 0;
    g_c.warnings = 0; g_c.debugs = 0; g_c.finishes = 0;
}

static void quietHandler(QtMsgType type, const QMessageLogContext &, const QString &) {
    if (type == QtWarningMsg) ++g_c.warnings;
    else if (type == QtDebugMsg) ++g_c.debugs;
}

struct Snapshot {
    qint64 loads = 0, parses = 0, resolutions = 0;
    qint64 invalidations = 0, regenerates = 0;
};
static Snapshot snapshot() {
    return Snapshot{g_c.loads.load(), g_c.parses.load(), g_c.resolutions.load(),
                    g_c.invalidations.load(), g_c.regenerates.load()};
}

} // namespace gate

// The real parser bodies are compiled verbatim from the sha256-pinned slices.
// The harness copy carries one counter statement inserted at the opening
// brace by the extractor; the checked-in baseline stays byte-for-byte.
namespace vchan {
#include "vc_topup_gate/ChannelSchedule_enum_helpers.inc"
#include "vc_topup_gate/ChannelSchedule_fromJson.inc"
#include "vc_topup_gate/ChannelSchedule_load.inc"
} // namespace vchan

namespace gate {
namespace common {

// Facade seam used by the GREEN body. It forwards to the REAL runner and
// replaces only pathFor, so pathResolutions stays one per considered row and
// no backend QObject crosses to the worker.
class RunnerShim {
public:
    explicit RunnerShim(QString root) : m_root(std::move(root)) {}
    ~RunnerShim() { delete m_runner; }

    void submit(const ScanRequest &request) {
        ensure();
        ScanRequest req = request;
        req.pathFor = [root = m_root](int n) {
            ++g_c.resolutions;
            return root + QStringLiteral("/channels/schedule/%1.json").arg(n);
        };
        m_runner->submit(req);
    }
    void cancel() { if (m_runner) m_runner->cancel(); }
    bool takeResult(quint64 gen, ScanResult *out) {
        return m_runner && m_runner->takeResult(gen, out);
    }
    std::function<void(quint64)> onFinished;

private:
    void ensure() {
        if (m_runner) return;
        m_runner = new TopUpScanRunner;
        QObject::connect(m_runner, &TopUpScanRunner::sweepFinished,
                         [this](quint64 gen) {
                             ++g_c.finishes;
                             if (onFinished) onFinished(gen);
                         });
    }
    QString m_root;
    TopUpScanRunner *m_runner = nullptr;
};

} // namespace common

// Identical shim declaration in both arms; only the extracted function bodies
// below differ.
#define GATE_BACKEND_SHIM(NS)                                                   \
namespace NS {                                                                  \
using namespace ::vchan;                                                        \
class VirtualChannelsBackend {                                                  \
public:                                                                         \
    struct CachedSchedule {                                                     \
        ::vchan::ChannelSchedule schedule;                                      \
        qint64 mtimeMs = 0;                                                     \
        QString error;                                                          \
    };                                                                          \
    explicit VirtualChannelsBackend(QString root) : m_dataRoot(std::move(root)) {} \
    QHash<int, CachedSchedule> m_cache;                                         \
    QVector<int> m_topUpQueue;                                                  \
    QList<int> m_rebuildQueue;                                                  \
    QVector<int> m_generated;                                                   \
    int    m_tunedChannel = -1;                                                 \
    bool   m_genActive    = false;                                              \
    int    m_genChannel   = -1;                                                 \
    int    m_rebuildTotal = 0;                                                  \
    int    m_days         = 7;                                                  \
    quint64 m_sweepGeneration = 0;                                              \
    QSet<int> m_sweepPreCached;                                                 \
    qint64 m_sweepNow = 0, m_sweepFloorMs = 0;                                  \
    ::gate::common::RunnerShim *m_topUpRunner = nullptr;                        \
    QString channelsFilePath() const {                                          \
        ++g_c.channelsJsonReads;                                                \
        return m_dataRoot + QStringLiteral("/channels/channels.json");          \
    }                                                                           \
    QString scheduleFilePath(int n) const {                                     \
        ++g_c.resolutions;                                                      \
        return m_dataRoot + QStringLiteral("/channels/schedule/%1.json").arg(n);\
    }                                                                           \
    qint64 nowMs() const { return QDateTime::currentMSecsSinceEpoch(); }         \
    int schedule_days() const { return m_days; }                                \
    void invalidateCache(int n) { ++g_c.invalidations; m_cache.remove(n); }      \
    void regenerate(int n) { ++g_c.regenerates; m_generated.append(n); }        \
    void warmCache(int n) {                                                     \
        const QString p = m_dataRoot + QStringLiteral("/channels/schedule/%1.json").arg(n); \
        CachedSchedule e;                                                       \
        e.mtimeMs = QFileInfo(p).lastModified().toMSecsSinceEpoch();            \
        m_cache.insert(n, e);                                                   \
    }                                                                           \
    void tune(int n) { m_tunedChannel = n; bumpSweepGeneration(); }             \
    const ::vchan::ChannelSchedule &scheduleFor(int channelNumber);             \
    void bumpSweepGeneration();                                                 \
    void top_up_schedules();                                                    \
    void onSweepFinished(quint64 generation);                                   \
private:                                                                        \
    QString m_dataRoot;                                                         \
};                                                                              \
} /* namespace NS */

GATE_BACKEND_SHIM(red)
GATE_BACKEND_SHIM(green)
} // namespace gate

// Real bodies. RED is the pinned pre-fix pair; GREEN is extracted from the
// current working tree at build time.
namespace gate {
namespace red {
#include "vc_topup_gate/red_backend.inc"
// The RED body has no runner; these keep the shim link-complete.
void VirtualChannelsBackend::bumpSweepGeneration() {}
void VirtualChannelsBackend::onSweepFinished(quint64) {}
} // namespace red

namespace green {
#include "vc_topup_gate/green_backend.inc"
} // namespace green
} // namespace gate

using namespace gate;
using gate::g_c;

struct Heartbeat {
    QTimer timer;
    QElapsedTimer elapsed;
    qint64 nextDue = 100;
    qint64 maxLatenessMs = 0;
    int ticks = 0;
    void start() {
        elapsed.start();
        QObject::connect(&timer, &QTimer::timeout, [this] {
            const qint64 now = elapsed.elapsed();
            const qint64 late = now - nextDue;
            if (late > maxLatenessMs) maxLatenessMs = late;
            ++ticks;
            nextDue = now + 100;
        });
        timer.setInterval(100);
        timer.setTimerType(Qt::PreciseTimer);
        timer.start();
    }
};

static const char *argValue(int argc, char **argv, const char *flag, const char *fallback) {
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], flag) == 0) return argv[i + 1];
    return fallback;
}
static bool hasArg(int argc, char **argv, const char *flag) {
    for (int i = 1; i < argc; ++i)
        if (std::strcmp(argv[i], flag) == 0) return true;
    return false;
}

template <class Backend>
static int drive(const QString &root, int n, int tuned, bool warm,
                 bool touchOne, bool cancelMidScan, bool expectFinish, const QString &out) {
    Backend b(root);
    b.m_tunedChannel = tuned;
    if (warm) for (int i = 1; i <= n; ++i) b.warmCache(i);
    if (touchOne) {
        const QString p = root + QStringLiteral("/channels/schedule/1.json");
        QFile f(p);
        if (f.open(QIODevice::Append | QIODevice::Text)) {
            f.write("\n");   // deterministic mtime bump; mode stays 0600
            f.close();
        }
    }
    // Both arms get the same shim surface; RED simply never submits to it.
    b.m_topUpRunner = new common::RunnerShim(root);
    b.m_topUpRunner->onFinished = [&b](quint64 gen) { b.onSweepFinished(gen); };

    Heartbeat hb;
    hb.start();

    QElapsedTimer timer;
    timer.start();
    b.top_up_schedules();
    const qint64 topMs = timer.elapsed();
    const Snapshot first = snapshot();

    if (cancelMidScan) b.tune(tuned > 0 ? tuned : 1);   // generation bump mid-scan

    // Real event loop: a free-running QTimer is not serviced by processEvents().
    // Wait for the worker's finish signal rather than a fixed wall-clock sleep:
    // on slower CI filesystems 10k schedules exceed 650 ms, which used to be
    // read as "GREEN never scheduled work" (a false failure, not a defect).
    QEventLoop loop;
    if (expectFinish) {
        QTimer poll;
        QObject::connect(&poll, &QTimer::timeout, [&] {
            if (gate::g_c.finishes.load() > 0)
                loop.quit();
        });
        poll.setInterval(10);
        poll.start();
        QTimer::singleShot(15000, &loop, &QEventLoop::quit);
        loop.exec();
        poll.stop();
    } else {
        // RED never submits to the runner; no finish is coming. Keep the
        // original short settle so the negative arm stays fast.
        QTimer::singleShot(650, &loop, &QEventLoop::quit);
        loop.exec();
    }
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    const Snapshot finalSnap = snapshot();

    FILE *f = std::fopen(out.toUtf8().constData(), "w");
    if (!f) return 2;
    std::fprintf(f, "{\n");
    std::fprintf(f, "  \"top_up_ms\": %lld,\n", static_cast<long long>(topMs));
    std::fprintf(f, "  \"heartbeat_max_lateness_ms\": %lld,\n",
                 static_cast<long long>(hb.maxLatenessMs));
    std::fprintf(f, "  \"heartbeat_ticks\": %d,\n", hb.ticks);
    std::fprintf(f, "  \"schedule_loads\": %lld,\n", static_cast<long long>(finalSnap.loads));
    std::fprintf(f, "  \"schedule_parses\": %lld,\n", static_cast<long long>(finalSnap.parses));
    std::fprintf(f, "  \"path_resolutions\": %lld,\n", static_cast<long long>(finalSnap.resolutions));
    std::fprintf(f, "  \"invalidations\": %lld,\n", static_cast<long long>(finalSnap.invalidations));
    std::fprintf(f, "  \"regenerate_calls\": %lld,\n", static_cast<long long>(finalSnap.regenerates));
    std::fprintf(f, "  \"generated_first\": %d,\n",
                 b.m_generated.isEmpty() ? -1 : b.m_generated.first());
    std::fprintf(f, "  \"queue_size\": %lld,\n", static_cast<long long>(b.m_rebuildQueue.size()));
    std::fprintf(f, "  \"queue_size_at_promote\": %lld,\n",
                 static_cast<long long>(b.m_rebuildQueue.size()) + finalSnap.regenerates);
    std::fprintf(f, "  \"channels_json_reads\": %lld,\n",
                 static_cast<long long>(g_c.channelsJsonReads.load()));
    std::fprintf(f, "  \"warnings\": %lld,\n", static_cast<long long>(g_c.warnings.load()));
    std::fprintf(f, "  \"debugs\": %lld,\n", static_cast<long long>(g_c.debugs.load()));
    std::fprintf(f, "  \"sweep_finished\": %lld,\n", static_cast<long long>(g_c.finishes.load()));
    std::fprintf(f, "  \"samples\": [{\"loads\": %lld, \"parses\": %lld, \"resolutions\": %lld},"
                    "{\"loads\": %lld, \"parses\": %lld, \"resolutions\": %lld}],\n",
                 static_cast<long long>(first.loads), static_cast<long long>(first.parses),
                 static_cast<long long>(first.resolutions),
                 static_cast<long long>(finalSnap.loads), static_cast<long long>(finalSnap.parses),
                 static_cast<long long>(finalSnap.resolutions));
    std::fprintf(f, "  \"generation\": %llu\n", static_cast<unsigned long long>(b.m_sweepGeneration));
    std::fprintf(f, "}\n");
    std::fclose(f);
    delete b.m_topUpRunner;
    return 0;
}

int main(int argc, char **argv) {
    qInstallMessageHandler(quietHandler);
    QCoreApplication app(argc, argv);
    const QString arm = QString::fromLatin1(argValue(argc, argv, "--arm", "red"));
    const int n = std::atoi(argValue(argc, argv, "--n", "10"));
    const int tuned = std::atoi(argValue(argc, argv, "--tuned", "-1"));
    const bool warm = hasArg(argc, argv, "--warm");
    const bool touchOne = hasArg(argc, argv, "--touch-one");
    const bool cancelMidScan = hasArg(argc, argv, "--cancel-mid-scan");
    const QString root = QString::fromLatin1(argValue(argc, argv, "--data-root", "."));
    const QString out = QString::fromLatin1(argValue(argc, argv, "--out", "/tmp/vc-topup-result.json"));

    // Reset process-local counters (one case per process in the orchestrator).
    gate::resetCounters();

    if (arm == QStringLiteral("red"))
        return drive<gate::red::VirtualChannelsBackend>(root, n, tuned, warm, touchOne, cancelMidScan, false, out);
    if (arm == QStringLiteral("green"))
        return drive<gate::green::VirtualChannelsBackend>(root, n, tuned, warm, touchOne, cancelMidScan, true, out);
    std::fprintf(stderr, "unknown arm: %s\n", qPrintable(arm));
    return 2;
}
