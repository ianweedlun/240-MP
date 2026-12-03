#pragma once
// One case table, shared by the RED and GREEN drivers. One process per case so
// stderr maps unambiguously to a single sanitizer decision.
#include <QVariantMap>
#include <QString>
#include <limits>
#include <string>

namespace gate {

inline void buildCase(const std::string &c, QVariantMap &m)
{
    m.insert(QStringLiteral("itemId"), QStringLiteral("it1"));
    if      (c == "valid_90000")          m.insert(QStringLiteral("duration"), 90000.0);
    else if (c == "fractional_1234_5")    m.insert(QStringLiteral("duration"), 1234.5);
    else if (c == "zero")                 m.insert(QStringLiteral("duration"), 0.0);
    else if (c == "negative_one")         m.insert(QStringLiteral("duration"), -1.0);
    else if (c == "missing_key")          { /* absent */ }
    else if (c == "empty_id") {
        m.insert(QStringLiteral("itemId"), QString());
        m.insert(QStringLiteral("duration"), 90000.0);
    }
    else if (c == "string_90000")         m.insert(QStringLiteral("duration"), QStringLiteral("90000"));
    else if (c == "string_abc")           m.insert(QStringLiteral("duration"), QStringLiteral("abc"));
    else if (c == "string_90000abc")      m.insert(QStringLiteral("duration"), QStringLiteral("90000abc"));
    // Plex emits int; Jellyfin/Emby emit double. qlonglong covers the wide numeric path.
    else if (c == "int_90000")            m.insert(QStringLiteral("duration"), 90000);
    else if (c == "qlonglong_90000")      m.insert(QStringLiteral("duration"), qlonglong(90000));
    else if (c == "huge_pos_1e308")       m.insert(QStringLiteral("duration"), 1.7e308);
    else if (c == "huge_neg_1e308")       m.insert(QStringLiteral("duration"), -1.7e308);
    else if (c == "nan")                  m.insert(QStringLiteral("duration"), std::numeric_limits<double>::quiet_NaN());
    else if (c == "past_qint64_1_5e19")   m.insert(QStringLiteral("duration"), 1.5e19);
    else if (c == "cap_boundary_9e15")    m.insert(QStringLiteral("duration"), 9.0e15);
    else if (c == "cap_over_9e15")        m.insert(QStringLiteral("duration"), 9.1e15);
    else return; // driver will report unknown case
}

} // namespace gate
