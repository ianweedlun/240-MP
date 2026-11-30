// GREEN driver: compiles the REAL product YouTubeBackend.cpp + resolver and
// drives the real consumers. All Qt headers precede the private-access seam so
// the define only relaxes the backend header (no layout change), mirroring
// YouTubeSponsorPersistenceTest.cpp:30-32.
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "cases.h"

#define private public
#include "../../YouTubeBackend.h"
#undef private

namespace {

void runCase(const char *name, qint64 now, const QString &dataRoot)
{
    gate::Result r;
    r.name = name;
    const QString vid = QString::fromLatin1(name);
    const QByteArray fixture = gate::fixtureFor(name, now);

    const QString path = dataRoot + QStringLiteral("/youtube_sponsor.json");
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        std::fprintf(stderr, "cannot seed fixture for %s\n", name);
        return;
    }
    f.write(fixture);
    f.close();

    YouTubeBackend b(QString(), dataRoot);
    int ready = 0;
    QObject::connect(&b, &YouTubeBackend::sponsorReady, &b,
                     [&](const QString &v) { if (v == vid) ++ready; });

    b.ensureSponsorCacheLoaded();
    // GREEN can only observe the value after the product's own <= 0 restamp;
    // rejection of a corrupt stamp is proven by the verdict and saved bytes,
    // not by reading the pre-restamp intermediate.
    r.loaded = b.m_sponsorFetchedAt.value(vid);
    r.stamp = r.loaded;

    const qint64 later = now + ytsb::kSuccessTtlMs + gate::kDayMs;
    r.freshNow   = !ytsb::successStale(r.stamp, now)   ? 1 : 0;
    r.freshLater = !ytsb::successStale(r.stamp, later) ? 1 : 0;

    const QStringList picked = b.idleCandidates({vid}, later);
    r.idleLater = picked.contains(vid) ? 1 : 0;

    if (r.freshNow && !gate::deferForeground(name)) {
        b.requestSponsorSegments(vid);
        r.readySignals = ready;
    }

    b.saveSponsorCache();
    QByteArray savedJson;
    QFile sf(path);
    if (sf.open(QIODevice::ReadOnly))
        savedJson = sf.readAll();
    gate::emitSaved(name, savedJson);

    QJsonParseError reloadError;
    const QJsonDocument reloaded = QJsonDocument::fromJson(savedJson, &reloadError);
    if (reloadError.error == QJsonParseError::NoError && reloaded.isArray()
            && !reloaded.array().isEmpty()) {
        const QJsonValue v = reloaded.array().first().toObject()
                                 .value(QStringLiteral("fetchedAt"));
        if (v.isDouble()
                && std::fabs(v.toDouble(0) - double(r.stamp)) < 0.5)
            r.roundTrip = 1;
    }
    gate::emitResult(r);
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QTemporaryDir dir;
    if (!dir.isValid()) {
        std::fprintf(stderr, "cannot create temporary data root\n");
        return 2;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();

    if (argc > 1 && std::strcmp(argv[1], "--guard") == 0) {
        for (const char *name : {"guard_nan", "guard_inf"}) {
            gate::Result r;
            r.name = name;
            const QByteArray fixture = gate::fixtureFor(name, now);
            QJsonParseError pe;
            QJsonDocument::fromJson(fixture, &pe);
            r.parseError = pe.error;
            gate::emitResult(r);
        }
        return 0;
    }

    const char *filter = argc > 1 ? argv[1] : nullptr;
    for (const char *name : gate::kCaseNames) {
        if (filter && std::strcmp(name, filter) != 0)
            continue;
        runCase(name, now, dir.path());
    }
    return 0;
}
