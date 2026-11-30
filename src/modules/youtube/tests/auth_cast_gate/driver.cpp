// YT-AUTH-EXPIRES-CAST-UB-01 two-sided gate driver (checked in).
//
// RED  (ARM_RED): compiles the verbatim pinned pre-fix cast from
//   7703a5e:YouTubeBackend.cpp:1886 (checked-in pin_cast.inc, sha256 asserted).
// GREEN (default): guarded load, isDouble() && isfinite && 0 < d <= 9e15.
// DISC (USE_PINNED_CAST_IN_GREEN): GREEN source with the pinned pre-fix cast
//   substituted in -- the discrimination arm that must reproduce the defect.
//
// One case per process (libubsan dedups identical reports from one source
// location). No product, worktree or scratch path is referenced: all includes
// are siblings of this file, and the fixed clock makes every verdict
// deterministic.
#include <QtGlobal>
#include <QJsonObject>
#include <QJsonValue>
#include <QJsonDocument>
#include <QString>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "YtAuthGate.h"

static const qint64 FIXED_NOW = 1770000000LL;

// A numeric JSON double that is non-finite or outside the statically safe
// cast range. The GREEN decision treats such a value as expired so a garbage
// credential cannot be reported live when no refresh token is present; absent,
// non-numeric, zero and negative-finite values are the legacy "unknown TTL"
// state and keep their historical never-expired meaning.
static bool poisonedDouble(const QJsonObject &doc)
{
    const QJsonValue v = doc.value(QStringLiteral("expires"));
    if (!v.isDouble())
        return false;
    const double d = v.toDouble();
    return !std::isfinite(d) || std::fabs(d) > 9e15;
}

static QJsonObject buildDoc(const char *c)
{
    QJsonObject doc;
    if (!std::strcmp(c, "pos_overflow"))
        doc.insert(QStringLiteral("expires"), 1.7e308);
    else if (!std::strcmp(c, "neg_overflow"))
        doc.insert(QStringLiteral("expires"), -1.7e308);
    else if (!std::strcmp(c, "above_i64"))
        doc.insert(QStringLiteral("expires"), 9.3e18);
    else if (!std::strcmp(c, "fractional"))
        doc.insert(QStringLiteral("expires"), 1.5);
    else if (!std::strcmp(c, "string_type"))
        doc.insert(QStringLiteral("expires"), QStringLiteral("1.7e308"));
    else if (!std::strcmp(c, "bool_type"))
        doc.insert(QStringLiteral("expires"), true);
    else if (!std::strcmp(c, "ctrl_future"))
        doc.insert(QStringLiteral("expires"), double(FIXED_NOW + 3600));
    else if (!std::strcmp(c, "ctrl_past"))
        doc.insert(QStringLiteral("expires"), double(FIXED_NOW - 3600));
    else if (!std::strcmp(c, "ctrl_zero"))
        doc.insert(QStringLiteral("expires"), 0.0);
    else if (!std::strcmp(c, "ctrl_neg"))
        doc.insert(QStringLiteral("expires"), -5.0);
    else if (!std::strcmp(c, "boundary_cap"))
        doc.insert(QStringLiteral("expires"), 9e15);
    else if (!std::strcmp(c, "boundary_over_cap"))
        doc.insert(QStringLiteral("expires"), 9000000000000001.0);
    else if (!std::strcmp(c, "boundary_under_cap"))
        doc.insert(QStringLiteral("expires"), 8999999999999999.0);
    else if (!std::strcmp(c, "ctrl_refresh_keeps_signed_in")) {
        doc.insert(QStringLiteral("expires"), double(FIXED_NOW - 3600));
        doc.insert(QStringLiteral("refresh"), QStringLiteral("RT"));
    }
    // ctrl_missing -> empty object; ctrl_reload / ctrl_save_roundtrip / rss_loop
    // are driven from main().
    return doc;
}

// accepted: -1 = no validation exists (pinned cast); 0 = rejected; 1 = accepted.
static qint64 loadEpoch(const QJsonObject &doc, int &accepted)
{
    qint64 m_accessExpiresEpoch = 0;
#if defined(ARM_RED) || defined(USE_PINNED_CAST_IN_GREEN)
    (void)accepted;
    accepted = -1;
#include "pin_cast.inc"
#else
    accepted = 0;
    const QJsonValue v = doc.value(QStringLiteral("expires"));
    if (v.isDouble()) {
        const double d = v.toDouble();
        if (std::isfinite(d) && d > 0.0 && d <= 9e15) {
            m_accessExpiresEpoch = static_cast<qint64>(d);
            accepted = 1;
        }
    }
#endif
    return m_accessExpiresEpoch;
}

static bool usesGuard()
{
#if defined(ARM_RED) || defined(USE_PINNED_CAST_IN_GREEN)
    return false;
#else
    return true;
#endif
}

static bool sAuthLoaded = false;
static qint64 sEpoch = 0;
static int sAccepted = -1;
static bool sPoisoned = false;

static void ensureAuthLoaded(const QJsonObject &doc)
{
    if (sAuthLoaded) // mirrors YouTubeBackend::ensureAuthLoaded() mAuthLoaded guard
        return;
    sAuthLoaded = true;
    sPoisoned = poisonedDouble(doc);
    sEpoch = loadEpoch(doc, sAccepted);
}

static long rssKb()
{
    FILE *f = std::fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[256];
    long kb = -1;
    while (std::fgets(line, sizeof(line), f)) {
        if (std::strncmp(line, "VmRSS:", 6) == 0) {
            std::sscanf(line + 6, "%ld", &kb);
            break;
        }
    }
    std::fclose(f);
    return kb;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::fprintf(stderr, "usage: driver <case>\n");
        return 2;
    }
    const char *casename = argv[1];
    QJsonObject doc = buildDoc(casename);
    const char *input_type = "missing";
    if (doc.contains(QStringLiteral("expires"))) {
        const QJsonValue v = doc.value(QStringLiteral("expires"));
        if (v.isDouble()) input_type = "double";
        else if (v.isString()) input_type = "string";
        else if (v.isBool()) input_type = "bool";
        else input_type = "other";
    }

    int reload_same = 1;
    int roundtrip_same = 1;

    if (!std::strcmp(casename, "ctrl_reload")) {
        ensureAuthLoaded(buildDoc("ctrl_future"));
        const qint64 first = sEpoch;
        ensureAuthLoaded(buildDoc("ctrl_past")); // must be a no-op
        reload_same = (sEpoch == first) ? 1 : 0;
    } else if (!std::strcmp(casename, "ctrl_save_roundtrip")) {
        ensureAuthLoaded(buildDoc("ctrl_future"));
        QJsonObject saved;
        if (sEpoch > 0) // mirrors saveAuthFile(): only a positive epoch is written
            saved.insert(QStringLiteral("expires"), static_cast<double>(sEpoch));
        const QJsonObject reparsed = QJsonDocument::fromJson(
            QJsonDocument(saved).toJson(QJsonDocument::Compact)).object();
        int a2 = -1;
        const qint64 e2 = loadEpoch(reparsed, a2);
        roundtrip_same = (e2 == sEpoch) ? 1 : 0;
    } else if (!std::strcmp(casename, "rss_loop")) {
        long base = rssKb(), peak = base;
        volatile double sink = 0;
        for (int i = 0; i < 4000; ++i) {
            QJsonObject d;
            d.insert(QStringLiteral("expires"), double(FIXED_NOW + i));
            int a = -1;
            sink += double(loadEpoch(d, a));
            if ((i & 127) == 0) {
                const long r = rssKb();
                if (r > peak) peak = r;
            }
        }
        std::printf("case=rss_loop input_type=double epoch=0 expired=0 "
                    "saved_has_expires=0 signed_in_no_refresh=0 signed_in_with_refresh=0 "
                    "accepted=-1 reload_same=1 roundtrip_same=1 rss_kb=%ld peak_rss_kb=%ld "
                    "sink=%d poisoned=0\n",
                    base, peak, (sink > 0 ? 1 : 0));
        return 0;
    } else {
        ensureAuthLoaded(doc);
    }

    const qint64 epoch = sEpoch;
    const int accepted = sAccepted;
    // accessExpired() is the single product predicate (checked-in YtAuthGate.h).
    // The pinned cast leaves a poisoned negative epoch that reads "never expired".
    // The guarded GREEN additionally marks a numeric out-of-range value expired,
    // so an unusable credential is not reported live without a refresh token.
    const bool baseExpired = ytauth::accessExpired(epoch, FIXED_NOW);
    const bool expired = usesGuard() ? (baseExpired || sPoisoned) : baseExpired;
    const bool hasRefresh = !doc.value(QStringLiteral("refresh")).toString().isEmpty();
    const bool signedInNoRefresh = !expired;               // mirrors signedIn() no-refresh leg
    const bool signedInWithRefresh = !expired || hasRefresh; // mirrors signedIn() full expression
    const int savedHasExpires = (epoch > 0) ? 1 : 0;       // mirrors saveAuthFile() epoch>0 guard

    std::printf("case=%s input_type=%s epoch=%lld expired=%d saved_has_expires=%d "
                "signed_in_no_refresh=%d signed_in_with_refresh=%d accepted=%d "
                "reload_same=%d roundtrip_same=%d rss_kb=%ld peak_rss_kb=-1 poisoned=%d\n",
                casename, input_type, (long long)epoch, expired ? 1 : 0, savedHasExpires,
                signedInNoRefresh ? 1 : 0, signedInWithRefresh ? 1 : 0, accepted,
                reload_same, roundtrip_same, rssKb(), sPoisoned ? 1 : 0);
    return 0;
}
