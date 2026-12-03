// Two-sided gate driver for YT-RSS-FEED-UNBOUNDED-01.
//
// Both arm binaries compile this file VERBATIM. The ONLY difference is which
// "rss_parse.inc" lands on the include path:
//   RED   -> red/rss_parse.inc  (sha256-pinned verbatim pre-fix blocks)
//   GREEN -> build-generated include extracted from the shipped product
//            YouTubeBackend.cpp by extract_rss_parse.py
//
// The gate is Qt6Core-only and compiles with plain g++ -O2 (see README.md).
// Compile with -fno-sanitize=address,undefined so a sanitized parent config
// cannot distort the RSS/timing measurements.
#include <QByteArray>
#include <QCoreApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QLatin1String>
#include <QString>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QXmlStreamReader>

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <string>

#if defined(__linux__)
#include <unistd.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#endif

#include "rss_parse.inc"

// Resident set in KiB. Linux uses /proc/self/statm with the real page size;
// macOS uses the mach resident_size proxy. Returning 0 means "unsupported",
// which makes the orchestrator skip (never fake) the RSS-band assertion.
static long rssKb()
{
#if defined(__linux__)
    std::ifstream st("/proc/self/statm");
    long total = 0, resident = 0;
    if (!(st >> total >> resident))
        return 0;
    const long page = ::sysconf(_SC_PAGESIZE);
    return resident * (page > 0 ? page : 4096) / 1024;
#elif defined(__APPLE__)
    mach_task_basic_info info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS)
        return 0;
    return static_cast<long>(info.resident_size / 1024);
#else
    return 0;
#endif
}

// Deterministic, generated on the fly: no 14 MB blob is carried in CI.
// mode 0 = plain, 2 = duplicate videoIds (i % 3), 3 = foreign media:title
// placed before the atom title.
static QByteArray buildFeed(int n, int mode)
{
    QString xml;
    xml.reserve(static_cast<qsizetype>(n) * 200 + 256);
    xml += QStringLiteral("<feed xmlns=\"http://www.w3.org/2005/Atom\"><title>Probe Channel</title>");
    for (int i = 0; i < n; ++i) {
        const QString id = (mode == 2) ? QStringLiteral("d%1").arg(i % 3)
                                       : QStringLiteral("vid%1").arg(i);
        xml += QStringLiteral("<entry><videoId>") + id + QStringLiteral("</videoId>");
        if (mode == 3) {
            xml += QStringLiteral("<media:group xmlns:media=\"http://search.yahoo.com/mrss/\">"
                                  "<media:title>FOREIGN</media:title></media:group>");
            xml += QStringLiteral("<title>CORRECT</title>");
        } else {
            xml += QStringLiteral("<title>Correct%1</title>").arg(i);
        }
        xml += QStringLiteral("<published>2026-01-01T00:00:00Z</published>");
        if ((i & 1) == 0)
            xml += QStringLiteral("<link rel=\"alternate\" href=\"https://www.youtube.com/shorts/")
                   + id + QStringLiteral("\"/>");
        else
            xml += QStringLiteral("<link rel=\"alternate\" href=\"https://www.youtube.com/watch?v=")
                   + id + QStringLiteral("\"/>");
        xml += QStringLiteral("</entry>");
    }
    xml += QStringLiteral("</feed>");
    return xml.toUtf8();
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const std::string arm = argc > 1 ? argv[1] : "red";
    const std::string cas = argc > 2 ? argv[2] : "small";
    int n = argc > 3 ? std::atoi(argv[3]) : 8;

    QByteArray data;
    if (cas == "small") { n = 8; data = buildFeed(n, 0); }
    else if (cas == "empty") { n = 0; data = buildFeed(0, 0); }
    else if (cas == "namespace") { n = 1; data = buildFeed(1, 3); }
    else if (cas == "dupes") { n = 8; data = buildFeed(8, 2); }
    else if (cas == "large") { data = buildFeed(n, 0); }
    else if (cas == "malformed") {
        n = 1;
        data = QByteArray("<feed xmlns=\"http://www.w3.org/2005/Atom\"><title>Probe Channel</title>"
                          "<entry><videoId>broken");
    } else {
        std::fprintf(stderr, "unknown case: %s\n", cas.c_str());
        return 2;
    }

    const long rss0 = rssKb();
    QString channelName;
    QVariantList videos;
    QElapsedTimer timer;
    timer.start();
    const bool ok = parseRssFeed(data, QStringLiteral("UCprobe"), &channelName, &videos);
    const qint64 elapsed = timer.elapsed();
    const long rss1 = rssKb();

    std::string ids;
    ids.reserve(static_cast<std::size_t>(videos.size()) * 8);
    for (const QVariant &v : videos)
        ids += v.toMap().value(QStringLiteral("videoId")).toString().toStdString() + '|';
    const std::size_t sig = std::hash<std::string>{}(ids);

    std::string firstTitle;
    if (!videos.isEmpty())
        firstTitle = videos.first().toMap().value(QStringLiteral("title")).toString().toStdString();
    const std::string shortIds = (videos.size() <= 16) ? ids : std::string("<suppressed>");

    std::printf("{\"arm\":\"%s\",\"case\":\"%s\",\"n\":%d,\"feed_bytes\":%d,\"ok\":%d,"
                "\"videos\":%d,\"elapsed_ms\":%lld,\"rss_before_kb\":%ld,\"rss_after_kb\":%ld,"
                "\"rss_delta_kb\":%ld,\"row_sig\":%zu,\"first_title\":\"%s\",\"name\":\"%s\","
                "\"row_ids\":\"%s\"}\n",
                arm.c_str(), cas.c_str(), n, int(data.size()), int(ok), int(videos.size()),
                static_cast<long long>(elapsed), rss0, rss1, rss1 - rss0, sig,
                firstTitle.c_str(), channelName.toStdString().c_str(), shortIds.c_str());
    return 0;
}
