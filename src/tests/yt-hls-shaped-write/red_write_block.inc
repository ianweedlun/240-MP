                const QString path = QDir::tempPath() + QStringLiteral("/240mp-yt-hls-")
                                     + videoId + QStringLiteral(".m3u8");
                QFile f(path);
                if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                    f.write(shaped.toUtf8());
                    f.close();
                    playlistPath = path;
                }
