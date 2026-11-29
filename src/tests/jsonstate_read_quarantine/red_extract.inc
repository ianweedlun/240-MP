inline QString quarantineRaw(const QString &path, const QByteArray &raw)
{
    const QString primary = quarantinePathFor(path);
    if (!QFileInfo::exists(primary) && QFile::rename(path, primary))
        return primary; // rename keeps the bytes and their original mode

    QString target = primary;
    if (QFileInfo::exists(target)) {
        target = primary + QLatin1Char('.') +
                 QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMddTHHmmsszzz"));
    }
    QSaveFile out(target);
    if (!out.open(QIODevice::WriteOnly))
        return {};
    if (!out.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner) ||
        out.write(raw) != raw.size() || !out.commit())
        return {};
    QFile::remove(path); // quarantine is durable; drop the corrupt live file
    return target;
}
inline LoadResult load(const QString &path)
{
    LoadResult result;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (!QFileInfo::exists(path)) {
            result.status = Status::Missing;
            return result;
        }
        result.status = Status::ReadError;
        result.errorString = file.errorString();
        return result;
    }
    result.raw = file.readAll();
    const QFileDevice::FileError readError = file.error();
    file.close();
    if (readError != QFileDevice::NoError) {
        result.status = Status::ReadError;
        result.errorString = file.errorString();
        result.raw.clear();
        return result;
    }

    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(result.raw, &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        result.status = Status::ParseError;
        result.errorString = parseError.errorString();
        result.quarantinePath = quarantineRaw(path, result.raw);
        return result;
    }
    if (!doc.isObject()) {
        result.status = Status::NotObject;
        result.errorString = QStringLiteral("top-level JSON value is not an object");
        result.quarantinePath = quarantineRaw(path, result.raw);
        return result;
    }
    result.status = Status::Valid;
    result.object = doc.object();
    return result;
}
inline QString recoverStringField(const QByteArray &raw, const QString &key)
{
    const QString text = QString::fromUtf8(raw);
    const QRegularExpression pattern(
        QStringLiteral("\"%1\"\\s*:\\s*\"([^\"\\\\]*)\"").arg(QRegularExpression::escape(key)));
    const QRegularExpressionMatch match = pattern.match(text);
    return match.hasMatch() ? match.captured(1) : QString{};
}
