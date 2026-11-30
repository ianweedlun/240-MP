const ChannelSchedule &VirtualChannelsBackend::scheduleFor(int channelNumber) {
    const QString  path = scheduleFilePath(channelNumber);
    const QFileInfo fi(path);
    const qint64 mtime = fi.exists() ? fi.lastModified().toMSecsSinceEpoch() : 0;

    auto it = m_cache.find(channelNumber);
    if (it != m_cache.end() && it->mtimeMs == mtime)
        return it->schedule;

    CachedSchedule entry;
    entry.mtimeMs = mtime;
    int dropped = 0;
    entry.schedule = ChannelSchedule::load(path, &entry.error, &dropped);

    if (!entry.schedule.isValid())
        qWarning("[VirtualChannels] channel %d: %s", channelNumber, qPrintable(entry.error));
    else if (dropped > 0)
        qWarning("[VirtualChannels] channel %d: %d unusable slot(s) dropped", channelNumber, dropped);

    it = m_cache.insert(channelNumber, entry);
    return it->schedule;
}
