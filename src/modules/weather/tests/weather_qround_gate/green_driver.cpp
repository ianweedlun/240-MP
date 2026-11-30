// GREEN arm: compiles the REAL product WeatherCodes.h guard helpers and
// cardinal() (via guard.h), plus a mirror of the two WeatherBackend shaping
// blocks that routes every value through those helpers. check_gate.py asserts
// the product source actually wires the helpers at every network qRound site.
// Building with -DGATE_UNGUARDED swaps the helpers for the raw pre-fix shape
// so --expect-red can prove the oracle discriminates.
#include "guard.h"

#include <QCoreApplication>
#include <QString>
#include <QVariantMap>

#include <cstring>
#include <string>

using namespace weatherq;

static Fixture g_f;

static void shapeCurrentGreen()
{
    const QVariantMap &cur = g_f.cur;
    const bool us = g_f.us;
    QVariantMap m;
    const int code = cur["weather_code"].toInt();
    m["condition"]     = conditionForCode(code);
    m["conditionCode"] = code;
    m["iconName"]      = iconForCode(code, g_f.isDay);
    m["temperature"] = QString::number(gRound(gNum(cur, "temperature_2m"), -100.0, 100.0)) + QStringLiteral("°");
    m["humidity"]    = QString::number(gRound(gNum(cur, "relative_humidity_2m"), 0.0, 100.0)) + QStringLiteral("%");
    m["dewPoint"]    = QString::number(gRound(gNum(cur, "dew_point_2m"), -100.0, 100.0)) + QStringLiteral("°");
    const double pressure = gNum(cur, "pressure_msl");
    m["pressure"] = us
        ? QString::number(pressure * 0.0295299830714, 'f', 2) + QStringLiteral(" INHG")
        : QString::number(pressure, 'f', 1) + QStringLiteral(" MB");
    m["wind"] = QStringLiteral("%1 %2")
                    .arg(gCardinal(gNum(cur, "wind_direction_10m")))
                    .arg(gRound(g_f.windSpeed, -200.0, 600.0));
    m["visibility"] = us
        ? QString::number(gRound(g_f.visMetres / 1609.344, 0.0, 100.0)) + QStringLiteral(" MI.")
        : QString::number(gRound(g_f.visMetres / 1000.0, 0.0, 200.0))   + QStringLiteral(" KM");
    if (cur.contains(QLatin1String("uv_index"))) {
        const int uv = gRound(gNum(cur, "uv_index"), 0.0, 20.0);
        m["uvIndex"] = QString::number(uv) + QStringLiteral(" ") + uvCategory(uv);
    }
    g_f.out = m;
}

static void shapeNwsGreen()
{
    const bool us = g_f.us;
    QVariantMap &m_current = g_f.out;
    const auto has = [](const char *k) { return g_f.obs.value(QLatin1String(k)).isValid(); };
    const auto num = [](const char *k) { return gNum(g_f.obs, k); };
    const auto temp = [&](double c) {
        const double t = us ? (c * 9.0 / 5.0 + 32.0) : c;
        return QString::number(gRound(t, -100.0, 150.0)) + QStringLiteral("°");
    };
    if (has("conditionCode")) {
        const int code = g_f.obs.value(QLatin1String("conditionCode")).toInt();
        m_current["condition"]     = conditionForCode(code);
        m_current["conditionCode"] = code;
        m_current["iconName"]      = iconForCode(code, g_f.isDay);
    }
    if (has("temperature")) m_current["temperature"] = temp(num("temperature"));
    if (has("dewPoint"))    m_current["dewPoint"]    = temp(num("dewPoint"));
    if (has("humidity"))
        m_current["humidity"] = QString::number(gRound(num("humidity"), 0.0, 100.0)) + QStringLiteral("%");
    if (has("pressure")) {
        const double hPa = num("pressure") / 100.0;
        m_current["pressure"] = us
            ? QString::number(hPa * 0.0295299830714, 'f', 2) + QStringLiteral(" INHG")
            : QString::number(hPa, 'f', 1) + QStringLiteral(" MB");
    }
    if (has("windDir") && has("windSpeed")) {
        const double kmh = num("windSpeed");
        m_current["wind"] = QStringLiteral("%1 %2")
                                .arg(gCardinal(num("windDir")))
                                .arg(gRound(us ? kmh / 1.609344 : kmh, -200.0, 600.0));
    }
    if (has("visibility")) {
        const double m = num("visibility");
        m_current["visibility"] = us
            ? QString::number(gRound(m / 1609.344, 0.0, 100.0)) + QStringLiteral(" MI.")
            : QString::number(gRound(m / 1000.0, 0.0, 200.0))   + QStringLiteral(" KM");
    }
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    // usage: driver <current|nws> [case-name]
    if (argc < 2) { std::fprintf(stderr, "usage: green_driver <current|nws> [case]\n"); return 2; }
    const std::string block(argv[1]);
    const char *filter = argc > 2 ? argv[2] : nullptr;
    if (block != "current" && block != "nws") {
        std::fprintf(stderr, "bad block %s\n", argv[1]);
        return 2;
    }
    for (const char *name : kCaseNames) {
        if (filter && std::strcmp(name, filter) != 0) continue;
        setup(g_f, name);
        if (block == "current") shapeCurrentGreen();
        else                    shapeNwsGreen();
        emitResult(resultFrom(block, name, g_f.out));
    }
    return 0;
}
