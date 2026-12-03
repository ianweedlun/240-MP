// MPV-CONF-INCLUDE-SHADOW-01 — checked-in two-sided gate driver.
//
// Both arms compile this file verbatim. The ONLY difference is the include
// path for "MpvBasicOptions.h" (and the .cpp compiled beside it):
//   RED   -> src/tests/mpvconf-include-shadow/red — sha256-pinned verbatim
//            pre-fix sources at 7703a5e, where an include shadows the edit.
//   GREEN -> src/util — the shipped product sources, with the fix.
// Every case below goes through the real consumer pair: setUiValue() writes
// the fixture, then effectiveTokens() reads it back from that same path.
// The orchestrator (run_mpvconf_include_shadow_guard.py) asserts the outcomes.
#include "MpvBasicOptions.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <QVariantMap>

#include <cstring>

namespace {

QString gRoot;
QString gArm;

struct ManagedCase {
    const char *name;
    const char *key;
    const char *option;
    const char *initial;    // main-file raw value before the include
    const char *shadow;     // included-file raw value (wins on RED)
    const char *shadowToken;// effectiveTokens() token for `shadow`
    const char *editToken;  // menu token written by setUiValue()
    const char *editRaw;    // mpv value written for editToken
};

// The four managed keys use their real option names and menu-token mappings
// from src/util/MpvBasicOptions.cpp: replaygain/deinterlace/audio-channels are
// ChoiceRows, audio-gain is the NumericRow where tokens are plain numbers.
const ManagedCase kManaged[] = {
    {"audio_gain",     "audio_gain",     "audio-gain",     "0",  "8",      "8",      "2",    "2"},
    {"replaygain",     "replaygain",     "replaygain",     "off","album",  "Album",  "Track", "track"},
    {"deinterlace",    "deinterlace",    "deinterlace",    "no", "yes",    "On",     "Auto",  "auto"},
    {"audio_channels", "audio_channels", "audio-channels", "max","stereo", "Stereo", "Mono",  "1"},
};
const int kManagedCount = sizeof(kManaged) / sizeof(kManaged[0]);

bool writeAll(const QString &path, const QString &text)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    const QByteArray bytes = text.toUtf8();
    const qint64 n = f.write(bytes);
    f.close();
    return n == bytes.size();
}

QString readAll(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return QString();
    const QString s = QString::fromUtf8(f.readAll());
    f.close();
    return s;
}

QString freshDir(const QString &name)
{
    const QString dir = gRoot + QLatin1Char('/') + name;
    QDir d(dir);
    if (d.exists())
        d.removeRecursively();
    QDir().mkpath(dir);
    return dir;
}

QJsonObject shadowCase(const ManagedCase &c)
{
    const QString dir = freshDir(QStringLiteral("shadow_") + QString::fromLatin1(c.name));
    const QString conf = dir + QStringLiteral("/mpv.conf");
    const QString inc = dir + QStringLiteral("/more.conf");
    writeAll(conf, QString::fromLatin1(c.option) + QLatin1Char('=') +
                   QString::fromLatin1(c.initial) + QStringLiteral("\ninclude <more.conf>\n"));
    writeAll(inc, QString::fromLatin1(c.option) + QLatin1Char('=') +
                  QString::fromLatin1(c.shadow) + QLatin1Char('\n'));

    const QString key = QString::fromLatin1(c.key);
    const QString before = mpvopts::effectiveTokens(conf).value(key).toString();
    const bool ok = mpvopts::setUiValue(conf, key, QString::fromLatin1(c.editToken));
    const QString fileAfter = readAll(conf);
    const QString after = mpvopts::effectiveTokens(conf).value(key).toString();
    const bool invariant = (after == QString::fromLatin1(c.editToken));

    qInfo().noquote() << QStringLiteral("[%1] SHADOW %2 before=%3 ok=%4 after=%5 expected=%6 invariant=%7")
                         .arg(gArm, QString::fromLatin1(c.name), before,
                              ok ? QStringLiteral("true") : QStringLiteral("false"),
                              after, QString::fromLatin1(c.editToken),
                              invariant ? QStringLiteral("PASS") : QStringLiteral("FAIL"));

    QJsonObject j;
    j[QStringLiteral("name")] = QStringLiteral("shadow_") + QString::fromLatin1(c.name);
    j[QStringLiteral("key")] = key;
    j[QStringLiteral("before")] = before;
    j[QStringLiteral("shadowToken")] = QString::fromLatin1(c.shadowToken);
    j[QStringLiteral("ok")] = ok;
    j[QStringLiteral("fileAfter")] = fileAfter;
    j[QStringLiteral("after")] = after;
    j[QStringLiteral("expected")] = QString::fromLatin1(c.editToken);
    j[QStringLiteral("editRaw")] = QString::fromLatin1(c.editRaw);
    j[QStringLiteral("invariant")] = invariant;
    return j;
}

QJsonObject controlPlain()
{
    const QString dir = freshDir(QStringLiteral("control_plain"));
    const QString conf = dir + QStringLiteral("/mpv.conf");
    writeAll(conf, QStringLiteral("audio-gain=0\n"));
    const bool ok = mpvopts::setUiValue(conf, QStringLiteral("audio_gain"), QStringLiteral("2"));
    const QString fileAfter = readAll(conf);
    const QString after = mpvopts::effectiveTokens(conf).value(QStringLiteral("audio_gain")).toString();
    const bool pass = ok && after == QStringLiteral("2") &&
                      fileAfter == QStringLiteral("audio-gain=2\n");
    qInfo().noquote() << QStringLiteral("[%1] CONTROL plain after=%2 pass=%3")
                         .arg(gArm, after, pass ? QStringLiteral("PASS") : QStringLiteral("FAIL"));
    QJsonObject j;
    j[QStringLiteral("name")] = QStringLiteral("control_plain");
    j[QStringLiteral("ok")] = ok;
    j[QStringLiteral("fileAfter")] = fileAfter;
    j[QStringLiteral("after")] = after;
    j[QStringLiteral("expectedFile")] = QStringLiteral("audio-gain=2\n");
    j[QStringLiteral("pass")] = pass;
    return j;
}

QJsonObject controlAbsent()
{
    const QString dir = freshDir(QStringLiteral("control_absent"));
    const QString conf = dir + QStringLiteral("/mpv.conf");
    writeAll(conf, QStringLiteral("include <more.conf>\n"));
    writeAll(dir + QStringLiteral("/more.conf"), QStringLiteral("audio-gain=8\n"));
    const bool ok = mpvopts::setUiValue(conf, QStringLiteral("audio_gain"), QStringLiteral("2"));
    const QString fileAfter = readAll(conf);
    const QString after = mpvopts::effectiveTokens(conf).value(QStringLiteral("audio_gain")).toString();
    const bool pass = ok && after == QStringLiteral("2") &&
                      fileAfter == QStringLiteral("include <more.conf>\naudio-gain=2\n");
    qInfo().noquote() << QStringLiteral("[%1] CONTROL absent after=%2 pass=%3")
                         .arg(gArm, after, pass ? QStringLiteral("PASS") : QStringLiteral("FAIL"));
    QJsonObject j;
    j[QStringLiteral("name")] = QStringLiteral("control_absent");
    j[QStringLiteral("ok")] = ok;
    j[QStringLiteral("fileAfter")] = fileAfter;
    j[QStringLiteral("after")] = after;
    j[QStringLiteral("expectedFile")] = QStringLiteral("include <more.conf>\naudio-gain=2\n");
    j[QStringLiteral("pass")] = pass;
    return j;
}

// Legacy "Mpv Conf" save: no managed key assignment exists, so the file must
// stay byte-identical and effectiveTokens() must not change.
QJsonObject controlNoKeys()
{
    const QString dir = freshDir(QStringLiteral("control_nokeys"));
    const QString conf = dir + QStringLiteral("/mpv.conf");
    const QString initial = QStringLiteral("# no managed keys\nvo=gpu\n");
    writeAll(conf, initial);
    const QVariantMap tokensBefore = mpvopts::effectiveTokens(conf);
    const bool ok = mpvopts::setUiValue(conf, QStringLiteral("audio_gain"), QStringLiteral("Mpv Conf"));
    const QVariantMap tokensAfter = mpvopts::effectiveTokens(conf);
    const QString fileAfter = readAll(conf);
    const bool pass = ok && tokensBefore == tokensAfter && fileAfter == initial &&
                      tokensBefore.value(QStringLiteral("audio_gain")).toString() == QStringLiteral("0");
    qInfo().noquote() << QStringLiteral("[%1] CONTROL nokeys byteIdentical=%2 pass=%3")
                         .arg(gArm, fileAfter == initial ? QStringLiteral("true") : QStringLiteral("false"),
                              pass ? QStringLiteral("PASS") : QStringLiteral("FAIL"));
    QJsonObject j;
    j[QStringLiteral("name")] = QStringLiteral("control_nokeys");
    j[QStringLiteral("ok")] = ok;
    j[QStringLiteral("fileAfter")] = fileAfter;
    j[QStringLiteral("expectedFile")] = initial;
    j[QStringLiteral("tokensBefore")] = QJsonObject::fromVariantMap(tokensBefore);
    j[QStringLiteral("tokensAfter")] = QJsonObject::fromVariantMap(tokensAfter);
    j[QStringLiteral("pass")] = pass;
    return j;
}

QJsonObject controlUnknown()
{
    const QString dir = freshDir(QStringLiteral("control_unknown"));
    const QString conf = dir + QStringLiteral("/mpv.conf");
    const QString initial = QStringLiteral("audio-gain=0\n");
    writeAll(conf, initial);
    const QVariantMap tokensBefore = mpvopts::effectiveTokens(conf);
    const bool ok = mpvopts::setUiValue(conf, QStringLiteral("audio_gain"), QStringLiteral("99"));
    const QVariantMap tokensAfter = mpvopts::effectiveTokens(conf);
    const QString fileAfter = readAll(conf);
    const bool pass = !ok && fileAfter == initial && tokensBefore == tokensAfter;
    qInfo().noquote() << QStringLiteral("[%1] CONTROL unknown ok=%2 (expect false) byteIdentical=%3 pass=%4")
                         .arg(gArm, ok ? QStringLiteral("true") : QStringLiteral("false"),
                              fileAfter == initial ? QStringLiteral("true") : QStringLiteral("false"),
                              pass ? QStringLiteral("PASS") : QStringLiteral("FAIL"));
    QJsonObject j;
    j[QStringLiteral("name")] = QStringLiteral("control_unknown");
    j[QStringLiteral("ok")] = ok;
    j[QStringLiteral("fileAfter")] = fileAfter;
    j[QStringLiteral("expectedFile")] = initial;
    j[QStringLiteral("tokensBefore")] = QJsonObject::fromVariantMap(tokensBefore);
    j[QStringLiteral("tokensAfter")] = QJsonObject::fromVariantMap(tokensAfter);
    j[QStringLiteral("pass")] = pass;
    return j;
}

// Informational only: the audit card decides whether include=<file> becomes
// supported. Never asserted here so that either decision keeps the gate valid.
QJsonObject includeEqualsObservation()
{
    const QString dir = freshDir(QStringLiteral("include_equals"));
    const QString conf = dir + QStringLiteral("/mpv.conf");
    writeAll(conf, QStringLiteral("audio-gain=0\ninclude=more.conf\n"));
    writeAll(dir + QStringLiteral("/more.conf"), QStringLiteral("audio-gain=8\n"));
    const QString token = mpvopts::effectiveTokens(conf).value(QStringLiteral("audio_gain")).toString();
    qInfo().noquote() << QStringLiteral("[%1] INCLUDE_EQUALS token=%2 (informational)").arg(gArm, token);
    QJsonObject j;
    j[QStringLiteral("token")] = token;
    return j;
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc < 3) {
        qCritical() << "usage: driver <arm> <root-dir>";
        return 2;
    }
    gArm = QString::fromLocal8Bit(argv[1]);
    gRoot = QString::fromLocal8Bit(argv[2]);
    if (!QDir().mkpath(gRoot)) {
        qCritical() << "cannot create root dir" << gRoot;
        return 3;
    }

    QJsonArray cases;
    for (int i = 0; i < kManagedCount; ++i)
        cases.append(shadowCase(kManaged[i]));
    cases.append(controlPlain());
    cases.append(controlAbsent());
    cases.append(controlNoKeys());
    cases.append(controlUnknown());

    QJsonObject out;
    out[QStringLiteral("arm")] = gArm;
    out[QStringLiteral("cases")] = cases;
    out[QStringLiteral("extra")] = includeEqualsObservation();

    QFile f(gRoot + QStringLiteral("/") + gArm + QStringLiteral("_cases.json"));
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        qCritical() << "cannot write results in" << gRoot;
        return 4;
    }
    f.write(QJsonDocument(out).toJson(QJsonDocument::Indented));
    f.close();
    qInfo().noquote() << QStringLiteral("[%1] %2 cases written").arg(gArm).arg(cases.size());
    return 0;
}
