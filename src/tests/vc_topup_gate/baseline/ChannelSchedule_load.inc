ChannelSchedule ChannelSchedule::load(const QString &path,
                                      QString *error,
                                      int *droppedSlots) {
    if (droppedSlots) *droppedSlots = 0;

    QFile f(path);
    if (!f.exists()) {
        if (error) *error = QStringLiteral("no schedule file at %1").arg(path);
        return {};
    }
    if (!f.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("cannot open %1: %2").arg(path, f.errorString());
        return {};
    }
    return fromJson(f.readAll(), error, droppedSlots);
}
