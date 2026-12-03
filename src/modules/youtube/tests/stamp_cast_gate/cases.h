#pragma once
// Shared case table, fixture builder and result schema for the sponsor-stamp
// two-sided gate. Included by the RED and GREEN drivers so both arms drive the
// exact same 15 cases and emit the exact same JSON schema.
//
// NOW is captured by each driver at startup; every NOW-relative fixture and
// every verdict is expressed against that same captured value, so boundary
// cases stay deterministic even though the product's re-stamp uses wall clock
// inside ensureSponsorCacheLoaded().
#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <QtGlobal>

#include <cstdio>
#include <string>

#include "util/YtSponsorTtl.h"

// Defined once in gate_shim.cpp; the RED restamp wrapper injects it. GREEN
// never references it — the real product supplies its own wall clock.
extern qint64 g_now;

namespace gate {

inline constexpr qint64 kDayMs = 24LL * 60 * 60 * 1000;
inline constexpr int kIdleCap = 64;

inline const char *const kCaseNames[] = {
    "ub_huge_finite",
    "ub_max_int",
    "ttl_poison_future",
    "cap_over_9e15",
    "control_valid",
    "control_zero",
    "control_missing",
    "control_fractional",
    "control_boundary",
    "control_boundary_minus1",
    "control_boundary_plus1",
    "control_roundtrip",
    "control_negative",
    "control_negative_large",
    "cap_boundary_9e15",
};
inline constexpr int kCaseCount = 15;

// Cases whose foreground consumer is intentionally not driven: a stamp within
// 1 ms of the TTL would flip to stale between fixture construction and the
// request, sending the real backend into the (out-of-scope) network branch.
inline bool deferForeground(const std::string &c)
{
    return c == "control_boundary" || c == "control_boundary_minus1"
        || c == "control_boundary_plus1";
}

// Build the real persisted-file shape: an array with one row,
// {videoId, segments: [], fetchedAt?}. Numeric boundary values use %.0f/%.1f
// (never scientific notation); UB/poison/cap literals are emitted verbatim.
inline QByteArray fixtureFor(const std::string &c, qint64 now)
{
    const char *literal = nullptr;
    if (c == "ub_huge_finite")            literal = "1.7e308";
    else if (c == "ub_max_int")           literal = "9223372036854775807";
    else if (c == "ttl_poison_future")    literal = "9000000000000000000";
    else if (c == "cap_over_9e15")        literal = "9000000000000001";
    else if (c == "control_zero")         literal = "0";
    else if (c == "control_negative")     literal = "-1";
    else if (c == "control_negative_large") literal = "-9000000000000000000";
    else if (c == "cap_boundary_9e15")    literal = "9000000000000000";

    QByteArray stampField;
    if (c == "control_missing") {
        // key absent
    } else if (literal) {
        stampField = literal;
    } else {
        double d = 0.0;
        int precision = 0;
        if (c == "control_valid")              d = double(now - kDayMs);
        else if (c == "control_fractional")    { d = double(now - 1000) + 0.5; precision = 1; }
        else if (c == "control_boundary")      d = double(now - ytsb::kSuccessTtlMs);
        else if (c == "control_boundary_minus1") d = double(now - ytsb::kSuccessTtlMs - 1);
        else if (c == "control_boundary_plus1")  d = double(now - ytsb::kSuccessTtlMs + 1);
        else if (c == "control_roundtrip")     d = double(now - 3600000);
        else if (c == "guard_nan")             stampField = "NaN";
        else if (c == "guard_inf")             stampField = "Infinity";
        else return QByteArray(); // unknown case
        if (stampField.isEmpty())
            stampField = QByteArray::number(d, 'f', precision);
    }

    QByteArray out = "[{\"videoId\":\"" + QByteArray::fromStdString(c)
                   + "\",\"segments\":[]";
    if (!stampField.isEmpty())
        out += ",\"fetchedAt\":" + stampField;
    out += "}]";
    return out;
}

struct Result {
    std::string name;
    int parseError = 0;
    qlonglong loaded = 0;      // RED: post-load; GREEN: observable post-reload value
    qlonglong stamp = 0;       // after the <= 0 restamp
    int freshNow = 0;
    int freshLater = 0;
    int idleLater = 0;
    int roundTrip = 0;
    int readySignals = -1;     // GREEN only; -1 on RED and deferred cases
};

inline void emitResult(const Result &r)
{
    std::printf("{\"case\":\"%s\",\"parse_error\":%d,\"loaded\":%lld,"
                "\"stamp\":%lld,\"fresh_now\":%d,\"fresh_later\":%d,"
                "\"idle_at_later\":%d,\"round_trip\":%d,"
                "\"ready_signals\":%d}\n",
                r.name.c_str(), r.parseError, (long long)r.loaded,
                (long long)r.stamp, r.freshNow, r.freshLater,
                r.idleLater, r.roundTrip, r.readySignals);
}

inline void emitSaved(const std::string &name, const QByteArray &json)
{
    std::printf("SAVED %s %s\n", name.c_str(), json.constData());
}

} // namespace gate
