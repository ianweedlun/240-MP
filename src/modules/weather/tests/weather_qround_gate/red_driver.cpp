// RED arm: compiles ONLY the checked-in byte-verbatim pre-fix blocks. The
// three pin includes below are sha256-pinned by CMakeLists.txt and
// check_gate.py. No product source is compiled into this arm.
#include "cases.h"

#include <QCoreApplication>
#include <QString>
#include <QVariantMap>

#include <cstring>
#include <string>

using namespace weatherq;

static Fixture g_f;

// Verbatim pinned pre-fix cardinal (WeatherCodes.h:249-258).
#include "pin_cardinal.inc"

static void shapeCurrentRed()
{
    const QVariantMap &cur = g_f.cur;
    const bool us = g_f.us;
    const bool m_isDay = g_f.isDay;
    const double windSpeed = g_f.windSpeed;
    const double visMetres = g_f.visMetres;
    QVariantMap m;
    const int code = cur["weather_code"].toInt();
    m["condition"] = conditionForCode(code);
#include "pin_current.inc"
    g_f.out = m;
}

static void shapeNwsRed()
{
    const bool us = g_f.us;
    const bool m_isDay = g_f.isDay;
    QVariantMap m_obs = g_f.obs;
    QVariantMap &m_current = g_f.out;
    const auto toF = [](double c) { return c * 9.0 / 5.0 + 32.0; };
    const auto has = [&m_obs](const char *k) { return m_obs.value(QLatin1String(k)).isValid(); };
    const auto num = [&m_obs](const char *k) { return m_obs.value(QLatin1String(k)).toDouble(); };
    const auto temp = [&](double c) {
#include "pin_nws.inc"

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    // usage: driver <current|nws> [case-name]
    if (argc < 2) { std::fprintf(stderr, "usage: red_driver <current|nws> [case]\n"); return 2; }
    const std::string block(argv[1]);
    const char *filter = argc > 2 ? argv[2] : nullptr;
    if (block != "current" && block != "nws") {
        std::fprintf(stderr, "bad block %s\n", argv[1]);
        return 2;
    }
    for (const char *name : kCaseNames) {
        if (filter && std::strcmp(name, filter) != 0) continue;
        setup(g_f, name);
        if (block == "current") shapeCurrentRed();
        else                    shapeNwsRed();
        emitResult(resultFrom(block, name, g_f.out));
    }
    return 0;
}
