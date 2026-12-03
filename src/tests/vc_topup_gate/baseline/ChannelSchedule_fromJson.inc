ChannelSchedule ChannelSchedule::fromJson(const QByteArray &json,
                                          QString *error,
                                          int *droppedSlots) {
    if (droppedSlots) *droppedSlots = 0;

    const auto fail = [&](const QString &why) {
        if (error) *error = why;
        return ChannelSchedule{};
    };

    QJsonParseError perr{};
    const QJsonDocument doc = QJsonDocument::fromJson(json, &perr);
    if (perr.error != QJsonParseError::NoError)
        return fail(QStringLiteral("json parse error at offset %1: %2")
                        .arg(perr.offset).arg(perr.errorString()));
    if (!doc.isObject())
        return fail(QStringLiteral("top level is not an object"));

    const QJsonObject root = doc.object();

    ChannelSchedule s;
    s.m_channel = root.value(QLatin1String("channel")).toInt(-1);
    if (s.m_channel < 0)
        return fail(QStringLiteral("missing or invalid \"channel\""));

    s.m_seed        = static_cast<quint32>(root.value(QLatin1String("seed")).toDouble(0));
    s.m_generatedAt = static_cast<qint64>(root.value(QLatin1String("generated_at")).toDouble(0));
    s.m_horizonEnd  = static_cast<qint64>(root.value(QLatin1String("horizon_end")).toDouble(0));
    s.m_rotation    = static_cast<qint64>(root.value(QLatin1String("rotation")).toDouble(0));
    s.m_mark        = root.value(QLatin1String("mark")).toString();

    const QJsonObject marks = root.value(QLatin1String("marks")).toObject();
    for (auto it = marks.constBegin(); it != marks.constEnd(); ++it) {
        const QString ref = it.value().toString();
        if (!ref.isEmpty()) s.m_marks.insert(it.key(), ref);
    }

    const QJsonValue slotsVal = root.value(QLatin1String("slots"));
    if (!slotsVal.isArray())
        return fail(QStringLiteral("missing or invalid \"slots\" array"));

    const QJsonArray arr = slotsVal.toArray();
    s.m_slots.reserve(arr.size());

    int drops = 0;
    for (const QJsonValue &v : arr) {
        if (!v.isObject()) { ++drops; continue; }
        const QJsonObject o = v.toObject();

        Slot slot;
        slot.start = static_cast<qint64>(o.value(QLatin1String("start")).toDouble(0));
        slot.dur   = static_cast<qint64>(o.value(QLatin1String("dur")).toDouble(0));

        if (slot.start <= 0 || slot.dur <= 0) { ++drops; continue; }

        slot.ref  = o.value(QLatin1String("ref")).toString().trimmed();
        slot.kind = slotKindFromString(o.value(QLatin1String("kind")).toString());

        if (slot.ref.isEmpty() && slot.kind != SlotKind::Filler) { ++drops; continue; }
        slot.src     = slotSourceFromString(o.value(QLatin1String("src")).toString());
        slot.partKey = o.value(QLatin1String("part_key")).toString();
        slot.title   = o.value(QLatin1String("title")).toString();
        slot.series  = o.value(QLatin1String("series")).toString();
        slot.ep      = o.value(QLatin1String("ep")).toString();
        slot.desc    = o.value(QLatin1String("desc")).toString();
        slot.art     = o.value(QLatin1String("art")).toString();
        slot.held    = o.value(QLatin1String("held")).toBool(false);

        s.m_slots.push_back(slot);
    }

    std::sort(s.m_slots.begin(), s.m_slots.end(),
              [](const Slot &a, const Slot &b) { return a.start < b.start; });

    if (!s.m_slots.isEmpty()) {
        QVector<Slot> kept;
        kept.reserve(s.m_slots.size());
        kept.push_back(s.m_slots.first());
        for (int i = 1; i < s.m_slots.size(); ++i) {
            if (s.m_slots[i].start < kept.last().end()) { ++drops; continue; }
            kept.push_back(s.m_slots[i]);
        }
        s.m_slots = std::move(kept);
    }

    if (droppedSlots) *droppedSlots = drops;

    if (s.m_slots.isEmpty())
        return fail(QStringLiteral("no usable slots (%1 dropped)").arg(drops));

    s.m_horizonEnd = s.m_slots.last().end();

    s.m_valid = true;
    if (error) error->clear();
    return s;
}
