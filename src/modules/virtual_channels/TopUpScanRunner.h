#pragma once

#include <QHash>
#include <QJsonArray>
#include <QMutex>
#include <QObject>
#include <QString>
#include <QVector>

#include <atomic>
#include <functional>

#include "ChannelSchedule.h"

class QThread;

namespace vchan {

// Whole-file cap for channels.json. The shipped top-up read had no bound.
constexpr qint64 kDefaultMaxChannelsJsonBytes = 4LL * 1024 * 1024;
// Upper bound on the worker join at shutdown. terminate() is a last resort.
constexpr int kTopUpJoinMs = 2000;

// A copyable view of one m_cache entry. No GUI QObject crosses to the worker.
struct CacheView {
    qint64 mtimeMs   = 0;
    qint64 horizonEnd = 0;
    bool   valid     = false;
};

// What one considered row did. `loaded == false` means a warm cache hit:
// the stat matched the snapshot, so the cached horizon was reused.
struct RowResult {
    int              n          = -1;
    qint64           mtimeMs    = 0;
    bool             loaded     = false;
    bool             valid      = false;
    qint64           horizonEnd = 0;
    int              dropped    = 0;
    QString          warning;
    ChannelSchedule  schedule;
};

struct ScanRequest {
    quint64                    generation = 0;
    QString                    channelsPath;
    std::function<QString(int)> pathFor;
    qint64                     nowMs   = 0;
    qint64                     floorMs = 0;
    int                        tunedChannel = -1;
    QHash<int, CacheView>      cache;
    std::atomic<bool>         *cancelFlag = nullptr;
    qint64                     maxChannelsJsonBytes = kDefaultMaxChannelsJsonBytes;
};

struct ScanResult {
    quint64          generation = 0;
    bool             completed  = false;
    bool             cancelled  = false;
    QString          error;
    QVector<RowResult> rows;
    qint64           considered   = 0;
    qint64           loaded       = 0;
    qint64           parsed       = 0;
    qint64           skippedTuned = 0;
    qint64           invalid      = 0;
};

// Bounded, parse-error-aware read of channels.json. Missing, unopenable,
// oversize or malformed input yields an empty array; never a partial walk.
QJsonArray readChannelsJson(const QString &path, qint64 maxBytes, QString *error = nullptr);

// The single revalidation implementation used by both the worker scan and
// VirtualChannelsBackend::scheduleFor(): stat first, compare second, load only
// on mismatch. This is deliberately not a cache-key-presence shortcut.
RowResult probeSchedule(const QString &path, const CacheView &cached,
                        std::atomic<bool> *cancelFlag, int channelNumber);

// Emits the two shipped warning strings for a probed row.
void emitScheduleWarning(int channelNumber, const RowResult &row);

class TopUpScanWorker;

// Facade on the owner thread. One dedicated worker QThread; submit() and
// cancel() are non-blocking and latest-wins. sweepFinished() is delivered on
// the owner thread, never from the worker.
class TopUpScanRunner : public QObject {
    Q_OBJECT
public:
    explicit TopUpScanRunner(QObject *parent = nullptr);
    ~TopUpScanRunner() override;

    void submit(const ScanRequest &request);
    void cancel();
    bool takeResult(quint64 generation, ScanResult *out);

signals:
    void sweepFinished(quint64 generation);

private slots:
    void onWorkerFinished();

private:
    QThread *m_thread = nullptr;
    TopUpScanWorker *m_worker = nullptr;

    QMutex m_mutex;
    ScanRequest m_pending;
    bool m_pendingValid = false;
    bool m_running      = false;
    ScanResult m_result;
    bool m_resultValid  = false;
    std::atomic<bool> m_cancel{false};
};

} // namespace vchan
