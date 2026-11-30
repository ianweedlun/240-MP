#pragma once
// Shared case table and fixture/result schema for the YT-AUTH-EXPIRES-CAST-UB-01
// two-sided gate. Included by both RED and GREEN drivers so every arm drives
// the exact same named cases and emits the exact same JSON schema.
#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <QtGlobal>

#include <cstdio>
#include <string>

namespace gate {

inline const char *const kCaseNames[] = {
    "pos_overflow",          // 1.7e308  -> float-cast UB / INT64_MIN
    "neg_overflow",          // -1.7e308 -> float-cast UB / INT64_MIN
    "above_i64",             // 9.3e18   -> float-cast UB / INT64_MIN
    "cap_boundary_9e15",     // 9000000000000000 -> accepted on both arms
    "cap_over_9e15",         // 9000000000000001 -> must be rejected post-fix
    "fractional",            // 1.5 -> truncates to 1
    "string_type",           // non-numeric JSON -> rejected, no UB
    "bool_type",             // non-numeric JSON -> rejected, no UB
    "ctrl_future",
    "ctrl_past",
    "ctrl_zero",             // legacy "TTL unknown", stays live
    "ctrl_neg",              // negative -> corrupt, rejected
    "ctrl_missing",          // no expires key -> legacy "TTL unknown"
    "ctrl_refresh_keeps_signed_in",
    "ctrl_invalid_arms_refresh",  // corrupt expires + refresh token -> swap
    "ctrl_reload",
    "ctrl_save_roundtrip",
};
inline constexpr int kCaseCount = 17;

// Build the real persisted shape: a JSON object as written by saveAuthFile().
// Numeric boundary values are inserted as doubles; UB literals are emitted
// as finite out-of-range doubles (Qt rejects NaN/Infinity at parse time).
inline QJsonObject docFor(const std::string &c, qint64 now)
{
    QJsonObject doc;
    doc.insert(QStringLiteral("access"), QStringLiteral("AT"));
    if (c == "pos_overflow")                 doc.insert(QStringLiteral("expires"), 1.7e308);
    else if (c == "neg_overflow")            doc.insert(QStringLiteral("expires"), -1.7e308);
    else if (c == "above_i64")               doc.insert(QStringLiteral("expires"), 9.3e18);
    else if (c == "cap_boundary_9e15")       doc.insert(QStringLiteral("expires"), 9e15);
    else if (c == "cap_over_9e15")           doc.insert(QStringLiteral("expires"), 9000000000000001.0);
    else if (c == "fractional")              doc.insert(QStringLiteral("expires"), 1.5);
    else if (c == "string_type")             doc.insert(QStringLiteral("expires"), QStringLiteral("1.7e308"));
    else if (c == "bool_type")               doc.insert(QStringLiteral("expires"), true);
    else if (c == "ctrl_future")             doc.insert(QStringLiteral("expires"), double(now + 3600));
    else if (c == "ctrl_past")               doc.insert(QStringLiteral("expires"), double(now - 3600));
    else if (c == "ctrl_zero")               doc.insert(QStringLiteral("expires"), 0.0);
    else if (c == "ctrl_neg")                doc.insert(QStringLiteral("expires"), -5.0);
    else if (c == "ctrl_refresh_keeps_signed_in") {
        doc.insert(QStringLiteral("expires"), double(now - 3600));
        doc.insert(QStringLiteral("refresh"), QStringLiteral("RT"));
    } else if (c == "ctrl_invalid_arms_refresh") {
        // In-range but corrupt epoch: rejected without any float-cast UB.
        doc.insert(QStringLiteral("expires"), 9000000000000001.0);
        doc.insert(QStringLiteral("refresh"), QStringLiteral("RT"));
    }
    // ctrl_missing, ctrl_reload, ctrl_save_roundtrip: no expires key.
    return doc;
}

inline QByteArray fixtureFor(const std::string &c, qint64 now)
{
    return QJsonDocument(docFor(c, now)).toJson(QJsonDocument::Compact);
}

struct Result {
    std::string name;
    qlonglong epoch = 0;
    int accepted = -1;      // -1 = no validation (RED); 0 reject; 1 accept
    int invalid = 0;        // GREEN: present-but-corrupt flag; RED: 0 (no guard)
    int expired = 0;
    int signedInNoRefresh = -1;
    int signedInWithRefresh = -1;
    int checkSigninNoRefresh = -1;
    int refreshArmed = -1;  // GREEN only: m_refreshInFlight after ensureAuthLoaded()
    int savedHasExpires = -1;
    int reloadSame = 1;
    int roundTripSame = 1;
};

inline void emitResult(const Result &r)
{
    std::printf("{\"case\":\"%s\",\"epoch\":%lld,\"accepted\":%d,\"invalid\":%d,"
                "\"expired\":%d,\"signed_in_no_refresh\":%d,\"signed_in_with_refresh\":%d,"
                "\"check_signin_no_refresh\":%d,\"refresh_armed\":%d,"
                "\"saved_has_expires\":%d,\"reload_same\":%d,\"roundtrip_same\":%d}\n",
                r.name.c_str(), (long long)r.epoch, r.accepted, r.invalid,
                r.expired, r.signedInNoRefresh, r.signedInWithRefresh,
                r.checkSigninNoRefresh, r.refreshArmed,
                r.savedHasExpires, r.reloadSame, r.roundTripSame);
}

} // namespace gate
