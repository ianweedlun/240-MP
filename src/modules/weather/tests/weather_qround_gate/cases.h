#pragma once
// Shared case table, fixture and result schema for the WEATHER-NET-QROUND-UB-01
// two-sided gate. Both RED and GREEN drivers include this file so every arm
// drives the same 21 named cases and emits the same JSON schema.
#include <QVariant>
#include <QVariantMap>
#include <QString>

#include <cstdio>
#include <string>

namespace weatherq {

// Shims for the three helpers that live outside the pinned blocks. Identical
// on both arms; they only supply labels, never numeric conversion.
static inline QString iconForCode(int, bool) { return QStringLiteral("clear"); }
static inline QString conditionForCode(int)  { return QStringLiteral("Clear"); }
static inline QString uvCategory(double)     { return QStringLiteral("moderate"); }

inline const char *const kKnownBad[] = {
    "temperature-oob", "humidity-oob", "dewpoint-oob",
    "winddir-oob", "windspeed-oob", "visibility-oob", "uv-oob",
    "nws-humidity-oob", "nws-winddir-oob", "nws-windspeed-oob",
    "nws-visibility-oob",
};
inline constexpr int kKnownBadCount = 11;

inline const char *const kControls[] = {
    "normal-current", "normal-nws", "zero-current", "zero-nws",
    "missing-current", "missing-nws", "empty-current", "empty-nws",
    "negative-bearing-current", "negative-bearing-nws",
};
inline constexpr int kControlCount = 10;

inline const char *const kCaseNames[] = {
    "temperature-oob", "humidity-oob", "dewpoint-oob",
    "winddir-oob", "windspeed-oob", "visibility-oob", "uv-oob",
    "nws-humidity-oob", "nws-winddir-oob", "nws-windspeed-oob",
    "nws-visibility-oob",
    "normal-current", "normal-nws", "zero-current", "zero-nws",
    "missing-current", "missing-nws", "empty-current", "empty-nws",
    "negative-bearing-current", "negative-bearing-nws",
};
inline constexpr int kCaseCount = 21;

// Fixture state mirrors the locals of the two real WeatherBackend blocks.
struct Fixture {
    QVariantMap cur;
    QVariantMap obs;
    QVariantMap out;
    bool us = false;
    bool isDay = true;
    double windSpeed = 0.0;
    double visMetres = 0.0;
};

inline void setD(Fixture &f, const char *key, double v)
{
    f.cur[QLatin1String(key)] = QVariant(v);
}

inline void setO(Fixture &f, const char *key, double v)
{
    f.obs[QLatin1String(key)] = QVariant(v);
}

inline void setup(Fixture &f, const std::string &c)
{
    f.cur.clear();
    f.obs.clear();
    f.out.clear();
    f.us = false;
    f.isDay = true;

    // Normal Open-Meteo / NWS-shaped baseline, identical on both arms.
    f.cur[QLatin1String("weather_code")] = QVariant(1);
    f.cur[QLatin1String("is_day")] = QVariant(1);
    setD(f, "temperature_2m", 21.3);
    setD(f, "relative_humidity_2m", 58.0);
    setD(f, "dew_point_2m", 12.4);
    setD(f, "pressure_msl", 1013.25);
    setD(f, "wind_direction_10m", 180.0);
    setD(f, "wind_speed_10m", 14.2);
    setD(f, "visibility", 10000.0);
    setD(f, "uv_index", 4.0);
    f.obs[QLatin1String("conditionCode")] = QVariant(1);
    setO(f, "temperature", 21.3);
    setO(f, "dewPoint", 12.4);
    setO(f, "humidity", 58.0);
    setO(f, "pressure", 101325.0);
    setO(f, "windDir", 180.0);
    setO(f, "windSpeed", 14.2);
    setO(f, "visibility", 10000.0);

    if (c == "zero-current") {
        setD(f, "temperature_2m", 0.0);
        setD(f, "relative_humidity_2m", 0.0);
        setD(f, "dew_point_2m", 0.0);
        setD(f, "pressure_msl", 0.0);
        setD(f, "wind_direction_10m", 0.0);
        setD(f, "wind_speed_10m", 0.0);
        setD(f, "visibility", 0.0);
        setD(f, "uv_index", 0.0);
    } else if (c == "zero-nws") {
        setO(f, "temperature", 0.0);
        setO(f, "dewPoint", 0.0);
        setO(f, "humidity", 0.0);
        setO(f, "pressure", 0.0);
        setO(f, "windDir", 0.0);
        setO(f, "windSpeed", 0.0);
        setO(f, "visibility", 0.0);
    } else if (c == "missing-current" || c == "empty-current") {
        f.cur.clear();
    } else if (c == "missing-nws" || c == "empty-nws") {
        f.obs.clear();
    } else if (c == "negative-bearing-current") {
        setD(f, "wind_direction_10m", -45.0);
    } else if (c == "negative-bearing-nws") {
        setO(f, "windDir", -45.0);
    } else if (c == "temperature-oob") {
        setD(f, "temperature_2m", 1.7e308);
    } else if (c == "humidity-oob") {
        setD(f, "relative_humidity_2m", 1.7e308);
    } else if (c == "dewpoint-oob") {
        setD(f, "dew_point_2m", 1.7e308);
    } else if (c == "winddir-oob") {
        setD(f, "wind_direction_10m", 1.7e308);
    } else if (c == "windspeed-oob") {
        setD(f, "wind_speed_10m", 1.7e308);
    } else if (c == "visibility-oob") {
        setD(f, "visibility", 1.7e308);
    } else if (c == "uv-oob") {
        setD(f, "uv_index", 1.7e308);
    } else if (c == "nws-humidity-oob") {
        setO(f, "humidity", 1.7e308);
    } else if (c == "nws-winddir-oob") {
        setO(f, "windDir", 1.7e308);
    } else if (c == "nws-windspeed-oob") {
        setO(f, "windSpeed", 1.7e308);
    } else if (c == "nws-visibility-oob") {
        setO(f, "visibility", 1.7e308);
    }

    f.windSpeed = f.cur.value(QLatin1String("wind_speed_10m")).toDouble();
    f.visMetres = f.cur.value(QLatin1String("visibility")).toDouble();
}

struct Result {
    std::string block;
    std::string caseName;
    std::string condition;
    std::string conditionCode;
    std::string iconName;
    std::string pressure;
    std::string temperature;
    std::string humidity;
    std::string dewPoint;
    std::string wind;
    std::string visibility;
    std::string uvIndex;
};

inline Result resultFrom(const std::string &block, const std::string &caseName,
                         const QVariantMap &out)
{
    Result r;
    r.block = block;
    r.caseName = caseName;
    const auto s = [&out](const char *key) {
        return out.value(QLatin1String(key)).toString().toStdString();
    };
    r.condition     = s("condition");
    r.conditionCode = s("conditionCode");
    r.iconName      = s("iconName");
    r.pressure      = s("pressure");
    r.temperature   = s("temperature");
    r.humidity      = s("humidity");
    r.dewPoint      = s("dewPoint");
    r.wind          = s("wind");
    r.visibility    = s("visibility");
    r.uvIndex       = s("uvIndex");
    return r;
}

inline void emitResult(const Result &r)
{
    std::printf("{\"block\":\"%s\",\"case\":\"%s\",\"condition\":\"%s\","
                "\"conditionCode\":\"%s\",\"iconName\":\"%s\",\"pressure\":\"%s\","
                "\"temperature\":\"%s\",\"humidity\":\"%s\",\"dewPoint\":\"%s\","
                "\"wind\":\"%s\",\"visibility\":\"%s\",\"uvIndex\":\"%s\"}\n",
                r.block.c_str(), r.caseName.c_str(), r.condition.c_str(),
                r.conditionCode.c_str(), r.iconName.c_str(), r.pressure.c_str(),
                r.temperature.c_str(), r.humidity.c_str(), r.dewPoint.c_str(),
                r.wind.c_str(), r.visibility.c_str(), r.uvIndex.c_str());
}

} // namespace weatherq
