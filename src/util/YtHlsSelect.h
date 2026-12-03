#pragma once

// Live HLS master-playlist shaping (#128). YouTube live events expose only
// HLS renditions (video-only variants plus separate audio groups); the
// Media playlists are video-only itags plus separate audio groups; this pure
// helper rewrites a master playlist down to a SINGLE presentation — the best
// variant at or below the resolution cap plus its bound audio rendition — so
// mpv's ffmpeg demuxer plays one HLS stream with internal A/V sync. Emitting
// every sub-cap variant made ffmpeg serially probe a segment from each at
// startup (the measured ~20 s load on the Pi) and keep re-fetching all their
// live playlists, so each 2 s DVR segment took ~3.7 s and the buffer drained;
// one variant starts in ~4 s with A/V intact.
//
// Scope: the tags YouTube masters actually carry (#EXTM3U, #EXT-X-VERSION,
// #EXT-X-MEDIA audio renditions, #EXT-X-STREAM-INF + URI). Unknown tags are
// dropped; the rewrite is deliberately minimal, not a general HLS editor.
//
// Copyright 2026 Ian Weedlund
// This file is part of 240-mp and is licensed under the terms of the 240-mp Textual Artifact License (TAG).
// See the LICENSE file in the project root, or run: <git tag --get-at-tag artifact>

#include <QRegularExpression>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVector>

namespace ythls {

struct Variant {
    int height = 0;          // from RESOLUTION=WxH; 0 when absent
    int bandwidth = 0;       // from BANDWIDTH; 0 when absent
    QString infLine;         // original #EXT-X-STREAM-INF line, attrs verbatim
    QString uri;             // raw URI line as written
    QString audioGroup;      // AUDIO="group" attr, empty when absent
};

struct MediaRendition {
    QString groupId;         // GROUP-ID attr
    QString tagLine;         // original #EXT-X-MEDIA line
    QString uri;             // URI attr value, empty when absent
};

// Quote-aware comma split: CODECS="avc1.4d400c,mp4a.40.2" must stay one attr.
inline QStringList splitAttrs(const QString &s)
{
    QStringList out;
    QString cur;
    bool inQuotes = false;
    for (const QChar c : s) {
        if (c == QLatin1Char('"')) {
            inQuotes = !inQuotes;
            cur.append(c);
        } else if (c == QLatin1Char(',') && !inQuotes) {
            out.append(cur);
            cur.clear();
        } else {
            cur.append(c);
        }
    }
    if (!cur.isEmpty())
        out.append(cur);
    return out;
}

inline QString attrValue(const QStringList &attrs, const QString &key)
{
    const QString prefix = key + QLatin1Char('=');
    for (const QString &a : attrs) {
        if (a.startsWith(prefix)) {
            QString v = a.mid(prefix.size());
            if (v.startsWith(QLatin1Char('"')) && v.endsWith(QLatin1Char('"')) && v.size() >= 2)
                v = v.mid(1, v.size() - 2);
            return v;
        }
    }
    return QString();
}

inline QString absolutize(const QString &uri, const QUrl &base)
{
    return base.resolved(QUrl(uri)).toString();
}

// The shaped playlist is handed to mpv with --ytdl=no, so a URI with any other
// scheme would be opened as a local file or a non-network resource. QUrl::resolved()
// leaves absolute URIs untouched, so check the scheme after resolving.
inline bool isHttpUrl(const QString &resolvedString)
{
    const QString scheme = QUrl(resolvedString).scheme().toLower();
    return scheme == QLatin1String("http") || scheme == QLatin1String("https");
}

// Returns the rewritten master playlist, or an empty string when the input is
// not a usable master (no #EXTM3U header, no variant, invalid cap). The output
// is a single-presentation master: it keeps ONLY the best variant at or below
// the cap and the audio rendition its AUDIO group references — the minimum an
// HLS client needs for synchronized A/V. Emitting multiple variants made
// ffmpeg probe a segment from every one at startup (the measured ~20 s load)
// and re-fetch all their live playlists each cycle (the underrun cadence). On
// a fixed-resolution display there is no adaptive benefit, so a single variant
// plays immediately with A/V intact. When no variant fits the cap the lowest
// known resolution still wins — a live event must play rather than fail;
// variants without RESOLUTION fall back to the lowest BANDWIDTH. URIs are
// absolutized against baseUrl.
inline QString filterMaster(const QString &master, const QUrl &baseUrl, int maxHeight)
{
    if (maxHeight <= 0 || !baseUrl.isValid())
        return QString();

    QString body = master;
    if (body.startsWith(QChar(0xFEFF)))
        body.remove(0, 1);

    QVector<Variant> variants;
    QVector<MediaRendition> renditions;
    QString versionLine;
    bool sawHeader = false;
    bool pendingInf = false;
    Variant pending;

    const QStringList lines = body.split(QLatin1Char('\n'));
    for (const QString &raw : lines) {
        const QString line = raw.trimmed();
        if (line.isEmpty())
            continue;
        if (line.startsWith(QLatin1Char('#'))) {
            if (line == QLatin1String("#EXTM3U")) {
                sawHeader = true;
            } else if (line.startsWith(QLatin1String("#EXT-X-VERSION:")) && versionLine.isEmpty()) {
                versionLine = line;
            } else if (line.startsWith(QLatin1String("#EXT-X-STREAM-INF:"))) {
                pendingInf = true;
                pending = Variant();
                pending.infLine = line;
                const QStringList attrs = splitAttrs(line.mid(QStringLiteral("#EXT-X-STREAM-INF:").size()));
                const QString res = attrValue(attrs, QStringLiteral("RESOLUTION"));
                const int x = res.indexOf(QLatin1Char('x'));
                if (x > 0)
                    pending.height = res.mid(x + 1).toInt();
                pending.bandwidth = attrValue(attrs, QStringLiteral("BANDWIDTH")).toInt();
                pending.audioGroup = attrValue(attrs, QStringLiteral("AUDIO"));
            } else if (line.startsWith(QLatin1String("#EXT-X-MEDIA:"))) {
                const QStringList attrs = splitAttrs(line.mid(QStringLiteral("#EXT-X-MEDIA:").size()));
                if (attrValue(attrs, QStringLiteral("TYPE")) == QLatin1String("AUDIO")) {
                    MediaRendition r;
                    r.groupId = attrValue(attrs, QStringLiteral("GROUP-ID"));
                    r.tagLine = line;
                    r.uri = attrValue(attrs, QStringLiteral("URI"));
                    // A non-http(s) rendition would be rewritten into the playlist
                    // verbatim; drop it instead of letting mpv open it locally.
                    if (!r.uri.isEmpty() && !isHttpUrl(absolutize(r.uri, baseUrl)))
                        continue;
                    renditions.append(r);
                }
            }
            continue;
        }
        // Non-comment line: the URI of a pending STREAM-INF.
        if (pendingInf) {
            pending.uri = line;
            // Filter before selection so a rejected URI can never become the
            // lowest-known-resolution/bandwidth fallback and reach the output.
            if (isHttpUrl(absolutize(pending.uri, baseUrl)))
                variants.append(pending);
            pendingInf = false;
        }
    }

    if (!sawHeader || variants.isEmpty())
        return QString();

    // Single-presentation master: emit exactly ONE variant. Live YouTube HLS
    // keeps video (its own itag) and audio (a separate EXT-X-MEDIA playlist)
    // apart, so the minimum faithful A/V presentation is one video variant
    // plus its bound audio group. Emitting every sub-cap variant gave ffmpeg's
    // HLS demuxer an ABR buffet: it serially fetched a segment from EACH kept
    // variant at startup (~20 s to first frame on the Pi) and re-opened all
    // their media playlists every refresh cycle, so each 2 s DVR segment took
    // ~3.7 s and the buffer drained. A fixed-resolution display has no ABR
    // value; collapsing to one variant cuts startup to ~4 s with A/V intact.
    const Variant *chosen = nullptr;
    for (const Variant &v : variants) {
        if (v.height <= 0 || v.height > maxHeight)
            continue;
        if (!chosen || v.height > chosen->height
            || (v.height == chosen->height && v.bandwidth > chosen->bandwidth))
            chosen = &v;
    }
    if (!chosen) {
        // Fallback: lowest known resolution regardless of cap, else the lowest
        // BANDWIDTH when no variant carries RESOLUTION — a live event must play
        // rather than fail when every variant exceeds the cap.
        const Variant *byRes = nullptr, *byBw = nullptr;
        for (const Variant &v : variants) {
            if (v.height > 0 && (!byRes || v.height < byRes->height))
                byRes = &v;
            if (v.bandwidth > 0 && (!byBw || v.bandwidth < byBw->bandwidth))
                byBw = &v;
        }
        chosen = byRes ? byRes : byBw;
        if (!chosen)
            return QString();
    }
    QVector<const Variant *> kept{chosen};

    QSet<QString> usedGroups;
    if (!chosen->audioGroup.isEmpty())
        usedGroups.insert(chosen->audioGroup);

    QString out = QStringLiteral("#EXTM3U\n");
    if (!versionLine.isEmpty())
        out += versionLine + QLatin1Char('\n');
    static const QRegularExpression uriAttr(QStringLiteral("URI=\"[^\"]*\""));
    for (const MediaRendition &r : renditions) {
        if (!usedGroups.contains(r.groupId))
            continue;
        QString tag = r.tagLine;
        if (!r.uri.isEmpty())
            tag.replace(uriAttr, QStringLiteral("URI=\"%1\"").arg(absolutize(r.uri, baseUrl)));
        out += tag + QLatin1Char('\n');
    }
    for (const Variant *v : kept) {
        out += v->infLine + QLatin1Char('\n');
        out += absolutize(v->uri, baseUrl) + QLatin1Char('\n');
    }
    return out;
}

} // namespace ythls
