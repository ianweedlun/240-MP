// RED driver: one case per process (UBSan dedups per source location), so the
// oracle can attribute each stderr diagnostic to a single case.
#include "gate_shim.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QSet>
#include <QStringList>

#include <cstdio>
#include <cstring>
#include <string>

namespace {

void runCase(const char *name, qint64 now)
{
    gate::Result r;
    r.name = name;
    const QByteArray fixture = gate::fixtureFor(name, now);
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(fixture, &pe);
    r.parseError = pe.error;
    if (pe.error != QJsonParseError::NoError || !doc.isArray()
            || doc.array().isEmpty()) {
        gate::emitResult(r);
        return;
    }

    GateState s;
    s.vid = QString::fromLatin1(name);
    s.o = doc.array().first().toObject();
    s.loadBlock();
    r.loaded = s.m_sponsorFetchedAt.value(s.vid);
    s.restampBlock();
    r.stamp = s.m_sponsorFetchedAt.value(s.vid);

    const qint64 later = now + ytsb::kSuccessTtlMs + gate::kDayMs;
    r.freshNow   = !ytsb::successStale(r.stamp, now)   ? 1 : 0;
    r.freshLater = !ytsb::successStale(r.stamp, later) ? 1 : 0;

    const QStringList picked = ytsb::idleSelect(
        {s.vid}, s.m_sponsorFetchedAt, {s.vid}, {}, {},
        later, gate::kIdleCap);
    r.idleLater = picked.contains(s.vid) ? 1 : 0;

    s.saveBlock();
    QJsonArray saved;
    saved.append(s.e);
    const QByteArray savedJson = QJsonDocument(saved).toJson(QJsonDocument::Compact);
    gate::emitSaved(name, savedJson);

    QJsonParseError reloadError;
    const QJsonDocument reloaded = QJsonDocument::fromJson(savedJson, &reloadError);
    qlonglong roundTripStamp = -1;
    if (reloadError.error == QJsonParseError::NoError && reloaded.isArray()
            && !reloaded.array().isEmpty()) {
        GateState s2;
        s2.vid = s.vid;
        s2.o = reloaded.array().first().toObject();
        s2.loadBlock();
        roundTripStamp = s2.m_sponsorFetchedAt.value(s.vid);
    }
    r.roundTrip = (roundTripStamp == r.stamp) ? 1 : 0;
    gate::emitResult(r);
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    g_now = QDateTime::currentMSecsSinceEpoch();

    if (argc > 1 && std::strcmp(argv[1], "--guard") == 0) {
        runCase("guard_nan", g_now);
        runCase("guard_inf", g_now);
        return 0;
    }

    const char *filter = argc > 1 ? argv[1] : nullptr;
    for (const char *name : gate::kCaseNames) {
        if (filter && std::strcmp(name, filter) != 0)
            continue;
        runCase(name, g_now);
    }
    return 0;
}
