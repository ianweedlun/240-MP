void VirtualChannelsBackend::top_up_schedules() {
    if (m_genActive) {
        qDebug("[VirtualChannels] top-up skipped: channel %d is already building", m_genChannel);
        return;
    }
    if (m_rebuildTotal > 0) {
        qDebug("[VirtualChannels] top-up skipped: a rebuild of every channel is running");
        return;
    }

    const qint64 target = qint64(schedule_days()) * 24LL * 3600LL * 1000LL;
    const qint64 floorMs = qMin(target, 24LL * 3600LL * 1000LL);
    const qint64 now     = nowMs();
    m_topUpQueue.clear();

    QFile f(channelsFilePath());
    if (!f.open(QIODevice::ReadOnly)) return;
    const QJsonArray channels = QJsonDocument::fromJson(f.readAll())
                                    .object().value(QLatin1String("channels")).toArray();
    f.close();

    QSet<int> preCached;
    for (auto it = m_cache.cbegin(); it != m_cache.cend(); ++it) preCached.insert(it.key());

    for (const QJsonValue &v : channels) {
        const int n = v.toObject().value(QLatin1String("number")).toInt(-1);
        if (n < 0) continue;
        if (n == m_tunedChannel) continue;

        const ChannelSchedule &sched = scheduleFor(n);
        const qint64 reach = sched.isValid() ? sched.horizonEnd() - now : 0;
        if (reach < floorMs) m_topUpQueue.append(n);
        if (!preCached.contains(n)) invalidateCache(n);
    }

    if (m_topUpQueue.isEmpty()) {
        qDebug("[VirtualChannels] top-up: nothing is close to running dry");
        return;
    }

    qDebug("[VirtualChannels] top-up: %lld channel(s) within a day of running dry "
           "(building %d day(s) ahead)",
           static_cast<long long>(m_topUpQueue.size()), schedule_days());
    m_rebuildQueue = m_topUpQueue;
    m_topUpQueue.clear();
    regenerate(m_rebuildQueue.takeFirst());
}
