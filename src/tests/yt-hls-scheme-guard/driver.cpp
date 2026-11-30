// Two-sided gate driver. Both arms compile this file verbatim; the ONLY
// difference is the include path for "YtHlsSelect.h":
//   RED   -> src/tests/yt-hls-scheme-guard/red/YtHlsSelect.h (sha256-pinned pin)
//   GREEN -> src/util/YtHlsSelect.h (the shipped product header)
// Cases come from the shared cases.h table, so every arm sees byte-identical
// inputs. The orchestrator (run_yt_hls_scheme_guard.py) asserts the outcomes.
#include "YtHlsSelect.h"
#include "cases.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QString>
#include <QUrl>

// Security invariant: every URI that survives shaping must resolve to http or
// https. A file:///etc/passwd or data: URI reaching the shaped playlist is
// exactly what mpv (launched with --ytdl=no) would then open.
static QJsonObject checkGate(const QString &shaped, const QUrl &base)
{
    QJsonObject gate;
    QJsonArray uris;
    QJsonArray bad;
    static const QRegularExpression uriRe(QStringLiteral("URI=\"([^\"]*)\""));
    const QStringList lines = shaped.split(QLatin1Char('\n'));
    for (const QString &raw : lines) {
        const QString line = raw.trimmed();
        if (line.isEmpty())
            continue;
        QString u;
        if (line.startsWith(QLatin1Char('#'))) {
            if (line.startsWith(QLatin1String("#EXT-X-MEDIA:"))) {
                const QRegularExpressionMatch m = uriRe.match(line);
                if (m.hasMatch())
                    u = m.captured(1);
            }
        } else {
            u = line;
        }
        if (u.isEmpty())
            continue;
        const QUrl resolved = base.resolved(QUrl(u));
        const QString scheme = resolved.scheme().toLower();
        QJsonObject entry;
        entry[QStringLiteral("uri")] = u;
        entry[QStringLiteral("resolved")] = resolved.toString();
        entry[QStringLiteral("scheme")] = scheme;
        uris.append(entry);
        if (scheme != QLatin1String("http") && scheme != QLatin1String("https"))
            bad.append(entry);
    }
    gate[QStringLiteral("uris")] = uris;
    gate[QStringLiteral("bad_uris")] = bad;
    gate[QStringLiteral("gate_ok")] = bad.isEmpty();
    return gate;
}

static bool writeAll(const QString &path, const QByteArray &bytes)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    const qint64 written = f.write(bytes);
    f.close();
    return written == bytes.size();
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc < 3) {
        qCritical() << "usage: driver <arm> <outdir>";
        return 2;
    }
    const QString arm = QString::fromLocal8Bit(argv[1]);
    const QString outdir = QString::fromLocal8Bit(argv[2]);
    if (!QDir().mkpath(outdir)) {
        qCritical() << "cannot create outdir" << outdir;
        return 3;
    }

    QJsonObject result;
    result[QStringLiteral("arm")] = arm;
    QJsonArray casesOut;
    for (const Case &c : allCases()) {
        const QString shaped = ythls::filterMaster(c.master, c.base, c.cap);
        const QString stem = arm + QLatin1Char('_') + QString::fromLatin1(c.name);
        if (!writeAll(outdir + QLatin1Char('/') + stem + QStringLiteral(".m3u8"),
                      shaped.toUtf8())) {
            qCritical() << "cannot write shaped playlist" << c.name;
            return 4;
        }

        QJsonObject j;
        j[QStringLiteral("name")] = QString::fromLatin1(c.name);
        j[QStringLiteral("base")] = c.base.toString();
        j[QStringLiteral("cap")] = c.cap;
        j[QStringLiteral("shaped")] = shaped;
        j[QStringLiteral("gate")] = checkGate(shaped, c.base);
        casesOut.append(j);
    }
    result[QStringLiteral("cases")] = casesOut;

    const QString outPath = outdir + QLatin1Char('/') + arm + QStringLiteral("_cases.json");
    if (!writeAll(outPath, QJsonDocument(result).toJson())) {
        qCritical() << "cannot write" << outPath;
        return 5;
    }
    qInfo().noquote() << "arm" << arm << "cases" << casesOut.size() << "->" << outPath;
    return 0;
}
