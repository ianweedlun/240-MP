// Two-sided gate for JSONSTATE-READ-QUARANTINE-AMPLIFY-01.
//
// RED arm: the three pre-fix functions verbatim from pin
//   7703a5e9449113603af84848248f8e4b509b3127:src/util/JsonStateFile.h
//   (red_extract.inc, sha256 dfeedac6672853cc307ef3f874cca5077d40371a5fd453d958d00abcfe3464a5).
// GREEN arm: the product header under test, src/util/JsonStateFile.h.
//
// Both arms share the same supporting types. The RED arm is the permanent
// negative control: it must fail the bounded gate at every fixture size while
// the GREEN arm passes, or the orchestrator reports INCONCLUSIVE and ctest
// fails. Fixtures are generated at runtime by driver.py, never checked in.

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QString>
#include <QTimer>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <thread>
#include <vector>

#include <unistd.h>

#include "util/JsonStateFile.h"

namespace red {
using namespace jsonstate;
#include "red_extract.inc"
} // namespace red

// ---------- probe plumbing ----------
static double nowMs()
{
    using clock = std::chrono::steady_clock;
    const auto d = clock::now().time_since_epoch();
    return std::chrono::duration<double, std::milli>(d).count();
}

static long rssBytes()
{
    std::ifstream f("/proc/self/statm");
    long total = 0, resident = 0;
    if (!(f >> total >> resident))
        return 0;
    return resident * static_cast<long>(sysconf(_SC_PAGESIZE));
}

static qint64 quarantineBytes(const QString &path)
{
    const QString primary = jsonstate::quarantinePathFor(path);
    qint64 sum = 0;
    if (QFileInfo::exists(primary))
        sum += QFileInfo(primary).size();
    const QFileInfo fi(primary);
    QDir dir(fi.absolutePath());
    for (const QString &name : dir.entryList(
             {fi.fileName() + QLatin1Char('.') + QLatin1String("*")}, QDir::Files)) {
        sum += QFileInfo(dir.filePath(name)).size();
    }
    return sum;
}

static void clearQuarantine(const QString &path)
{
    const QString primary = jsonstate::quarantinePathFor(path);
    QFile::remove(primary);
    const QFileInfo fi(primary);
    QDir dir(fi.absolutePath());
    for (const QString &name : dir.entryList(
             {fi.fileName() + QLatin1Char('.') + QLatin1String("*")}, QDir::Files)) {
        QFile::remove(dir.filePath(name));
    }
}

static void spin(int ms)
{
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}

static bool isRed(const QString &arm) { return arm == QLatin1String("red"); }

static jsonstate::LoadResult doLoad(const QString &arm, const QString &path)
{
    return isRed(arm) ? red::load(path) : jsonstate::load(path);
}

static QString doRecover(const QString &arm, const QByteArray &raw, const QString &key)
{
    return isRed(arm) ? red::recoverStringField(raw, key)
                      : jsonstate::recoverStringField(raw, key);
}

static void emitVerdict(const QString &arm, const QString &caseName, bool pass,
                        const QString &extra)
{
    std::printf("VERDICT %s %s %s %s\n", qPrintable(arm), qPrintable(caseName),
                pass ? "PASS" : "FAIL", qPrintable(extra));
    std::fflush(stdout);
}

static int oversizeCase(const QString &arm, const QString &path, qint64 expectedSize)
{
    clearQuarantine(path);

    std::vector<double> beats;
    QTimer hb;
    hb.setInterval(20);
    QObject::connect(&hb, &QTimer::timeout, [&beats]() { beats.push_back(nowMs()); });
    hb.start();
    spin(120); // establish baseline heartbeats

    std::atomic<bool> stop{false};
    std::atomic<long> peak{0};
    std::thread sampler([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            const long r = rssBytes();
            long p = peak.load(std::memory_order_relaxed);
            while (r > p && !peak.compare_exchange_weak(p, r, std::memory_order_relaxed)) {}
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    const long baseline = rssBytes();

    QElapsedTimer wall;
    wall.start();
    const double loadStart = nowMs();
    const jsonstate::LoadResult lr = doLoad(arm, path);
    const QString recovered = doRecover(arm, lr.raw, QStringLiteral("deviceId"));
    const double loadEnd = nowMs();
    const qint64 wallMs = wall.elapsed();

    stop.store(true, std::memory_order_relaxed);
    sampler.join();
    const long rssDelta = peak.load(std::memory_order_relaxed) - baseline;

    spin(120); // measure recovery heartbeats
    hb.stop();

    // No Qt timer callback can land on a thread blocked inside load()/recover().
    double maxGap = loadEnd - loadStart;
    for (size_t i = 1; i < beats.size(); ++i)
        if (beats[i] - beats[i - 1] > maxGap)
            maxGap = beats[i] - beats[i - 1];

    const qint64 qBytes = quarantineBytes(path);
    // RED (pre-fix readAll) must FAIL the bounded gate: raw overshoots the
    // budget and RSS/gaps blow up. GREEN (fixed) classifies oversize as
    // ReadError and leaves the file byte-for-byte intact with no quarantine.
    bool pass = false;
    if (isRed(arm)) {
        pass = lr.status == jsonstate::Status::ParseError &&
               lr.quarantined() &&
               lr.raw.size() <= jsonstate::READ_BUDGET &&
               qBytes <= jsonstate::READ_BUDGET + 256 &&
               rssDelta <= 24L * 1024 * 1024 && maxGap <= 60.0 &&
               recovered == QLatin1String("recoverable-device-id");
    } else {
        const bool intact = QFileInfo::exists(path) &&
                            QFileInfo(path).size() == expectedSize;
        pass = lr.status == jsonstate::Status::ReadError &&
               !lr.quarantined() &&
               lr.raw.isEmpty() &&
               qBytes == 0 &&
               intact &&
               rssDelta <= 24L * 1024 * 1024 && maxGap <= 60.0 &&
               recovered.isEmpty();
    }

    const QString extra = QStringLiteral(
        "status=%1 qbytes=%2 rssdelta=%3 gapms=%4 wallms=%5 size=%6 recovered=%7 beats=%8")
        .arg(jsonstate::statusText(lr.status))
        .arg(qBytes)
        .arg(rssDelta)
        .arg(maxGap, 0, 'f', 1)
        .arg(wallMs)
        .arg(expectedSize)
        .arg(recovered)
        .arg(static_cast<int>(beats.size()));
    emitVerdict(arm, QLatin1String("oversize"), pass, extra);
    return pass ? 0 : 1;
}

static int controlCase(const QString &arm, const QString &name, const QString &path)
{
    bool pass = false;
    QString detail;

    if (name == QLatin1String("valid")) {
        clearQuarantine(path);
        QFile::remove(path);
        QJsonObject seed;
        seed.insert(QStringLiteral("deviceId"), QStringLiteral("valid-id"));
        seed.insert(QStringLiteral("n"), 1);
        pass = jsonstate::save(path, seed, jsonstate::SaveMode::Routine).ok;
        const jsonstate::LoadResult lr = doLoad(arm, path);
        pass = pass && lr.status == jsonstate::Status::Valid &&
               lr.object.value(QStringLiteral("deviceId")).toString() == QLatin1String("valid-id");
        pass = pass && jsonstate::save(path, lr.object, jsonstate::SaveMode::Routine).ok;
        const jsonstate::LoadResult again = doLoad(arm, path);
        pass = pass && again.status == jsonstate::Status::Valid &&
               again.object.value(QStringLiteral("deviceId")).toString() == QLatin1String("valid-id");
        detail = QStringLiteral("status=%1 roundtrip=2").arg(jsonstate::statusText(again.status));
    } else if (name == QLatin1String("corrupt")) {
        clearQuarantine(path);
        QFile f(path);
        const QByteArray bytes = "{\"deviceId\":\"small-corrupt-id\"!!!";
        pass = f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size();
        f.close();
        const jsonstate::LoadResult lr = doLoad(arm, path);
        const bool qOk = QFileInfo::exists(jsonstate::quarantinePathFor(path)) &&
                         QFileInfo(jsonstate::quarantinePathFor(path)).size() == bytes.size();
        const auto refused = jsonstate::save(path, QJsonObject{}, jsonstate::SaveMode::Routine);
        pass = pass && lr.status == jsonstate::Status::ParseError && qOk &&
               !lr.allowsRoutineSave() && refused.refusedByQuarantine && !refused.ok &&
               doRecover(arm, lr.raw, QStringLiteral("deviceId")) == QLatin1String("small-corrupt-id");
        detail = QStringLiteral("status=%1 qbytes=%2 refused=%3")
                     .arg(jsonstate::statusText(lr.status))
                     .arg(quarantineBytes(path))
                     .arg(refused.refusedByQuarantine);
    } else if (name == QLatin1String("explicit")) {
        clearQuarantine(path);
        QFile f(path);
        const QByteArray bytes = "{\"deviceId\":\"old-id\"!!!";
        pass = f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size();
        f.close();
        const jsonstate::LoadResult lr = doLoad(arm, path);
        QJsonObject replacement;
        replacement.insert(QStringLiteral("deviceId"), QStringLiteral("new-id"));
        const bool saved = jsonstate::save(path, replacement, jsonstate::SaveMode::Explicit).ok;
        QFile::remove(jsonstate::quarantinePathFor(path)); // mirrors JellyfinBackend
        const jsonstate::LoadResult after = doLoad(arm, path);
        pass = pass && lr.status == jsonstate::Status::ParseError && saved &&
               after.status == jsonstate::Status::Valid &&
               after.object.value(QStringLiteral("deviceId")).toString() == QLatin1String("new-id");
        detail = QStringLiteral("status=%1 saved=%2").arg(jsonstate::statusText(after.status)).arg(saved);
    } else if (name == QLatin1String("missing")) {
        clearQuarantine(path);
        QFile::remove(path);
        const jsonstate::LoadResult lr = doLoad(arm, path);
        QJsonObject seed;
        seed.insert(QStringLiteral("deviceId"), QStringLiteral("fresh-id"));
        const bool saved = jsonstate::save(path, seed, jsonstate::SaveMode::Routine).ok;
        const jsonstate::LoadResult after = doLoad(arm, path);
        pass = lr.status == jsonstate::Status::Missing && lr.allowsRoutineSave() &&
               saved && after.status == jsonstate::Status::Valid;
        detail = QStringLiteral("status=%1 saved=%2").arg(jsonstate::statusText(lr.status)).arg(saved);
    } else if (name == QLatin1String("readerror")) {
        clearQuarantine(path);
        QFile::remove(path);
        QFile f(path);
        const QByteArray bytes = "{\"deviceId\":\"unreadable\"}";
        bool made = f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size();
        f.close();
        QFile::setPermissions(path, QFileDevice::Permissions{}); // 000: open(ReadOnly) must fail
        const jsonstate::LoadResult lr = doLoad(arm, path);
        pass = made && lr.status == jsonstate::Status::ReadError && lr.raw.isEmpty() &&
               !QFileInfo::exists(jsonstate::quarantinePathFor(path)) && !lr.allowsRoutineSave();
        QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        QFile::remove(path);
        detail = QStringLiteral("status=%1").arg(jsonstate::statusText(lr.status));
    } else if (name == QLatin1String("repeat")) {
        clearQuarantine(path);
        QFile f(path);
        const QByteArray bytes = "{\"deviceId\":\"second-incident\"!!!";
        bool made = f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size();
        f.close();
        const QByteArray sentinel = "FIRST-INCIDENT-SENTINEL";
        QFile q(jsonstate::quarantinePathFor(path));
        bool seeded = q.open(QIODevice::WriteOnly) && q.write(sentinel) == sentinel.size();
        q.close();
        const jsonstate::LoadResult lr = doLoad(arm, path);
        const QFileInfo primary(jsonstate::quarantinePathFor(path));
        QDir dir(primary.absolutePath());
        const QStringList siblings = dir.entryList(
            {primary.fileName() + QLatin1Char('.') + QLatin1String("*")}, QDir::Files);
        bool primaryIntact = false;
        QFile check(jsonstate::quarantinePathFor(path));
        if (check.open(QIODevice::ReadOnly))
            primaryIntact = check.readAll() == sentinel;
        check.close();
        pass = made && seeded && lr.status == jsonstate::Status::ParseError &&
               primaryIntact && siblings.size() == 1;
        detail = QStringLiteral("status=%1 primary_intact=%2 siblings=%3")
                     .arg(jsonstate::statusText(lr.status)).arg(primaryIntact).arg(siblings.size());
    } else {
        detail = QStringLiteral("unknown-case");
    }

    emitVerdict(arm, name, pass, detail);
    return pass ? 0 : 1;
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc < 4) {
        std::fprintf(stderr, "usage: probe <red|green> <oversize|control:name> <path> [size]\n");
        return 2;
    }
    const QString arm = QString::fromLocal8Bit(argv[1]);
    const QString mode = QString::fromLocal8Bit(argv[2]);
    const QString path = QString::fromLocal8Bit(argv[3]);
    if (arm != QLatin1String("red") && arm != QLatin1String("green")) {
        std::fprintf(stderr, "bad arm: %s\n", qPrintable(arm));
        return 2;
    }
    if (mode == QLatin1String("oversize")) {
        if (argc < 5)
            return 2;
        return oversizeCase(arm, path, QByteArray(argv[4]).toLongLong());
    }
    if (mode.startsWith(QLatin1String("control:")))
        return controlCase(arm, mode.mid(8), path);

    std::fprintf(stderr, "bad mode: %s\n", qPrintable(mode));
    return 2;
}
