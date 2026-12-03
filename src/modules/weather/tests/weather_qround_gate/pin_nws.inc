        return QString::number(qRound(us ? toF(c) : c)) + QStringLiteral("°");
    };

    if (has("conditionCode")) {
        const int code = m_obs["conditionCode"].toInt();
        m_current["condition"]     = conditionForCode(code);
        m_current["conditionCode"] = code;
        m_current["iconName"]      = iconForCode(code, m_isDay);
    }
    if (has("temperature")) m_current["temperature"] = temp(num("temperature"));
    if (has("dewPoint"))    m_current["dewPoint"]    = temp(num("dewPoint"));
    if (has("humidity"))
        m_current["humidity"] = QString::number(qRound(num("humidity"))) + QStringLiteral("%");
    if (has("pressure")) {
        const double hPa = num("pressure") / 100.0;   // NWS reports pascals
        m_current["pressure"] = us
            ? QString::number(hPa * 0.0295299830714, 'f', 2) + QStringLiteral(" INHG")
            : QString::number(hPa, 'f', 1) + QStringLiteral(" MB");
    }
    // Direction is null when the wind is calm or variable, and a bearing is the
    // half of this line that can't be omitted — leave the model's value.
    if (has("windDir") && has("windSpeed")) {
        const double kmh = num("windSpeed");
        m_current["wind"] = QStringLiteral("%1 %2")
                                .arg(cardinal(num("windDir")))
                                .arg(qRound(us ? kmh / 1.609344 : kmh));
    }
    if (has("visibility")) {
        const double m = num("visibility");
        m_current["visibility"] = us
            ? QString::number(qRound(m / 1609.344)) + QStringLiteral(" MI.")
            : QString::number(qRound(m / 1000.0))   + QStringLiteral(" KM");
    }
}
