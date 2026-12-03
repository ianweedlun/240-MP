#include "VirtualChannelsBackend.h"
#include "FakeMediaServer.h"
#include "FakePlexServer.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QVariantMap>

namespace {

void spin(int ms) {
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}

void writeSchedule(const QString &data, int ch, const QString &src) {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QJsonObject earlier;
    earlier["start"]  = double(now - 2 * 60 * 60 * 1000);
    earlier["dur"]    = double(60 * 60 * 1000);
    earlier["kind"]   = QStringLiteral("programme");
    earlier["src"]    = src;
    earlier["ref"]    = QStringLiteral("crosswalk-earlier");
    earlier["title"]  = QStringLiteral("Earlier");
    QJsonObject slot;
    slot["start"]  = double(now - 90 * 1000);
    slot["dur"]    = double(60 * 60 * 1000);
    slot["kind"]   = QStringLiteral("programme");
    slot["src"]    = src;
    slot["ref"]    = QStringLiteral("crosswalk-ref");
    slot["title"]  = QStringLiteral("Crosswalk");
    QJsonArray slotRows{earlier, slot};
    QJsonObject root;
    root["channel"]      = ch;
    root["seed"]         = 1;
    root["generated_at"] = double(now - 2 * 60 * 60 * 1000);
    root["horizon_end"]  = double(now + 60 * 60 * 1000);
    root["slots"]        = slotRows;
    QDir().mkpath(data + QStringLiteral("/channels/schedule"));
    QFile f(data + QStringLiteral("/channels/schedule/%1.json").arg(ch));
    if (f.open(QIODevice::WriteOnly)) f.write(QJsonDocument(root).toJson());

    QJsonObject channel;
    channel["number"] = ch;
    channel["name"]   = QStringLiteral("Crosswalk channel");
    channel[src]      = QJsonObject{};
    QJsonArray channels{channel};
    QJsonObject catalog;
    catalog["channels"] = channels;
    QFile c(data + QStringLiteral("/channels/channels.json"));
    if (c.open(QIODevice::WriteOnly)) c.write(QJsonDocument(catalog).toJson());
}

QVariantMap plexDetailForSlot() {
    QVariantMap d;
    d[QStringLiteral("ratingKey")] = QStringLiteral("crosswalk-ref");
    d[QStringLiteral("partKey")]   = QStringLiteral("/library/parts/1/1/file.mkv");
    d[QStringLiteral("partId")]    = QStringLiteral("1");
    return d;
}

void armPlex(FakePlexServer &plex) {
    plex.detail = plexDetailForSlot();
    // A transcode legitimately resets the mpv start offset to 0; the gate's
    // 90 s descriptor needs the direct-play path.
    plex.quality = QStringLiteral("auto");
}

struct Sequence {
    int afterA = -1;
    int afterB = -1;
    int slot = -1;
    double start = -1.0;
    QString url;
    QVector<QVariantMap> descriptors;
};

// preview A in flight -> tune B in flight -> release A first.
// `green` selects production tagged delivery; `false` replays the legacy
// untagged path (the pre-fix snapshot's behaviour).
Sequence runCrosswalk(bool green, bool server, const QString &data) {
    Sequence out;
    FakePlexServer plex; armPlex(plex);
    FakeMediaServer media;
    FakePlexServer *p = server ? nullptr : &plex;
    if (p) p->holdReplies = true;
    media.holdReplies = true;

    VirtualChannelsBackend b(data, data,
                             server ? nullptr : &plex,
                             server ? &media : nullptr, nullptr);
    QObject::connect(&b, &VirtualChannelsBackend::playDescriptorReady, &b,
                     [&out](const QVariantMap &m) { out.descriptors.append(m); });

    b.preview_stream(100);
    spin(40);
    b.tune(100);
    spin(40);

    const int heldCount = server ? media.held.size() : p->held.size();
    if (heldCount != 2) return out;

    auto releaseFirst = [&](bool tagged) {
        if (server) { if (tagged) media.releaseHeld(0); else media.releaseLegacy(0); }
        else        { if (tagged) p->releaseHeld(0);   else p->releaseLegacy(0); }
        spin(10);
    };

    releaseFirst(green);
    out.afterA = out.descriptors.size();
    releaseFirst(green);
    out.afterB = out.descriptors.size();
    if (out.afterB > 0) {
        const QVariantMap &m = out.descriptors.first();
        out.slot  = m.value(QStringLiteral("slotIndex")).toInt();
        out.start = m.value(QStringLiteral("startSeconds")).toDouble();
        out.url   = m.value(QStringLiteral("url")).toString();
    }
    return out;
}

// Controls run in both arms. GREEN releases on the production tagged signal;
// the pinned pre-fix snapshot has no tagged slot, so RED replays the legacy
// untagged signal instead.
void releaseReply(FakePlexServer &plex, int index, bool tagged) {
    if (tagged) plex.releaseHeld(index);
    else        plex.releaseLegacy(index);
}

} // namespace

class VirtualChannelsCrosswalkTest : public QObject {
    Q_OBJECT
private slots:
    void discriminatorPlex();
    void discriminatorServer();
    void generationAdvance();
    void legacyNoTagFailClosed();
    void controlPreviewAlone();
    void controlTuneAlone();
    void controlFastHealthy();
    void controlEmptyUrlOffAir();
    void controlCancelNoop();
    void controlUrlTimerState();
};

// Arms are selected by the ctest environment, not a CLI flag: Qt Test rejects
// unknown options before any test body runs. GREEN is the default; a build
// configured with VCHAN_CROSSWALK_SOURCE_ROOT pointing at the pinned pre-fix
// tree replays the untagged RED path with VCHAN_CROSSWALK_EXPECT=red.
static bool expectGreen() {
    return qEnvironmentVariable("VCHAN_CROSSWALK_EXPECT") != QLatin1String("red");
}

// The pinned snapshot has no tagged reply slot, so its replies must be
// released on the legacy signal. Delivery mode is independent of what the
// case expects: RED can assert either the fixed or the known-bad shape.
static bool taggedDelivery() {
    return qEnvironmentVariable("VCHAN_CROSSWALK_DELIVERY") != QLatin1String("legacy");
}

void VirtualChannelsCrosswalkTest::discriminatorPlex() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    writeSchedule(dir.path(), 100, QStringLiteral("plex"));
    const Sequence r = runCrosswalk(taggedDelivery(), false, dir.path());
    const QString d = QStringLiteral("afterA=%1 afterB=%2 slot=%3 start=%4 url=%5")
        .arg(r.afterA).arg(r.afterB).arg(r.slot).arg(r.start, 0, 'f', 1).arg(r.url);
    if (expectGreen()) {
        QCOMPARE(r.afterA, 0);
        QCOMPARE(r.afterB, 1);
        QCOMPARE(r.slot, 1);
        QVERIFY(qAbs(r.start - 90.0) < 1.0);
        QCOMPARE(r.url, QStringLiteral("http://fixture.local/tune.m3u8"));
    } else {
        QCOMPARE(r.afterA, 1);
        QCOMPARE(r.afterB, 1);
        QCOMPARE(r.slot, 1);
        QVERIFY(qAbs(r.start - 90.0) < 1.0);
        QCOMPARE(r.url, QStringLiteral("http://fixture.local/preview.m3u8"));
    }
    qInfo().noquote() << (expectGreen() ? "PASS discriminator_crosswalk_plex arm=GREEN "
                                        : "PASS discriminator_crosswalk_plex arm=RED ") << d;
}

void VirtualChannelsCrosswalkTest::discriminatorServer() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    writeSchedule(dir.path(), 100, QStringLiteral("jellyfin"));
    const Sequence r = runCrosswalk(taggedDelivery(), true, dir.path());
    if (expectGreen()) {
        QCOMPARE(r.afterA, 0);
        QCOMPARE(r.afterB, 1);
        QCOMPARE(r.slot, 1);
        QVERIFY(qAbs(r.start - 90.0) < 1.0);
        QCOMPARE(r.url, QStringLiteral("http://fixture.local/tune.m3u8"));
    } else {
        QCOMPARE(r.afterA, 1);
        QCOMPARE(r.afterB, 1);
        QCOMPARE(r.url, QStringLiteral("http://fixture.local/preview.m3u8"));
    }
    qInfo().noquote() << (expectGreen() ? "PASS discriminator_crosswalk_server arm=GREEN"
                                        : "PASS discriminator_crosswalk_server arm=RED");
}

void VirtualChannelsCrosswalkTest::generationAdvance() {
    if (!expectGreen()) return;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    writeSchedule(dir.path(), 100, QStringLiteral("plex"));
    FakePlexServer plex; armPlex(plex);
    plex.holdReplies = true;
    VirtualChannelsBackend b(dir.path(), dir.path(), &plex, nullptr, nullptr);
    QVector<QVariantMap> descs;
    QObject::connect(&b, &VirtualChannelsBackend::playDescriptorReady, &b,
                     [&descs](const QVariantMap &m) { descs.append(m); });
    b.preview_stream(100); spin(40);
    b.tune(100); spin(40);
    const quint64 first = plex.held.value(0).generation;
    const quint64 second = plex.held.value(1).generation;
    QVERIFY(second > first);
    QVERIFY(plex.held.value(0).flow == 1);
    QVERIFY(plex.held.value(1).flow == 2);
    releaseReply(plex, 0, taggedDelivery()); spin(10);
    QCOMPARE(descs.size(), 0);
    releaseReply(plex, 0, taggedDelivery()); spin(10);
    QCOMPARE(descs.size(), 1);
    QCOMPARE(descs.first().value(QStringLiteral("url")).toString(),
             QStringLiteral("http://fixture.local/tune.m3u8"));
}

void VirtualChannelsCrosswalkTest::legacyNoTagFailClosed() {
    if (!expectGreen()) return;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    writeSchedule(dir.path(), 100, QStringLiteral("plex"));
    FakePlexServer plex; armPlex(plex);
    plex.firstReplyIsPreview = false;
    plex.holdReplies = true;
    VirtualChannelsBackend b(dir.path(), dir.path(), &plex, nullptr, nullptr);
    QVector<QVariantMap> descs;
    QObject::connect(&b, &VirtualChannelsBackend::playDescriptorReady, &b,
                     [&descs](const QVariantMap &m) { descs.append(m); });
    b.tune(100); spin(40);
    QCOMPARE(plex.held.size(), 1);
    plex.releaseLegacy(0);  // untagged legacy answer must not mutate tune state
    spin(20);
    QCOMPARE(descs.size(), 0);
}

void VirtualChannelsCrosswalkTest::controlPreviewAlone() {
    QTemporaryDir dir; QVERIFY(dir.isValid());
    writeSchedule(dir.path(), 100, QStringLiteral("plex"));
    FakePlexServer plex; armPlex(plex);
    VirtualChannelsBackend b(dir.path(), dir.path(), &plex, nullptr, nullptr);
    QVector<QVariantMap> previews;
    QVector<QVariantMap> descs;
    QObject::connect(&b, &VirtualChannelsBackend::previewStreamReady, &b,
                     [&previews](int, const QString &u, double) { previews.append({{"url", u}}); });
    QObject::connect(&b, &VirtualChannelsBackend::playDescriptorReady, &b,
                     [&descs](const QVariantMap &m) { descs.append(m); });
    b.preview_stream(100); spin(40);
    QCOMPARE(plex.held.size(), 0);           // unanswered: held by the async detail stage
    QCOMPARE(descs.size(), 0);
    releaseReply(plex, 0, taggedDelivery()); spin(10);
    QCOMPARE(previews.size(), 1);
    QCOMPARE(descs.size(), 0);
}

void VirtualChannelsCrosswalkTest::controlTuneAlone() {
    QTemporaryDir dir; QVERIFY(dir.isValid());
    writeSchedule(dir.path(), 100, QStringLiteral("plex"));
    FakePlexServer plex; armPlex(plex); plex.firstReplyIsPreview = false; plex.holdReplies = true;
    VirtualChannelsBackend b(dir.path(), dir.path(), &plex, nullptr, nullptr);
    QVector<QVariantMap> descs;
    QObject::connect(&b, &VirtualChannelsBackend::playDescriptorReady, &b,
                     [&descs](const QVariantMap &m) { descs.append(m); });
    b.tune(100); spin(40);
    releaseReply(plex, 0, taggedDelivery()); spin(10);
    QCOMPARE(descs.size(), 1);
    QCOMPARE(descs.first().value(QStringLiteral("slotIndex")).toInt(), 1);
    QVERIFY(qAbs(descs.first().value(QStringLiteral("startSeconds")).toDouble() - 90.0) < 1.0);
    QCOMPARE(descs.first().value(QStringLiteral("url")).toString(),
             QStringLiteral("http://fixture.local/tune.m3u8"));
}

void VirtualChannelsCrosswalkTest::controlFastHealthy() {
    QTemporaryDir dir; QVERIFY(dir.isValid());
    writeSchedule(dir.path(), 100, QStringLiteral("plex"));
    FakePlexServer plex; armPlex(plex); plex.holdReplies = true;
    VirtualChannelsBackend b(dir.path(), dir.path(), &plex, nullptr, nullptr);
    QVector<QVariantMap> descs;
    QObject::connect(&b, &VirtualChannelsBackend::playDescriptorReady, &b,
                     [&descs](const QVariantMap &m) { descs.append(m); });
    b.preview_stream(100); spin(40);
    b.tune(100); spin(40);
    releaseReply(plex, 0, taggedDelivery()); spin(10);
    releaseReply(plex, 0, taggedDelivery()); spin(10);
    QCOMPARE(descs.size(), 1);
    QCOMPARE(descs.first().value(QStringLiteral("url")).toString(),
             QStringLiteral("http://fixture.local/tune.m3u8"));
}

void VirtualChannelsCrosswalkTest::controlEmptyUrlOffAir() {
    QTemporaryDir dir; QVERIFY(dir.isValid());
    writeSchedule(dir.path(), 100, QStringLiteral("plex"));
    FakePlexServer plex; armPlex(plex); plex.firstReplyIsPreview = false; plex.holdReplies = true; plex.tuneUrl.clear();
    VirtualChannelsBackend b(dir.path(), dir.path(), &plex, nullptr, nullptr);
    QVector<QVariantMap> descs;
    QObject::connect(&b, &VirtualChannelsBackend::playDescriptorReady, &b,
                     [&descs](const QVariantMap &m) { descs.append(m); });
    b.tune(100); spin(40);
    releaseReply(plex, 0, taggedDelivery()); spin(10);
    QCOMPARE(descs.size(), 1);
    QVERIFY(descs.first().value(QStringLiteral("message")).toString().contains(
        QStringLiteral("Plex item unavailable")));
}

void VirtualChannelsCrosswalkTest::controlCancelNoop() {
    QTemporaryDir dir; QVERIFY(dir.isValid());
    writeSchedule(dir.path(), 100, QStringLiteral("plex"));
    FakePlexServer plex; armPlex(plex); plex.holdReplies = true;
    VirtualChannelsBackend b(dir.path(), dir.path(), &plex, nullptr, nullptr);
    QVector<QVariantMap> descs;
    QObject::connect(&b, &VirtualChannelsBackend::playDescriptorReady, &b,
                     [&descs](const QVariantMap &m) { descs.append(m); });
    QVERIFY(QMetaObject::invokeMethod(&b, "cancel_preview_stream"));
    spin(20);
    QCOMPARE(descs.size(), 0);
    QCOMPARE(plex.held.size(), 0);
}

void VirtualChannelsCrosswalkTest::controlUrlTimerState() {
    QTemporaryDir dir; QVERIFY(dir.isValid());
    writeSchedule(dir.path(), 100, QStringLiteral("plex"));
    FakePlexServer plex; armPlex(plex); plex.holdReplies = true;
    VirtualChannelsBackend b(dir.path(), dir.path(), &plex, nullptr, nullptr);
    QVector<QVariantMap> descs;
    QObject::connect(&b, &VirtualChannelsBackend::playDescriptorReady, &b,
                     [&descs](const QVariantMap &m) { descs.append(m); });
    b.preview_stream(100); spin(40);
    QCOMPARE(plex.held.size(), 1);
    QVERIFY(QMetaObject::invokeMethod(&b, "cancel_preview_stream"));
    b.tune(100); spin(40);
    QCOMPARE(plex.held.size(), 2);
    releaseReply(plex, 1, taggedDelivery()); spin(10);
    QCOMPARE(descs.size(), 1);
}

// Qt 6.11's QTEST_APPLESS_MAIN no longer constructs a QCoreApplication, and
// VirtualChannelsBackend opens the SQLite library index in its constructor.
// Build the app explicitly so QSqlDatabase has one on every Qt version.
int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    VirtualChannelsCrosswalkTest tc;
    return QTest::qExec(&tc, argc, argv);
}
#include "VirtualChannelsCrosswalkTest.moc"
