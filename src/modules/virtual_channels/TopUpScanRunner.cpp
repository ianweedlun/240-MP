#include "TopUpScanRunner.h"

#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLatin1String>
#include <QMetaObject>
#include <QMutexLocker>
#include <QThread>

#include <limits>

namespace vchan {

QJsonArray readChannelsJson(const QString &path, qint64 maxBytes, QString *error) {
    QJsonArray empty;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("no channels file at %1").arg(path);
        return empty;
    }
    if (maxBytes > 0 && f.size() > maxBytes) {
        if (error) *error = QStringLiteral("channels file %1 exceeds %2 bytes").arg(path).arg(maxBytes);
        return empty;
    }
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        if (error) *error = QStringLiteral("cannot parse %1: %2")
                                .arg(path, parseError.errorString());
        return empty;
    }
    return doc.object().value(QLatin1String("channels")).toArray();
}

RowResult probeSchedule(const QString &path, const CacheView &cached,
                        std::atomic<bool> *cancelFlag, int channelNumber) {
    RowResult row;
    row.n = channelNumber;

    // Same order as the shipped scheduleFor(): stat first, compare second.
    const QFileInfo fi(path);
    const qint64 mtime = fi.exists() ? fi.lastModified().toMSecsSinceEpoch() : 0;
    row.mtimeMs = mtime;
    if (cached.mtimeMs == mtime) {
        row.valid      = cached.valid;
        row.horizonEnd = cached.horizonEnd;
        return row;
    }

    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
        row.valid = false;
        return row;
    }

    int dropped = 0;
    row.schedule = ChannelSchedule::load(path, &row.warning, &dropped);
    row.loaded     = true;
    row.dropped    = dropped;
    row.valid      = row.schedule.isValid();
    row.horizonEnd = row.schedule.horizonEnd();
    return row;
}

void emitScheduleWarning(int channelNumber, const RowResult &row) {
    // The shipped scheduleFor() returns early on a stat match, so a warm hit
    // never warns even when the cached entry is invalid.
    if (!row.loaded) return;
    if (!row.valid)
        qWarning("[VirtualChannels] channel %d: %s", channelNumber, qPrintable(row.warning));
    else if (row.dropped > 0)
        qWarning("[VirtualChannels] channel %d: %d unusable slot(s) dropped",
                 channelNumber, row.dropped);
}

ScanResult runScan(const ScanRequest &req) {
    ScanResult result;
    result.generation = req.generation;

    QString error;
    const QJsonArray channels =
        readChannelsJson(req.channelsPath, req.maxChannelsJsonBytes, &error);
    if (!error.isEmpty()) result.error = error;

    for (const QJsonValue &value : channels) {
        if (req.cancelFlag && req.cancelFlag->load(std::memory_order_relaxed)) {
            result.cancelled = true;
            result.completed = false;
            return result;
        }
        const int n = value.toObject().value(QLatin1String("number")).toInt(-1);
        if (n < 0) continue;
        if (n == req.tunedChannel) {
            ++result.skippedTuned;
            continue;
        }

        ++result.considered;
        const QString path = req.pathFor ? req.pathFor(n) : QString();
        // Absent cache entry needs the same sentinel scheduleFor() uses: a
        // default CacheView has mtimeMs 0, which would collide with a missing
        // file's mtime 0 and wrongly look like a warm hit (no load, no warning).
        CacheView view;
        const auto cached = req.cache.constFind(n);
        if (cached == req.cache.constEnd())
            view.mtimeMs = std::numeric_limits<qint64>::min();
        else
            view = *cached;
        const RowResult row = probeSchedule(path, view, req.cancelFlag, n);
        if (row.loaded) {
            ++result.loaded;
            ++result.parsed;
        }
        if (!row.valid) ++result.invalid;
        result.rows.append(row);
    }

    result.completed = true;
    return result;
}

class TopUpScanWorker : public QObject {
public:
    TopUpScanWorker(QMutex *mutex,
                    ScanRequest *pending, bool *pendingValid, bool *running,
                    ScanResult *result, bool *resultValid,
                    std::function<void()> done)
        : m_mutex(mutex), m_pending(pending), m_pendingValid(pendingValid),
          m_running(running), m_result(result), m_resultValid(resultValid),
          m_done(std::move(done)) {}

    void run() {
        ScanRequest req;
        {
            QMutexLocker lock(m_mutex);
            if (!*m_pendingValid) return;
            req = *m_pending;
            *m_pendingValid = false;
        }

        const ScanResult scanned = runScan(req);

        bool startNext = false;
        {
            QMutexLocker lock(m_mutex);
            *m_result = scanned;
            *m_resultValid = true;
            *m_running = false;
            if (*m_pendingValid) {
                *m_running = true;
                startNext = true;
            }
        }

        m_done();
        if (startNext)
            QMetaObject::invokeMethod(this, [this] { run(); }, Qt::QueuedConnection);
    }

private:
    QMutex       *m_mutex;
    ScanRequest  *m_pending;
    bool         *m_pendingValid;
    bool         *m_running;
    ScanResult   *m_result;
    bool         *m_resultValid;
    std::function<void()> m_done;
};

TopUpScanRunner::TopUpScanRunner(QObject *parent) : QObject(parent) {
    m_worker = new TopUpScanWorker(&m_mutex, &m_pending, &m_pendingValid, &m_running,
                                   &m_result, &m_resultValid,
                                   [this] {
                                       QMetaObject::invokeMethod(
                                           this, &TopUpScanRunner::onWorkerFinished,
                                           Qt::QueuedConnection);
                                   });
    m_thread = new QThread(this);
    m_worker->moveToThread(m_thread);
    m_thread->start();
}

TopUpScanRunner::~TopUpScanRunner() {
    cancel();
    {
        QMutexLocker lock(&m_mutex);
        m_pendingValid = false;
    }
    m_thread->quit();
    if (!m_thread->wait(kTopUpJoinMs)) {
        m_thread->terminate();
        m_thread->wait();
    }
    delete m_worker;
    delete m_thread;
}

void TopUpScanRunner::submit(const ScanRequest &request) {
    {
        QMutexLocker lock(&m_mutex);
        m_cancel.store(false, std::memory_order_release);
        ScanRequest req = request;
        req.cancelFlag  = &m_cancel;
        m_pending = req;
        m_pendingValid = true;
        m_resultValid  = false;
        if (m_running) return;   // latest-wins: the worker picks this up when done
        m_running = true;
    }
    QMetaObject::invokeMethod(m_worker, [worker = m_worker] { worker->run(); },
                              Qt::QueuedConnection);
}

void TopUpScanRunner::cancel() {
    m_cancel.store(true, std::memory_order_release);
}

bool TopUpScanRunner::takeResult(quint64 generation, ScanResult *out) {
    QMutexLocker lock(&m_mutex);
    if (!m_resultValid || m_result.generation != generation) return false;
    *out = m_result;
    m_resultValid = false;
    return true;
}

void TopUpScanRunner::onWorkerFinished() {
    quint64 generation = 0;
    {
        QMutexLocker lock(&m_mutex);
        generation = m_result.generation;
    }
    emit sweepFinished(generation);
}

} // namespace vchan
