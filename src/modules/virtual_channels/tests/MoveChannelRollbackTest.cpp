// VC-DIAL-MOVE-MISBIND-01 regression.
//
// move_channel(na, -1) used to commit the schedule renames (schedule/1.json <->
// schedule/2.json bytes swapped) BEFORE writing the authoritative channels.json
// index. When that index write fails (the channels/ directory is read-only, so
// QSaveFile's temp file gets EACCES), the renames had already landed: the swap
// stayed committed while the index still mapped the OLD numbers, so the channel
// that keeps number 1 (still named 'A' in the index) started serving neighbour
// B's timeline. The live trigger is Manage.qml's move_channel(c.number, direction).
//
// The rollback fix undoes the schedule swap when the index write fails, so a
// failed move leaves every schedule file and the index exactly as they were.
//
// This suite has two parts:
//   - the fault arm: inject EACCES on the channels/ index write and assert the
//     move returns false AND nothing moved on disk (the RED assertion that
//     fails on the shipped behaviour and passes once the rollback is in);
//   - the healthy-move control: a writable index swaps schedule bytes, updates
//     the index, and invalidates the in-memory schedule cache.
//
// The healthy-move invalidation is observable: the schedule cache is keyed on
// the schedule file's mtime, so two files forced to the same mtime make a
// stale read unavoidable unless invalidateCache() removed them — the
// served-programme check can only pass if the move evicted the cached entries.
//
// No absolute paths outside the test repo root: everything lives under a
// QTemporaryDir, and the read-only chmod is paired with an RAII guard so a
// failing assertion can never leave the temporary tree unwritable.
#include "../VirtualChannelsBackend.h"
#include "TestHarness.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QDateTime>
#include <QTimeZone>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QVariantList>

#include <sys/stat.h>
#include <unistd.h>

using vtest::check;
using vtest::checkEq;
using vtest::checkStr;
using vtest::section;

namespace {

// RAII restore of the channels/ directory permissions. Install it right after
// the read-only chmod so a failing assertion (this suite does not abort, but a
// future edit might) can never leave the temp tree unwritable or undestroyable.
class DirPermGuard {
public:
    DirPermGuard(const QString &path, mode_t restoreTo)
        : m_path(path), m_restoreTo(restoreTo) {}
    ~DirPermGuard() { ::chmod(QFile::encodeName(m_path).constData(), m_restoreTo); }
    DirPermGuard(const DirPermGuard &) = delete;
    DirPermGuard &operator=(const DirPermGuard &) = delete;
private:
    QString m_path;
    mode_t  m_restoreTo;
};

qint64 nowEpochMs() { return QDateTime::currentMSecsSinceEpoch(); }

// A one-slot schedule body that the real ChannelSchedule::load parses as valid
// and, at "now", reports as Ok with PROG-<X>-1 on air.
QString sentinelSchedule(int ch, const char *title, qint64 now) {
    const qint64 start = now - 3600000LL;
    const qint64 dur   = 7200000LL;

    QJsonObject slotObj;
    slotObj["start"]  = start;
    slotObj["dur"]    = dur;
    slotObj["ref"]    = QStringLiteral("r%1").arg(ch);
    slotObj["kind"]   = QStringLiteral("programme");
    slotObj["src"]    = QStringLiteral("local");
    slotObj["title"]  = QLatin1String(title);
    slotObj["series"] = QStringLiteral("S%1").arg(ch);
    slotObj["ep"]     = QStringLiteral("E1");
    slotObj["desc"]   = QStringLiteral("d");
    slotObj["art"]    = QString();

    QJsonArray slotList;
    slotList.append(slotObj);

    QJsonObject rootObj;
    rootObj["channel"]      = ch;
    rootObj["seed"]         = 1;
    rootObj["generated_at"] = now;
    rootObj["horizon_end"]  = now;
    rootObj["rotation"]     = 0;
    rootObj["mark"]         = QString();
    rootObj["marks"]        = QJsonObject();
    rootObj["slots"]        = slotList;
    return QString::fromUtf8(QJsonDocument(rootObj).toJson(QJsonDocument::Compact));
}

bool writeFile(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    f.write(bytes);
    f.close();
    return true;
}

// channels.json = 1:'A', 2:'B' (the dial order the fault arm moves against).
void writeChannelsIndex(const QString &root) {
    QJsonArray arr;
    for (int n = 1; n <= 2; ++n) {
        QJsonObject o;
        o["number"] = n;
        o["name"]   = n == 1 ? "A" : "B";
        o["source"] = QStringLiteral("local");
        arr.append(o);
    }
    QJsonObject rootObj;
    rootObj["channels"] = arr;
    writeFile(root + "/channels/channels.json",
              QJsonDocument(rootObj).toJson(QJsonDocument::Indented));
}

// Pure disk truth for the index, mirroring readChannels() but byte-parse.
struct IndexClaim { int n; QString name; };
QVector<IndexClaim> readIndexClaims(const QString &root) {
    QVector<IndexClaim> out;
    QFile f(root + "/channels/channels.json");
    if (!f.open(QIODevice::ReadOnly)) return out;
    const QJsonArray arr = QJsonDocument::fromJson(f.readAll()).object()
                               .value("channels").toArray();
    for (const QJsonValue &v : arr) {
        const QJsonObject o = v.toObject();
        out.push_back({o.value("number").toInt(-1), o.value("name").toString()});
    }
    return out;
}

bool hasTitle(const QString &p, const char *needle) {
    QFile f(p);
    if (!f.open(QIODevice::ReadOnly)) return false;
    return f.readAll().contains(needle);
}

// Which programme a channel number actually serves, through the public
// upcoming() seam (routes through scheduleFor() internally, so it uses the
// same mtime-keyed cache the app does).
QString servedTitle(VirtualChannelsBackend &b, int ch) {
    const QVariantList up = b.upcoming(ch, 4);
    if (up.isEmpty()) return QStringLiteral("<no-onair-slot>");
    return up.first().toMap().value("title").toString();
}

// Drop every flag bit except read+execute on channels/ itself. The schedule/
// subdirectory keeps its write bits, so the three schedule renames go through
// while QSaveFile's temp name for channels.json meets EACCES.
void makeIndexUnwritable(const QString &root) {
    ::chmod(QFile::encodeName(root + "/channels").constData(), 0555);
}

// Read back the [1:n1, 2:n2] index ownership as names.
void indexPair(const QString &root, QString *n1, QString *n2) {
    const QVector<IndexClaim> claims = readIndexClaims(root);
    *n1 = *n2 = QString();
    for (const IndexClaim &c : claims) {
        if (c.n == 1) *n1 = c.name;
        if (c.n == 2) *n2 = c.name;
    }
}

void runFaultArm() {
    section("Move channel: index-write EACCES rolls the schedule swap back (VC-DIAL-MOVE-MISBIND-01)");

    QTemporaryDir dataRoot, appRoot;
    const QString root = dataRoot.path();
    const qint64 now  = nowEpochMs();

    writeChannelsIndex(root);
    writeFile(root + "/channels/schedule/1.json", sentinelSchedule(1, "PROG-A-1", now).toUtf8());
    writeFile(root + "/channels/schedule/2.json", sentinelSchedule(2, "PROG-B-1", now).toUtf8());

    check(::access(QFile::encodeName(root + "/channels").constData(), W_OK) == 0,
          "channels/ writable before fault");
    check(hasTitle(root + "/channels/schedule/1.json", "PROG-A-1"),
          "schedule/1.json holds A before move");
    check(hasTitle(root + "/channels/schedule/2.json", "PROG-B-1"),
          "schedule/2.json holds B before move");

    // Inject the fault. RAII guard restores permissions on scope exit so a
    // failed assertion never leaves the temp tree unwritable.
    makeIndexUnwritable(root);
    DirPermGuard guard(root + "/channels", 0755);
    check(::access(QFile::encodeName(root + "/channels").constData(), W_OK) != 0,
          "channels/ now un-writable (EACCES injected)");
    check(::access(QFile::encodeName(root + "/channels/schedule").constData(), W_OK) == 0,
          "schedule/ still writable (renames go through)");

    VirtualChannelsBackend b(appRoot.path(), root, nullptr);
    const bool moved = b.move_channel(2, -1);
    check(!moved, "move_channel(2,-1) returns false on index-write failure");

    // Nothing on disk may have moved: the index write is the commit point, so
    // a failed write must leave the schedule bytes where they were.
    check(hasTitle(root + "/channels/schedule/1.json", "PROG-A-1"),
          "schedule/1.json still holds A after failed move");
    check(!hasTitle(root + "/channels/schedule/1.json", "PROG-B-1"),
          "schedule/1.json does not hold B after failed move");
    check(hasTitle(root + "/channels/schedule/2.json", "PROG-B-1"),
          "schedule/2.json still holds B after failed move");
    check(!hasTitle(root + "/channels/schedule/2.json", "PROG-A-1"),
          "schedule/2.json does not hold A after failed move");

    QString n1, n2;
    indexPair(root, &n1, &n2);
    checkStr(n1, QStringLiteral("A"), "index still maps 1 -> A after failed move");
    checkStr(n2, QStringLiteral("B"), "index still maps 2 -> B after failed move");

    checkStr(servedTitle(b, 1), QStringLiteral("PROG-A-1"),
             "channel 1 still serves its own programme A after failed move");
    checkStr(servedTitle(b, 2), QStringLiteral("PROG-B-1"),
             "channel 2 still serves its own programme B after failed move");
}

void runHealthyMoveControl() {
    section("Move channel: healthy move swaps schedules, updates the index, invalidates the cache");

    QTemporaryDir dataRoot, appRoot;
    const QString root = dataRoot.path();
    const qint64 now  = nowEpochMs();

    writeChannelsIndex(root);

    // Two byte-distinct schedules.
    const QString sched1 = sentinelSchedule(1, "PROG-A-1", now);
    const QString sched2 = sentinelSchedule(2, "PROG-B-1", now);
    const QString p1 = root + "/channels/schedule/1.json";
    const QString p2 = root + "/channels/schedule/2.json";
    writeFile(p1, sched1.toUtf8());
    writeFile(p2, sched2.toUtf8());

    // The schedule cache is keyed on the file's mtime. Force both files to the
    // SAME mtime so a stale entry can never be papers-over by an mtime change:
    // after the swap, without invalidateCache() the served-programme check
    // below would read the old bytes and FAIL. This makes the invalidation
    // observable (the move must evict both entries).
    const QDateTime shared = QDateTime::fromSecsSinceEpoch(1600000000LL, QTimeZone::UTC);
    {
        QFile f1(p1), f2(p2);
        if (f1.open(QIODevice::ReadOnly))
            f1.setFileTime(shared, QFileDevice::FileModificationTime);
        if (f2.open(QIODevice::ReadOnly))
            f2.setFileTime(shared, QFileDevice::FileModificationTime);
    }
    // Precondition for the invalidation observable: identical mtimes.
    check(QFileInfo(p1).lastModified() == QFileInfo(p2).lastModified(),
          "both schedule files forced to the same mtime (invalidation probe precondition)");

    VirtualChannelsBackend b(appRoot.path(), root, nullptr);

    // Warm the cache for BOTH numbers so a stale entry could serve.
    checkStr(servedTitle(b, 1), QStringLiteral("PROG-A-1"), "warm cache: channel 1 serves A");
    checkStr(servedTitle(b, 2), QStringLiteral("PROG-B-1"), "warm cache: channel 2 serves B");

    check(b.move_channel(2, -1) == true,
          "C1: move_channel(2,-1) succeeds with a writable index");

    // Schedule bytes swapped to the new numbers.
    check(hasTitle(p1, "PROG-B-1") && hasTitle(p2, "PROG-A-1"),
          "C1: schedule files swapped to the new numbers");
    QString n1, n2;
    indexPair(root, &n1, &n2);
    checkStr(n1, QStringLiteral("B"), "C1: index swapped — position 1 = B");
    checkStr(n2, QStringLiteral("A"), "C1: index swapped — position 2 = A");

    // The cache was warmed; because both files share one mtime, only an actual
    // invalidateCache() on the two moved numbers lets this pass.
    checkStr(servedTitle(b, 1), QStringLiteral("PROG-B-1"),
             "C1: after the move, channel 1 serves B (cache invalidated, not stale)");
    checkStr(servedTitle(b, 2), QStringLiteral("PROG-A-1"),
             "C1: after the move, channel 2 serves A (cache invalidated, not stale)");
}

} // namespace

int runMoveChannelRollbackTests() {
    runFaultArm();
    runHealthyMoveControl();
    return 0;
}
