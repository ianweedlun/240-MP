// Seed cases for VC-CHANNEL-SEED-CAST-UB-01. Both gate arms compile the same
// table, so the only difference between them is the parser under test.
#pragma once

#include <QJsonValue>
#include <QString>

#include <limits>

namespace seedgate {

struct Case {
    const char *name;
    QJsonValue input;      // value of the persisted "seed" key
    quint32 fallback;      // channelNumber, the legacy default
    quint32 wantSeed;
    quint32 wantFirstDraw; // std::mt19937(wantSeed)() -- see mt-reference note in README
    bool wantPersist;      // exercise the double(def.seed) write-back round trip
};

// Fractional policy: truncate-to-integer, as recorded by the fix. 3.9 is
// in range, converts without float-cast UB, and must keep a saved 3.9's
// schedule instead of silently moving it to the fallback.
static const Case kCases[] = {
        // KNOWN-BAD inputs: the pinned cast yielded 0 / 4294967291 / 0 and
        // re-persisted those wrong seeds. All must land on channelNumber.
        { "huge-double", QJsonValue(1.7e308), 7u, 7u, 327741615u, true },
        { "negative",    QJsonValue(-5.0),    7u, 7u, 327741615u, true },
        { "over-u32",    QJsonValue(4294967296.0), 7u, 7u, 327741615u, true },
        { "nan",    QJsonValue(std::numeric_limits<double>::quiet_NaN()), 7u, 7u, 327741615u, false },
        { "pos-inf", QJsonValue(std::numeric_limits<double>::infinity()), 7u, 7u, 327741615u, false },
        { "neg-inf", QJsonValue(-std::numeric_limits<double>::infinity()), 7u, 7u, 327741615u, false },

        // Accepted seeds: boundaries and legacy controls must not drift.
        { "max-u32",   QJsonValue(4294967295.0), 7u, 4294967295u, 419326371u,  true },
        { "forty-two", QJsonValue(42.0),         7u, 42u,         1608637542u, true },
        { "zero",      QJsonValue(0.0),          7u, 0u,          2357136044u, true },
        { "neg-zero",  QJsonValue(-0.0),         7u, 0u,          2357136044u, true },

        // Legacy fallbacks: no key and a JSON string both take toDouble's
        // default argument (channelNumber). Neither may become UB.
        { "absent",        QJsonValue(), 7u, 7u, 327741615u, true },
        { "string-numeric", QJsonValue(QStringLiteral("90000")), 7u, 7u, 327741615u, true },

        // Documented fractional policy: truncate to 3, not reject to fallback.
        { "fractional", QJsonValue(3.9), 7u, 3u, 2365658986u, true },

        // The fallback is channelNumber, not a hard-coded 7.
        { "fallback-channel-3-huge",   QJsonValue(1.7e308), 3u, 3u, 2365658986u, true },
        { "fallback-channel-3-absent", QJsonValue(),         3u, 3u, 2365658986u, true },
};

inline const Case *cases() { return kCases; }

inline int caseCount()
{
    return int(sizeof(kCases) / sizeof(kCases[0]));
}

} // namespace seedgate
