#include "LocalFilesBackend.h"
#include "../../util/ConfigFile.h"
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QSaveFile>
#include <QSet>
#include <QVariantMap>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

// supported image types
static const QStringList kImageExts = {
    "jpg", "jpeg", "png", "gif", "webp", "bmp", "tif", "tiff"
};
// supported playlist types
static const QStringList kPlaylistExts = { 
    "m3u", "m3u8" 
};
// full list of supported playback types (combo of video, image and playlist)
static const QStringList kMediaExts =
    QStringList{ "mp4", "mkv", "avi", "mov", "m4v", "webm", "wmv", "flv", "f4v", "mpg", "mpeg", "vob" }
    + kImageExts
    + kPlaylistExts;

LocalFilesBackend::LocalFilesBackend(const QString &appRoot, const QString &dataRoot, QObject *parent)
    : QObject(parent), m_appRoot(appRoot), m_dataRoot(dataRoot), m_mediaRoot(dataRoot + "/media")
{
    // Resolve the configured media directory (falls back to the dataRoot/media default).
    // CFG-01: shared policy reader (was a silent-fallback config.json read).
    const QJsonObject cfg = cfgfile::load(m_dataRoot).doc;
    const QString dir = cfg["modules"].toObject()["com.240mp.local_files"].toObject()
                          ["media_directory"].toString();
    if (!dir.isEmpty())
        setMediaRoot(dir);
}

bool LocalFilesBackend::isImage(const QString &path) const {
    return kImageExts.contains(QFileInfo(path).suffix().toLower());
}

bool LocalFilesBackend::isPlaylist(const QString &path) const {
    return kPlaylistExts.contains(QFileInfo(path).suffix().toLower());
}

// True if an .m3u/.m3u8 references at least one image entry. Used to decide whether
// the slideshow-redraw mpv script is needed (see MpvController::loadAndPlay): mpv's
// KMS output won't repaint consecutive same-size stills without it.
bool LocalFilesBackend::playlistContainsImages(const QString &path) const {
    if (!isPlaylist(path))
        return false;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return false;
    while (!f.atEnd()) {
        const QString line = QString::fromUtf8(f.readLine()).trimmed();
        if (line.isEmpty() || line.startsWith('#'))
            continue;
        if (isImage(line))
            return true;
    }
    return false;
}

namespace {

// A corrupt history file is evidence, not something to overwrite on the next
// save. Keep a copy beside the live file (best effort) so the bytes survive a
// later confirmed reset. Never replace an existing quarantine.
void quarantineCorrupt(const QString &path, const QByteArray &raw) {
    const QString qpath = path + QStringLiteral(".corrupt");
    if (QFileInfo::exists(qpath) || raw.isEmpty())
        return;
    QSaveFile q(qpath);
    if (!q.open(QIODevice::WriteOnly) || q.write(raw) != raw.size() || !q.commit()) {
        q.cancelWriting();
        qWarning("[LocalFiles] could not quarantine corrupt history at %s: %s",
                 qPrintable(qpath), qPrintable(q.errorString()));
        return;
    }
    qWarning("[LocalFiles] corrupt history quarantined at %s", qPrintable(qpath));
}

// QSaveFile keeps the temp in the target's own directory (same filesystem).
// Every return is checked; the live file is byte-identical on every pre-commit
// failure. File fsync before commit + directory fsync after commit make the
// rename durable on the Pi's SD card. A post-commit dir-fsync failure still
// leaves the NEW complete document — never a wipe.
bool atomicWriteHistory(const QString &path, const QByteArray &bytes) {
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        qWarning("[LocalFiles] history write open failed for %s: %s",
                 qPrintable(path), qPrintable(f.errorString()));
        return false;
    }
    if (f.write(bytes) != bytes.size()) {
        qWarning("[LocalFiles] history short write for %s: %s",
                 qPrintable(path), qPrintable(f.errorString()));
        f.cancelWriting();
        return false;
    }
    if (!f.flush()) {
        qWarning("[LocalFiles] history flush failed for %s: %s",
                 qPrintable(path), qPrintable(f.errorString()));
        f.cancelWriting();
        return false;
    }
    const int fd = static_cast<int>(f.handle());
    if (fd < 0 || ::fsync(fd) != 0) {
        qWarning("[LocalFiles] history file fsync failed for %s: %s",
                 qPrintable(path), strerror(errno));
        f.cancelWriting();
        return false;
    }
    if (!f.commit()) {
        qWarning("[LocalFiles] history commit failed for %s: %s",
                 qPrintable(path), qPrintable(f.errorString()));
        return false;
    }
    const QString dirPath = QFileInfo(path).absolutePath();
    int flags = O_RDONLY;
#ifdef O_DIRECTORY
    flags |= O_DIRECTORY;
#endif
    const int dfd = ::open(QFile::encodeName(dirPath).constData(), flags);
    const bool dirFailed = dfd < 0 || ::fsync(dfd) != 0;
    if (dirFailed)
        qWarning("[LocalFiles] history dir fsync failed for %s: %s (live file is the new complete document)",
                 qPrintable(dirPath), strerror(errno));
    if (dfd >= 0)
        ::close(dfd);
    return true;   // rename already committed; dir-fsync failure is durability-only
}

} // namespace

QString LocalFilesBackend::historyFilePath() const {
    return m_dataRoot + "/local_files_history.json";
}

QVariantMap LocalFilesBackend::loadHistory() const {
    const QString path = historyFilePath();
    QFile file(path);
    if (!file.exists()) {
        m_lastLoadStatus = HistoryLoadStatus::Missing;
        return {};
    }
    if (!file.open(QIODevice::ReadOnly)) {
        qWarning("[LocalFiles] cannot read history %s: %s — writes refused",
                 qPrintable(path), qPrintable(file.errorString()));
        m_lastLoadStatus = HistoryLoadStatus::Corrupt;
        return {};
    }
    const QByteArray raw = file.readAll();
    const bool readError = file.error() != QFile::NoError;
    file.close();
    if (readError) {
        qWarning("[LocalFiles] read error on history %s — writes refused", qPrintable(path));
        m_lastLoadStatus = HistoryLoadStatus::Corrupt;
        return {};
    }
    // Empty and wrong-type JSON stay benign/normalizable: they carry no data
    // to lose, so the next legitimate save is allowed to write a valid map.
    if (raw.trimmed().isEmpty()) {
        m_lastLoadStatus = HistoryLoadStatus::Ok;
        return {};
    }
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        qWarning("[LocalFiles] corrupt history at %s (%s) — writes refused",
                 qPrintable(path), qPrintable(parseError.errorString()));
        quarantineCorrupt(path, raw);
        m_lastLoadStatus = HistoryLoadStatus::Corrupt;
        return {};
    }
    if (!doc.isObject()) {
        // Array/string/number at the root is wrong-type but parseable: no
        // entries to lose, so allow normalization on the next legitimate save.
        m_lastLoadStatus = HistoryLoadStatus::Ok;
        return {};
    }
    m_lastLoadStatus = HistoryLoadStatus::Ok;
    return doc.object().toVariantMap();
}

void LocalFilesBackend::saveHistory(const QVariantMap &history) {
    // Every production caller loads before saving; defend callers that don't.
    if (m_lastLoadStatus == HistoryLoadStatus::Unknown)
        loadHistory();
    if (m_lastLoadStatus == HistoryLoadStatus::Corrupt) {
        qWarning("[LocalFiles] refusing to save corrupt history at %s (original preserved)",
                 qPrintable(historyFilePath()));
        return;
    }
    const QByteArray bytes = QJsonDocument(QJsonObject::fromVariantMap(history))
                                 .toJson(QJsonDocument::Compact);
    if (atomicWriteHistory(historyFilePath(), bytes))
        m_lastLoadStatus = HistoryLoadStatus::Ok;
}

QVariantMap LocalFilesBackend::getSavedPosition(const QString &filePath) {
    const QVariant val = loadHistory().value(filePath);
    if (!val.isValid())
        return {};
    if (val.canConvert<QVariantMap>()) {
        QVariantMap entry = val.toMap();
        if (!entry.contains("plPos")) entry["plPos"] = -1;
        return entry;
    }
    // Legacy: plain int stored (pos only)
    return {{"pos", val.toInt()}, {"plPos", -1}};
}

void LocalFilesBackend::savePosition(const QString &filePath, int positionMs, int playlistPos) {
    QVariantMap history = loadHistory();
    QVariantMap entry;
    entry["pos"]   = positionMs;
    entry["plPos"] = playlistPos;
    history[filePath] = entry;
    saveHistory(history);
}

void LocalFilesBackend::clearPosition(const QString &filePath) {
    QVariantMap history = loadHistory();
    history.remove(filePath);
    saveHistory(history);
}

void LocalFilesBackend::get_auto_subtitles_options() {
    QVariantList options;
    QVariantMap forced; forced["id"] = "forced"; forced["label"] = "Forced Only"; forced["old"] = false;
    QVariantMap on;     on["id"] = "on";         on["label"] = "On";              on["old"] = true;
    QVariantMap off;    off["id"] = "off";       off["label"] = "Off";
    options << forced << on << off;
    emit dynamicOptionsReady("auto_subtitles", options);
}

void LocalFilesBackend::get_resume_playback_options() {
    QVariantList options;
    QVariantMap ask; ask["id"] = "ask"; ask["label"] = "Ask";
    QVariantMap yes; yes["id"] = "yes"; yes["label"] = "Always";
    QVariantMap no;  no["id"]  = "no";  no["label"]  = "Never";
    options << ask << yes << no;
    emit dynamicOptionsReady("resume_playback", options);
}

void LocalFilesBackend::get_shuffle_playback_options() {
    QVariantList options;
    QVariantMap ask; ask["id"] = "ask"; ask["label"] = "Ask";
    QVariantMap yes; yes["id"] = "yes"; yes["label"] = "Always"; yes["old"] = true;
    QVariantMap no;  no["id"]  = "no";  no["label"]  = "Never";  no["old"]  = false;
    options << ask << yes << no;
    emit dynamicOptionsReady("shuffle_playback", options);
}

void LocalFilesBackend::get_image_duration_options() {
    QVariantList options;
    QVariantMap five;   five["id"]   = "5";  five["label"]   = "5 Seconds";
    QVariantMap ten;    ten["id"]    = "10"; ten["label"]    = "10 Seconds";
    QVariantMap thirty; thirty["id"] = "30"; thirty["label"] = "30 Seconds";
    QVariantMap sixty;  sixty["id"]  = "60"; sixty["label"]  = "60 Seconds";
    options << five << ten << thirty << sixty;
    emit dynamicOptionsReady("image_duration", options);
}

void LocalFilesBackend::get_subtitle_languages() {
    QStringList addedLabels;
    QVariantList options;

    QFile file(m_appRoot + "/modules/local_files/iso639-1.json");
    if (!file.open(QIODevice::ReadOnly))
        return;

    options.append(QVariantMap{{"id","-"},{"label","Any"}});

    QVariantList locList = QJsonDocument::fromJson(file.readAll()).toVariant().toList();
    for (const QVariant &loc : locList)
    {
        const QJsonObject obj = loc.toJsonObject();   // once per row, not twice
        QVariantMap langOption = QVariantMap{{"id",obj["id"].toString()},{"label",obj["label"].toString()}};
        if (langOption["label"].toString() == "" || addedLabels.contains(langOption["label"].toString())) continue;
        addedLabels.append(langOption["label"].toString());
        options.append(langOption);
    }

    emit dynamicOptionsReady("sub_lang", options);
}

QString LocalFilesBackend::mediaRoot() const {
    return m_mediaRoot;
}

void LocalFilesBackend::setMediaRoot(const QString &path) {
    // An empty (reset) setting means back to the dataRoot/media default.
    m_mediaRoot = path.isEmpty() ? m_dataRoot + "/media" : path;
    QDir().mkpath(m_mediaRoot);
    qDebug("[LocalFiles] media root: %s", qPrintable(m_mediaRoot));
}

void LocalFilesBackend::onSettingChanged(const QString &moduleId, const QString &key, const QVariant &value) {
    if (moduleId == QLatin1String("com.240mp.local_files") && key == QLatin1String("media_directory"))
        setMediaRoot(value.toString());
}

QVariantList LocalFilesBackend::getItems(const QString &path) {
    QVariantList result;
    QDir dir(path);
    if (!dir.exists()) {
        qWarning("[LocalFiles] directory not found: %s", qPrintable(path));
        return result;
    }
    // Validate against the media root lexically (absolutePath cleans "." / ".."
    // without resolving symlinks) so intentional symlinks placed inside the media
    // root are followed, while ".." traversal out of the root is still blocked.
    QString clean = QDir(path).absolutePath();
    QString root  = QDir(m_mediaRoot).absolutePath();
    bool inside = (clean == root) ||
                  clean.startsWith(root.endsWith('/') ? root : root + '/');
    if (!inside) {
        qWarning("[LocalFiles] path escapes media root: %s", qPrintable(path));
        return result;
    }

    for (const QString &name : dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
        if (isPlaylist(name)) {
            QString innerPath = dir.absoluteFilePath(name) + "/" + name;
            if (QFileInfo::exists(innerPath)) {
                QVariantMap item;
                item["name"]     = name;
                item["path"]     = innerPath;
                item["isFolder"] = false;
                result.append(item);
                continue;
            }
        }
        QVariantMap item;
        item["name"]     = name;
        item["path"]     = dir.absoluteFilePath(name);
        item["isFolder"] = true;
        result.append(item);
    }

    for (const QString &name : dir.entryList(QDir::Files, QDir::Name)) {
        if (!kMediaExts.contains(QFileInfo(name).suffix().toLower())) continue;
        QVariantMap item;
        item["name"]     = name;
        item["path"]     = dir.absoluteFilePath(name);
        item["isFolder"] = false;
        result.append(item);
    }
    return result;
}
