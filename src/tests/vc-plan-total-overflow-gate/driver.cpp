// Checked-in two-sided regression for VC-PLAN-TOTAL-OVERFLOW-01.
//
// This binary links the SHIPPED virtual-channels product objects, so it tests
// behaviour, not a paraphrase of it. Reverting either hardening hunk in the
// product tree flips a check here:
//   * DayPlan::totalMinutes() widening/saturation  -> the DIRECT arm's
//     oversized blocks wrap negative and the published value goes negative.
//   * readPlans() read-time [1,1440] clamp          -> the PERSISTED arm's
//     oversized JSON minutes are no longer clamped, so the published total
//     stops being 4320.
//
// "Published" means the value handed to QML at
// VirtualChannelsBackend::channel_plans() (plan["totalMinutes"]). The DIRECT
// arm uses the same one-line recording the product uses; the PERSISTED arm goes
// through a real backend and reads the field off channel_plans() itself.

#include "VirtualChannelsBackend.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QVariantList>
#include <QVariantMap>

#include <climits>
#include <cstdio>

namespace {

int g_checks = 0;
int g_failed = 0;

void check(bool cond, const char *what)
{
    ++g_checks;
    if (!cond) {
        ++g_failed;
        std::printf("  FAIL  %s\n", what);
    }
}

void checkEq(long long got, long long want, const char *what)
{
    ++g_checks;
    if (got != want) {
        ++g_failed;
        std::printf("  FAIL  %s (got %lld, want %lld)\n", what, got, want);
    }
}

// Mirrors VirtualChannelsBackend.cpp's channel_plans(): the field QML reads.
QVariantMap publish(const vchan::DayPlan &p)
{
    QVariantMap plan;
    plan[QStringLiteral("name")]        = p.name;
    plan[QStringLiteral("gridMinutes")] = p.gridMinutes;
    plan[QStringLiteral("totalMinutes")] = p.totalMinutes();
    return plan;
}

// A day plan built in memory, bypassing readPlans()'s clamp. This is the path
// that reaches DayPlan::totalMinutes() with raw oversized minutes.
vchan::DayPlan directPlan(std::initializer_list<int> minutes)
{
    vchan::DayPlan p;
    p.name = QStringLiteral("DIRECT");
    p.startsAtMinute = 0;
    p.days = QVector<int>{ 1, 2, 3, 4, 5 };
    for (int m : minutes) {
        vchan::PlanBlock b;
        b.minutes = m;
        p.blocks.append(b);
    }
    return p;
}

struct DirectCase {
    const char *name;
    std::initializer_list<int> minutes;
    int wantTotal;
    bool wantValid;
};

void runDirectArm()
{
    std::printf("DIRECT DAYPLAN ARM (accumulator fix)\n");
    const DirectCase cases[] = {
        // Healthy controls must not drift.
        { "healthy",  { 30, 60, 90 }, 180, true },
        { "boundary", { 1073741823, 1073741824, 0 }, INT_MAX, true },
        { "invalid",  { 0, -5, 90 }, 90, true },
        { "empty",    {}, 0, false },
        // KNOWN-BAD: oversized minutes handed straight to DayPlan must saturate
        // at INT_MAX, stay valid (not dropped) and publish a non-negative value.
        { "red",      { 715827883, 715827883, 715827883 }, INT_MAX, true },
        { "edge",     { 1073741823, 1073741824, 1 }, INT_MAX, true },
    };
    for (const DirectCase &c : cases) {
        const vchan::DayPlan p = directPlan(c.minutes);
        const int total = p.totalMinutes();
        const bool valid = p.isValid();
        const int published = publish(p).value(QStringLiteral("totalMinutes")).toInt();
        std::printf("  %s total=%d valid=%d published=%d\n",
                    c.name, total, valid ? 1 : 0, published);
        checkEq(total, c.wantTotal, c.name);
        check(valid == c.wantValid, c.name);
        checkEq(published, c.wantTotal, c.name);
        // The published consumer must never see a negative total.
        check(published >= 0, c.name);
    }
}

// A channel as it looks on disk: a hand-editable plans[] block with raw
// minutes, exactly what readPlans() is handed after a restart.
QJsonObject channelWith(const QJsonArray &plans)
{
    QJsonObject ch;
    ch[QStringLiteral("number")] = 3;
    ch[QStringLiteral("name")] = QStringLiteral("Plan gate");
    ch[QStringLiteral("plans")] = plans;
    return ch;
}

QJsonObject planWith(std::initializer_list<int> minutes)
{
    QJsonArray days;
    days.append(1);
    QJsonArray blocks;
    for (int m : minutes) {
        QJsonObject b;
        b[QStringLiteral("type")] = QStringLiteral("movie");
        b[QStringLiteral("minutes")] = m;
        blocks.append(b);
    }
    QJsonObject p;
    p[QStringLiteral("name")] = QStringLiteral("PERSISTED");
    p[QStringLiteral("days")] = days;
    p[QStringLiteral("grid_minutes")] = 30;
    p[QStringLiteral("blocks")] = blocks;
    return p;
}

void writeChannel(const QString &dataDir, const QJsonObject &channel)
{
    QJsonArray channels;
    channels.append(channel);
    QJsonObject root;
    root[QStringLiteral("channels")] = channels;
    QDir().mkpath(dataDir + QStringLiteral("/channels"));
    QFile f(dataDir + QStringLiteral("/channels/channels.json"));
    if (!f.open(QIODevice::WriteOnly))
        std::printf("  FAIL  could not open channels.json for writing\n");
    else
        f.write(QJsonDocument(root).toJson());
}

struct PersistedCase {
    const char *name;
    std::initializer_list<int> minutes;
    int wantBlocks;
    int wantMinutes;   // expected minutes of the first surviving block
    int wantTotal;
    bool wantValid;
};

void runPersistedArm(const QString &dataDir)
{
    std::printf("PERSISTED JSON ARM (read-time clamp fix)\n");
    const PersistedCase cases[] = {
        { "healthy",   { 30, 60, 90 },                3, 30,  180, true },
        { "invalid",   { 0, -5, 90 },                 1, 90,   90, true },
        { "empty",     {},                            0, 0,     0, false },
        // KNOWN-BAD: oversized persisted minutes must be clamped to 1440 each.
        // Three of them publish 4320 -- not a negative wrap, not INT_MAX, not
        // a dropped plan. Reverting the read-time clamp publishes INT_MAX here.
        { "red",       { 715827883, 715827883, 715827883 }, 3, 1440, 4320, true },
        // The third edge value is already in range, so the clamp leaves it 1.
        { "edge",      { 1073741823, 1073741824, 1 },       3, 1440, 2881, true },
    };
    for (const PersistedCase &c : cases) {
        const QJsonObject ch = channelWith(QJsonArray{ planWith(c.minutes) });

        // readPlans() is the public read path the persisted file goes through.
        const QVector<vchan::DayPlan> read = VirtualChannelsBackend::readPlans(ch);
        checkEq(read.size(), 1, c.name);
        if (read.isEmpty()) continue;
        const vchan::DayPlan &p = read.first();
        std::printf("  %s blocks=%d firstMinutes=%d total=%d valid=%d\n",
                    c.name, p.blocks.size(),
                    p.blocks.isEmpty() ? -1 : p.blocks.first().minutes,
                    p.totalMinutes(), p.isValid() ? 1 : 0);
        checkEq(p.blocks.size(), c.wantBlocks, c.name);
        if (!p.blocks.isEmpty())
            checkEq(p.blocks.first().minutes, c.wantMinutes, c.name);
        checkEq(p.totalMinutes(), c.wantTotal, c.name);
        check(p.isValid() == c.wantValid, c.name);

        // The real published field, off a real backend reading the real file.
        writeChannel(dataDir, ch);
        VirtualChannelsBackend backend(dataDir, dataDir);
        const QVariantList published = backend.channel_plans(3);
        checkEq(published.size(), 1, c.name);
        if (published.isEmpty()) continue;
        const int field = published.first().toMap()
                              .value(QStringLiteral("totalMinutes")).toInt();
        std::printf("  %s published=%d\n", c.name, field);
        checkEq(field, c.wantTotal, c.name);
        check(field >= 0, c.name);
    }
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QTemporaryDir dir;
    if (!dir.isValid()) {
        std::printf("FATAL: could not create temp dir\n");
        return 2;
    }

    runDirectArm();
    runPersistedArm(dir.path());

    std::printf("\n%d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
