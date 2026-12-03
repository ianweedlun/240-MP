// YT-NEGATIVE-CACHE-TTL-OVERFLOW-01 — checked-in two-sided gate driver.
//
// Both arms compile this file VERBATIM. The ONLY difference is the include
// path for "YtNegativeCache.h":
//   RED   -> src/tests/yt-negative-cache-poison-gate/red/YtNegativeCache.h
//            (sha256-pinned verbatim shipped header, 97a5c6cc...)
//   GREEN -> src/util/YtNegativeCache.h  (the shipped product header)
//
// The namespaces are identical (ytneg) in both arms, so include-path
// selection is the only compile-time variation. The caller picks a case by
// name; each (arm, case) runs as its own subprocess so a sanitizer abort maps
// to exactly one case. Every case emits one machine-parseable line; a
// UBSan/ASan hit aborts before that line and returns a nonzero exit.
//
// The orchestrator (run_yt_negative_cache_poison_gate.py) asserts the
// two-sided contract. Deleting/reverting the fix in the product header turns
// GREEN red; replacing the red fixture with fixed text fails the integrity
// check.
#include "YtNegativeCache.h"

#include <QCoreApplication>
#include <QJsonObject>
#include <QString>

#include <cstdio>
#include <sys/resource.h>

namespace {

qint64 rssKb()
{
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    return ru.ru_maxrss; // KB on Linux
}

// Build the cache entry for one case. now is the fixed clock reference so
// every arm and every build sees byte-identical inputs.
void buildEntry(QJsonObject &e, const char *caseName, qint64 now)
{
    const QString name = QString::fromLocal8Bit(caseName);
    // Corner/huge stamps: 2^63 - 2^10 is a finite double representable in a
    // qint64, so `failedAt + TTL` overflows the signed add (RED defect #1);
    // 1e308 trips the float->qint64 cast itself (RED defect #2).
    if (name == QLatin1String("wrap"))
        e.insert(QStringLiteral("failedAt"), 9223372036854774784.0);
    else if (name == QLatin1String("poison"))
        e.insert(QStringLiteral("failedAt"), 1e308);
    else if (name == QLatin1String("future"))
        e.insert(QStringLiteral("failedAt"), static_cast<double>(now) + 1000.0);
    else if (name == QLatin1String("boundary"))
        e.insert(QStringLiteral("failedAt"), static_cast<double>(now - ytneg::kNegativeCacheTtlS));
    else if (name == QLatin1String("past"))
        e.insert(QStringLiteral("failedAt"), static_cast<double>(now - 10 * ytneg::kNegativeCacheTtlS));
    else if (name == QLatin1String("missing_at"))
        ; // no failedAt key
    else
        e.insert(QStringLiteral("failedAt"), static_cast<double>(now - 10000)); // inside TTL

    if (name == QLatin1String("missing_reason"))
        e.insert(QStringLiteral("reason"), QString());
    else if (name == QLatin1String("transient"))
        e.insert(QStringLiteral("reason"), QStringLiteral("NETWORK"));
    else
        e.insert(QStringLiteral("reason"), QStringLiteral("UNPLAYABLE"));
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <arm> <case>\n", argv[0]);
        return 2;
    }
    const char *arm = argv[1];
    const char *caseName = argv[2];
    const qint64 now = 1800000000000LL;

    QJsonObject e;
    buildEntry(e, caseName, now);
    const QJsonObject cache{{QStringLiteral("vid"), e}};

    const QString cls =
        ytneg::freshFailureClass(cache, QStringLiteral("vid"), now);

    std::printf("ARM=%s CASE=%s CLASS=%s RSS_KB=%lld\n",
                arm, caseName, qPrintable(cls), (long long)rssKb());
    return 0;
}
