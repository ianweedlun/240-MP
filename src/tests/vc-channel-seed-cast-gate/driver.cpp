// Two-sided driver for VC-CHANNEL-SEED-CAST-UB-01. Both arms compile this file
// verbatim; only gate_seed.h differs:
//   GREEN -> the shipped vchan::sanitizedSeed() linked from the product objects
//   RED   -> the sha256-pinned pre-fix quint32 cast
// Every case is an explicit assertion with the observed value in its message.
#include <gate_seed.h>
#include <cases.h>

#include "ScheduleGenerator.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <QTemporaryDir>

#include <cmath>
#include <cstdio>
#include <random>

namespace {

int g_checks = 0;
int g_failed = 0;

void checkEq(quint64 got, quint64 want, const char *name, const char *what)
{
    ++g_checks;
    if (got != want) {
        ++g_failed;
        std::printf("  FAIL  %s %s: got %llu, want %llu\n", name, what,
                    (unsigned long long)got, (unsigned long long)want);
    }
}

#ifdef SEEDGATE_GREEN
void check(bool ok, const char *name, const char *what)
{
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("  FAIL  %s %s\n", name, what);
    }
}
#endif

bool jsonRepresentable(const QJsonValue &v)
{
    if (!v.isDouble())
        return v.type() != QJsonValue::Undefined; // strings and null round-trip
    const double d = v.toDouble();
    return std::isfinite(d);
}

// The on-disk arm writes channels.json into a throwaway dataRoot and re-reads
// it, so nothing here can touch a real user profile.
void runDiskArm(const QString &dataRoot)
{
    const QString dir = dataRoot + QStringLiteral("/channels");
    if (!QDir().mkpath(dir)) {
        std::printf("  FAIL  could not create temp channels dir\n");
        ++g_failed;
        return;
    }
    const QString path = dir + QStringLiteral("/channels.json");

    for (int i = 0; i < seedgate::caseCount(); ++i) {
        const seedgate::Case &c = seedgate::cases()[i];
        if (!jsonRepresentable(c.input))
            continue; // Qt refuses to serialise NaN/inf; covered in-memory above

        QJsonObject channel;
        channel[QStringLiteral("number")] = int(c.fallback);
        channel[QStringLiteral("name")] = QStringLiteral("seed gate");
        if (c.input.type() != QJsonValue::Undefined)
            channel[QStringLiteral("seed")] = c.input;
        QJsonArray channels;
        channels.append(channel);
        QJsonObject root;
        root[QStringLiteral("channels")] = channels;

        QFile out(path);
        if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            std::printf("  FAIL  %s disk: cannot write channels.json\n", c.name);
            ++g_failed;
            continue;
        }
        out.write(QJsonDocument(root).toJson());
        out.close();

        QFile in(path);
        if (!in.open(QIODevice::ReadOnly)) {
            std::printf("  FAIL  %s disk: cannot read channels.json\n", c.name);
            ++g_failed;
            continue;
        }
        const QJsonObject reread = QJsonDocument::fromJson(in.readAll()).object();
        in.close();
        const QJsonValue persistedSeed =
            reread.value(QStringLiteral("channels")).toArray().first().toObject()
                 .value(QStringLiteral("seed"));
        const quint32 got = armSeed(persistedSeed, c.fallback);
        std::printf("  %s disk seed=%u (want %u)\n", c.name, got, c.wantSeed);
        checkEq(got, c.wantSeed, c.name, "disk seed");
    }
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);

    QTemporaryDir temp;
    if (!temp.isValid()) {
        std::printf("FATAL: could not create a temporary dataRoot\n");
        return 2;
    }

    for (int i = 0; i < seedgate::caseCount(); ++i) {
        const seedgate::Case &c = seedgate::cases()[i];

        // 1. The parser itself.
        const quint32 seed = armSeed(c.input, c.fallback);
        std::printf("%s seed=%u (want %u)\n", c.name, seed, c.wantSeed);
        checkEq(seed, c.wantSeed, c.name, "seed");

        // 2. Downstream effect: the exact seed std::mt19937 is built from in
        //    ScheduleGenerator.cpp:234. Reference draws are in cases.h.
        const quint64 draw = quint64(std::mt19937(seed)());
        std::printf("  %s mt19937 first draw=%llu (want %llu)\n", c.name,
                    (unsigned long long)draw, (unsigned long long)c.wantFirstDraw);
        checkEq(draw, c.wantFirstDraw, c.name, "mt19937 first draw");

        // 3. Persistence: the write-back at ScheduleGenerator.cpp:861 is
        //    root["seed"] = double(def.seed); reload it through the parser.
        //    GREEN only: the RED arm deliberately links no product objects.
#ifdef SEEDGATE_GREEN
        if (c.wantPersist) {
            vchan::ChannelDef def;
            def.number = int(c.fallback);
            def.name = QStringLiteral("seed gate");
            def.seed = seed;
            const QJsonObject written =
                QJsonDocument::fromJson(
                    vchan::serializeSchedule(def, 0, QVector<vchan::Slot>{}))
                    .object();
            const QJsonValue stored = written.value(QStringLiteral("seed"));
            check(stored.isDouble(), c.name, "persisted seed is a JSON double");
            checkEq(quint64(stored.toDouble(-1.0)), quint64(seed),
                    c.name, "persisted double(def.seed)");
            const quint32 reloaded = armSeed(stored, c.fallback);
            checkEq(reloaded, seed, c.name, "seed after reload");
        }
#endif
    }

    runDiskArm(temp.path());

    std::printf("\n%d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
