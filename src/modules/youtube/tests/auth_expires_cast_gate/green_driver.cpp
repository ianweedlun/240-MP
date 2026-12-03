// GREEN driver: compiles the REAL product YouTubeBackend.cpp + resolver and
// drives the real ensureAuthLoaded(), signedIn(), check_signin(), saveAuthFile()
// and the YtAuthGate.h predicate. Qt headers precede the private-access seam so
// the define only relaxes the backend header (no layout change).
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QNetworkReply>
#include <QObject>
#include <QString>
#include <QTemporaryDir>

#include <cmath>
#include <cstring>

#include "cases.h"
#include "util/YtAuthGate.h"

#define private public
#include "../../YouTubeBackend.h"
#undef private

namespace {

QString writeFixture(const QString &dir, const std::string &c, qint64 now,
                     bool withRefresh)
{
    QJsonObject doc = gate::docFor(c, now);
    if (!withRefresh)
        doc.remove(QStringLiteral("refresh"));
    const QString path = dir + QStringLiteral("/youtube_auth.json");
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        std::fprintf(stderr, "cannot seed auth fixture for %s\n", c.c_str());
        return path;
    }
    f.write(QJsonDocument(doc).toJson(QJsonDocument::Compact));
    f.close();
    return path;
}

gate::Result runCase(const char *name, qint64 now, const QString &dir)
{
    gate::Result r;
    r.name = name;
    const bool wantsRefresh = gate::docFor(name, now).contains(QStringLiteral("refresh"));
    writeFixture(dir, name, now, wantsRefresh);

    YouTubeBackend b(QString(), dir);
    b.ensureAuthLoaded();
    // m_refreshInFlight is set synchronously before the QNAM post, so this
    // proves refresh arming without waiting on (or reaching) the network.
    r.refreshArmed = b.m_refreshInFlight ? 1 : 0;
    const auto replies = b.findChildren<QNetworkReply *>();
    for (QNetworkReply *reply : replies)
        reply->abort();

    r.epoch = b.m_accessExpiresEpoch;
    r.invalid = b.m_accessExpiresInvalid ? 1 : 0;
    r.accepted = (r.epoch > 0) ? 1 : 0;
    r.expired = ytauth::accessExpired(r.epoch, now) ? 1 : 0;

    r.signedInNoRefresh = b.signedIn() ? 1 : 0;
    r.checkSigninNoRefresh = b.check_signin().value(QStringLiteral("signedIn")).toBool() ? 1 : 0;
    if (b.m_refreshToken.isEmpty())
        b.m_refreshToken = QStringLiteral("RT");   // presence path, no network
    r.signedInWithRefresh = b.signedIn() ? 1 : 0;

    if (!std::strcmp(name, "ctrl_reload")) {
        const qint64 first = r.epoch;
        writeFixture(dir, "ctrl_past", now, false);
        b.ensureAuthLoaded();  // mAuthLoaded guard: must be a no-op
        r.reloadSame = (b.m_accessExpiresEpoch == first) ? 1 : 0;
    }

    b.saveAuthFile();
    QFile savedFile(dir + QStringLiteral("/youtube_auth.json"));
    QByteArray savedJson;
    if (savedFile.open(QIODevice::ReadOnly))
        savedJson = savedFile.readAll();
    QJsonParseError pe;
    const QJsonObject saved = QJsonDocument::fromJson(savedJson, &pe).object();
    r.savedHasExpires = saved.contains(QStringLiteral("expires")) ? 1 : 0;
    if (!std::strcmp(name, "ctrl_save_roundtrip")) {
        const QJsonValue v = saved.value(QStringLiteral("expires"));
        r.roundTripSame = (v.isDouble() && std::fabs(v.toDouble() - double(r.epoch)) < 0.5) ? 1 : 0;
    }
    return r;
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QTemporaryDir dir;
    if (!dir.isValid()) {
        std::fprintf(stderr, "cannot create temporary data root\n");
        return 2;
    }
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const char *filter = argc > 1 ? argv[1] : nullptr;
    for (const char *name : gate::kCaseNames) {
        if (filter && std::strcmp(name, filter) != 0)
            continue;
        gate::emitResult(runCase(name, now, dir.path()));
    }
    return 0;
}
