#include "MediaServerSource.h"

#include <QCoreApplication>
#include <QVariantMap>

#include <cstdio>
#include <string>

#include "cases.h"

// The real product TU leaves airedAtMs to ScheduleGenerator.cpp; this gate only
// exercises itemToMedia, so a zero stub keeps the link QtCore-only.
namespace vchan { qint64 airedAtMs(const QString &, const QVariant &) { return 0; } }

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc < 2) { std::fprintf(stderr, "usage: green_driver <case>\n"); return 2; }
    const std::string c = argv[1];

    QVariantMap m;
    gate::buildCase(c, m);
    if (!m.contains(QStringLiteral("itemId")) && c != "missing_key") {
        std::fprintf(stderr, "unknown case: %s\n", argv[1]);
        return 2;
    }

    vchan::MediaItem out;
    const bool ok = vchan::MediaServerSource::itemToMedia(m, vchan::SlotSource::Plex, &out);
    std::printf("CASE %s RET %d DUR %lld\n", c.c_str(), ok ? 1 : 0,
                (long long)out.durMs);
    return 0;
}
