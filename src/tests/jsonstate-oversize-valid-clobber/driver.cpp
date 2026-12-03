// STATE-OVERSIZE-VALID-CLOBBER-01 — checked-in two-sided gate driver.
//
// Both arms compile this file verbatim. The ONLY difference is the include
// path for "JsonStateFile.h":
//   RED   -> src/tests/jsonstate-oversize-valid-clobber/red  (sha256-pinned
//            verbatim shipped header at a4bfc04, sha 02c01ba) — classifies an
//            oversize file as ParseError and quarantines+deletes it.
//   GREEN -> src/tests/jsonstate-oversize-valid-clobber/green (fixed header,
//            sha fc13a26) — classifies an oversize file as ReadError and
//            leaves it byte-for-byte untouched.
//
// Every case writes its fixture, calls jsonstate::load(), and reports the
// observed status / live-file / quarantine state. The orchestrator
// (run_jsonstate_oversize_valid_clobber.py) applies the per-arm contract and
// the cross-arm negative controls.
//
// The generated fixtures are also written out verbatim so the orchestrator
// can re-parse the "valid" cases with an independent parser (Python's json)
// and confirm they are real, fully-valid JSON above the size thresholds.
#include "JsonStateFile.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

#include <cstdio>

namespace {

// Build a genuinely valid JSON object whose serialized size is ~targetBytes.
// `pad` is a large string inside a field that indented serialization pushes
// over the target. The orchestrator re-parses the produced bytes with an
// independent parser to prove validity.
QByteArray padObject(int targetBytes)
{
    QJsonObject o;
    o[QStringLiteral("deviceId")] =
        QStringLiteral("11111111-2222-3333-4444-555555555555");
    QJsonArray ch;
    ch.append(QJsonObject{{QStringLiteral("number"), 1}});
    ch.append(QJsonObject{{QStringLiteral("number"), 2}});
    o[QStringLiteral("modules")] = QJsonObject{
        {QStringLiteral("com.240mp.virtual_channels"),
         QJsonObject{{QStringLiteral("channels"), ch}}}};
    o[QStringLiteral("pad")] = QString(targetBytes - 300, QLatin1Char('x'));
    return QJsonDocument(o).toJson(QJsonDocument::Indented);
}

struct Case {
    const char *name;
    QByteArray bytes;
    bool expectValid; // fixture is real JSON and must re-parse independently (valid_small / valid_oversize)
};

// Emit one JSON object describing load()'s observed outcome for a case, and
// write the fixture bytes verbatim so the orchestrator can independently
// validate the valid fixtures.
QJsonObject runCase(const Case &c, const QString &dir)
{
    const QString path = dir + QLatin1Char('/') + QString::fromLatin1(c.name) + QStringLiteral(".json");
    const QString fixtureName = QStringLiteral("fixt_") + QString::fromLatin1(c.name) + QStringLiteral(".json");
    const QString fixturePath = dir + QLatin1Char('/') + fixtureName;
    {
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            std::printf("FAIL open %s\n", c.name);
        } else if (f.write(c.bytes) != c.bytes.size()) {
            std::printf("FAIL write %s\n", c.name);
        }
    }
    // Emit the exact fixture bytes verbatim for independent validation.
    {
        QFile f(fixturePath);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
            std::printf("FAIL open fixture %s\n", c.name);
        else if (f.write(c.bytes) != c.bytes.size())
            std::printf("FAIL write fixture %s\n", c.name);
    }

    const qint64 before = QFileInfo(path).size();
    const jsonstate::LoadResult lr = jsonstate::load(path);
    const bool liveExists = QFileInfo::exists(path);
    const qint64 liveAfter = liveExists ? QFileInfo(path).size() : -1;
    const QString corrupt = jsonstate::quarantinePathFor(path);
    const bool corruptExists = QFileInfo::exists(corrupt);
    const qint64 corruptSize = corruptExists ? QFileInfo(corrupt).size() : -1;
    bool corruptParses = false;
    if (corruptExists) {
        QFile cf(corrupt);
        if (cf.open(QIODevice::ReadOnly))
            corruptParses = QJsonDocument::fromJson(cf.readAll()).isObject();
    }

    std::printf("%-16s before=%lld status=%s liveAfter=%lld corruptExists=%d "
                "corruptSize=%lld corruptParses=%d\n",
                c.name, static_cast<long long>(before), qPrintable(jsonstate::statusText(lr.status)),
                static_cast<long long>(liveAfter), int(corruptExists),
                static_cast<long long>(corruptSize), int(corruptParses));

    QJsonObject j;
    j[QStringLiteral("name")] = QString::fromLatin1(c.name);
    j[QStringLiteral("before")] = before;
    j[QStringLiteral("status")] = jsonstate::statusText(lr.status);
    j[QStringLiteral("liveExists")] = liveExists;
    j[QStringLiteral("liveAfter")] = liveAfter;
    j[QStringLiteral("corruptExists")] = corruptExists;
    j[QStringLiteral("corruptSize")] = corruptSize;
    j[QStringLiteral("corruptParses")] = corruptParses;
    j[QStringLiteral("fixturePath")] = fixturePath;
    j[QStringLiteral("fixtureValid")] = c.expectValid;
    return j;
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <arm> <outdir>\n", argv[0]);
        return 2;
    }
    const QString dir = QString::fromLocal8Bit(argv[2]);
    QDir().mkpath(dir);

    const Case kCases[] = {
        {"valid_small", padObject(2048), true},
        {"valid_oversize", padObject(200 * 1024), true},
        {"corrupt_small", QByteArray("{"), false},
        {"corrupt_oversize", QByteArray(200 * 1024, '#'), false},
    };

    QJsonArray cases;
    for (const Case &c : kCases)
        cases.append(runCase(c, dir));

    QFile out(dir + QStringLiteral("/cases.json"));
    const QByteArray doc = QJsonDocument(cases).toJson(QJsonDocument::Indented);
    const qint64 outSize = out.open(QIODevice::WriteOnly | QIODevice::Truncate)
        ? out.write(doc) : -1;
    if (outSize != doc.size()) {
        std::fprintf(stderr, "failed to write cases.json\n");
        return 1;
    }
    return 0;
}
