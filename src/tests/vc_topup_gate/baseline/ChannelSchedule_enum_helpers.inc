SlotKind slotKindFromString(const QString &s) {
    const QString v = s.trimmed().toLower();
    if (v == QLatin1String("programme") || v == QLatin1String("program")) return SlotKind::Programme;
    if (v == QLatin1String("commercial"))                                 return SlotKind::Commercial;
    if (v == QLatin1String("bump"))                                       return SlotKind::Bump;
    if (v == QLatin1String("intro"))                                      return SlotKind::Intro;
    if (v == QLatin1String("outro"))                                      return SlotKind::Outro;
    if (v == QLatin1String("filler"))                                     return SlotKind::Filler;
    return SlotKind::Unknown;
}

QString slotKindToString(SlotKind k) {
    switch (k) {
    case SlotKind::Programme:  return QStringLiteral("programme");
    case SlotKind::Commercial: return QStringLiteral("commercial");
    case SlotKind::Bump:       return QStringLiteral("bump");
    case SlotKind::Intro:      return QStringLiteral("intro");
    case SlotKind::Outro:      return QStringLiteral("outro");
    case SlotKind::Filler:     return QStringLiteral("filler");
    case SlotKind::Unknown:    break;
    }
    return QStringLiteral("unknown");
}

SlotSource slotSourceFromString(const QString &s) {
    const QString v = s.trimmed().toLower();
    if (v == QLatin1String("plex"))     return SlotSource::Plex;
    if (v == QLatin1String("jellyfin")) return SlotSource::Jellyfin;
    if (v == QLatin1String("emby"))     return SlotSource::Emby;
    return SlotSource::Local;
}

QString slotSourceToString(SlotSource s) {
    switch (s) {
    case SlotSource::Plex:     return QStringLiteral("plex");
    case SlotSource::Jellyfin: return QStringLiteral("jellyfin");
    case SlotSource::Emby:     return QStringLiteral("emby");
    case SlotSource::Local:    break;
    }
    return QStringLiteral("local");
}
