bool MediaServerSource::itemToMedia(const QVariantMap &m, SlotSource src, MediaItem *out) {
    if (!out) return false;
    const QString id = m.value(QStringLiteral("itemId")).toString();
    const qint64 dur = static_cast<qint64>(m.value(QStringLiteral("duration")).toDouble());
    if (id.isEmpty() || dur <= 0) return false;

    out->src   = src;
    out->ref   = id;
    out->partKey = m.value(QStringLiteral("mediaSourceId")).toString();
    out->durMs = dur;
    out->title = m.value(QStringLiteral("title")).toString();
    out->series= m.value(QStringLiteral("grandparentTitle")).toString();
    out->desc  = m.value(QStringLiteral("overview")).toString();
    out->art   = m.value(QStringLiteral("imageTag")).toString();

    const int season  = m.value(QStringLiteral("parentIndex")).toInt();
    const int episode = m.value(QStringLiteral("index")).toInt();
    out->seasonNo  = season  > 0 ? season  : -1;
    out->episodeNo = episode > 0 ? episode : -1;
    out->ep = (season > 0 && episode > 0)
                  ? QStringLiteral("S%1E%2")
                        .arg(season,  2, 10, QLatin1Char('0'))
                        .arg(episode, 2, 10, QLatin1Char('0'))
                  : QString();

    // Both backends already fold PremiereDate into "releaseDate" and
    // ProductionYear into "year". Emby asks for those fields explicitly;
    // Jellyfin does not, so an empty date here is expected rather than wrong,
    // and the year carries the ordering.
    out->airMs = airedAtMs(m.value(QStringLiteral("releaseDate")).toString(),
                           m.value(QStringLiteral("year")));
    return true;
}
