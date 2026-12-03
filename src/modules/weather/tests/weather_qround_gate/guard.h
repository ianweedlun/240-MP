#pragma once
// GREEN-arm guard seam. Normal builds delegate to the REAL product helpers in
// WeatherCodes.h. Building with -DGATE_UNGUARDED reproduces the pinned pre-fix
// raw conversions so check_gate.py --expect-red can prove the oracle catches
// a removed guard (no scratch path, no product edit).
#include <cmath>
#include <QString>
#include <QVariantMap>

#include "cases.h"
#include "WeatherCodes.h"

#ifdef GATE_UNGUARDED
static inline double gNum(const QVariantMap &src, const char *key)
{
    return src.value(QLatin1String(key)).toDouble();
}
static inline int gRound(double v, double, double)
{
    return qRound(v);
}
static inline QString gCardinal(double degrees)
{
    static const char *points[] = {
        "N", "NNE", "NE", "ENE", "E", "ESE", "SE", "SSE",
        "S", "SSW", "SW", "WSW", "W", "WNW", "NW", "NNW"
    };
    int idx = int(qRound(degrees / 22.5)) % 16;
    if (idx < 0) idx += 16;
    return QString::fromLatin1(points[idx]);
}
#else
static inline double gNum(const QVariantMap &src, const char *key)
{
    return wxcodes::netNumber(src, QLatin1String(key));
}
static inline int gRound(double v, double lo, double hi)
{
    return wxcodes::boundedRound(v, lo, hi);
}
static inline QString gCardinal(double degrees)
{
    return wxcodes::cardinal(degrees);
}
#endif
