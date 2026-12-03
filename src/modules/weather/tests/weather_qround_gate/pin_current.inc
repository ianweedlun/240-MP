        // mapping from the code has a single field to read.
        m["conditionCode"] = code;
        m["iconName"]      = iconForCode(code, m_isDay);
        m["temperature"] = QString::number(qRound(cur["temperature_2m"].toDouble())) + QStringLiteral("°");
        m["humidity"]    = QString::number(qRound(cur["relative_humidity_2m"].toDouble())) + QStringLiteral("%");
        m["dewPoint"]    = QString::number(qRound(cur["dew_point_2m"].toDouble())) + QStringLiteral("°");
        m["pressure"]    = us
            ? QString::number(cur["pressure_msl"].toDouble() * 0.0295299830714, 'f', 2)
              + QStringLiteral(" INHG")
            : QString::number(cur["pressure_msl"].toDouble(), 'f', 1) + QStringLiteral(" MB");
        m["wind"] = QStringLiteral("%1 %2")
                        .arg(cardinal(cur["wind_direction_10m"].toDouble()))
                        .arg(qRound(windSpeed));
        m["visibility"] = us
            ? QString::number(qRound(visMetres / 1609.344)) + QStringLiteral(" MI.")
            : QString::number(qRound(visMetres / 1000.0))   + QStringLiteral(" KM");
        if (cur.contains(QStringLiteral("uv_index"))) {
            const double uv = cur["uv_index"].toDouble();
            m["uvIndex"] = QString::number(qRound(uv)) + QStringLiteral(" ")
                         + uvCategory(uv);
        }
