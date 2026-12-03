#pragma once

// Shared case table for the yt-hls-scheme-guard two-sided gate. This header is
// compiled BYTE-IDENTICALLY into both the RED and GREEN driver arms; only the
// include path for "YtHlsSelect.h" differs. Six discriminators exercise the
// defect (a non-http(s) URI must not survive shaping) and ten healthy controls
// must stay byte-for-byte unchanged. The expected shape of every case is
// asserted in run_yt_hls_scheme_guard.py, never in this table.
#include <QList>
#include <QString>
#include <QUrl>

struct Case {
    const char *name;
    QString master;
    QUrl base;
    int cap;
};

inline QList<Case> allCases()
{
    const QUrl base(QStringLiteral("https://good.example/master.m3u8"));
    const QUrl otherBase(QStringLiteral("https://cdn.example.tv/live/master.m3u8"));
    return {
        // ---- 6 discriminators: a non-http(s) scheme must NOT survive shaping ----
        {"file-uri-rendition",
         QStringLiteral("#EXTM3U\n#EXT-X-VERSION:3\n"
             "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a\",NAME=\"en\",URI=\"file:///etc/passwd\"\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=1000000,RESOLUTION=1280x720,AUDIO=\"a\"\n"
             "https://good.example/720.m3u8\n"), base, 720},

        {"data-uri-variant",
         QStringLiteral("#EXTM3U\n#EXT-X-VERSION:3\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=1000000,RESOLUTION=1280x720\n"
             "https://good.example/720.m3u8\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=200000,RESOLUTION=480x360\n"
             "data:text/html,hello\n"), base, 720},

        {"ftp-uri-rendition",
         QStringLiteral("#EXTM3U\n#EXT-X-VERSION:3\n"
             "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a\",NAME=\"en\",URI=\"ftp://evil.example/pub/aac\"\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=1000000,RESOLUTION=1280x720,AUDIO=\"a\"\n"
             "https://good.example/720.m3u8\n"), base, 720},

        {"rtsp-uri-variant",
         QStringLiteral("#EXTM3U\n#EXT-X-VERSION:3\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=1000000,RESOLUTION=1280x720\n"
             "https://good.example/720.m3u8\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=200000,RESOLUTION=480x360\n"
             "rtsp://evil.example/live\n"), base, 720},

        {"javascript-uri-rendition",
         QStringLiteral("#EXTM3U\n#EXT-X-VERSION:3\n"
             "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a\",NAME=\"en\",URI=\"javascript:alert(1)\"\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=1000000,RESOLUTION=1280x720,AUDIO=\"a\"\n"
             "https://good.example/720.m3u8\n"), base, 720},

        {"only-variant-file-uri",
         QStringLiteral("#EXTM3U\n#EXT-X-VERSION:3\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=200000,RESOLUTION=480x360\n"
             "file:///etc/passwd\n"), base, 720},

        // ---- 10 healthy controls: gate_ok=true AND red/green shaped bytes equal ----
        {"plain-https",
         QStringLiteral("#EXTM3U\n#EXT-X-VERSION:3\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=1000000,RESOLUTION=1280x720\n"
             "https://good.example/720.m3u8\n"), base, 720},

        {"relative-variants",
         QStringLiteral("#EXTM3U\n#EXT-X-VERSION:3\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=1000000,RESOLUTION=1280x720\n"
             "720.m3u8\n"), base, 720},

        {"relative-audio-uri",
         QStringLiteral("#EXTM3U\n#EXT-X-VERSION:3\n"
             "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a\",NAME=\"en\",URI=\"audio/aac.m3u8\"\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=1000000,RESOLUTION=1280x720,AUDIO=\"a\"\n"
             "https://good.example/720.m3u8\n"), base, 720},

        {"no-resolution-fallback",
         QStringLiteral("#EXTM3U\n#EXT-X-VERSION:3\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=900000\n"
             "https://good.example/hi.m3u8\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=200000\n"
             "https://good.example/lo.m3u8\n"), base, 720},

        {"no-audio-group",
         QStringLiteral("#EXTM3U\n#EXT-X-VERSION:3\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=1000000,RESOLUTION=1280x720\n"
             "https://good.example/720.m3u8\n"), base, 720},

        {"empty-master",
         QStringLiteral(""), base, 720},

        {"malformed-no-header",
         QStringLiteral("#EXT-X-VERSION:3\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=1000000,RESOLUTION=1280x720\n"
             "https://good.example/720.m3u8\n"), base, 720},

        {"invalid-cap",
         QStringLiteral("#EXTM3U\n#EXT-X-VERSION:3\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=1000000,RESOLUTION=1280x720\n"
             "https://good.example/720.m3u8\n"), base, 0},

        {"other-base-relative",
         QStringLiteral("#EXTM3U\n#EXT-X-VERSION:3\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=1000000,RESOLUTION=480x360\n"
             "seg/chunk.m3u8\n"), otherBase, 720},

        {"off-host-https",
         QStringLiteral("#EXTM3U\n#EXT-X-VERSION:3\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=1000000,RESOLUTION=1280x720\n"
             "https://cdn.example.tv/live/v720.m3u8\n"), base, 720},
    };
}
