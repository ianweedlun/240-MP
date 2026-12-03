// LOCAL-FILES-HISTORY-CLOBBER-01 regression suite.
// QtCore only: no QML, no mpv, no display. Each case owns a QTemporaryDir.
#include <QtTest>
#include <QTemporaryDir>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>

#include "../LocalFilesBackend.h"

class LocalFilesHistoryTest : public QObject {
    Q_OBJECT

private:
    QTemporaryDir m_dir;
    QString m_dataRoot;

    QString path() const { return m_dataRoot + "/local_files_history.json"; }
    QByteArray read(const QString &p) const {
        QFile f(p);
        if (!f.open(QIODevice::ReadOnly))
            return {};
        return f.readAll();
    }
    void write(const QString &p, const QByteArray &bytes) const {
        QFile f(p);
        QVERIFY2(f.open(QIODevice::WriteOnly | QIODevice::Truncate), "fixture write failed");
        QCOMPARE(f.write(bytes), bytes.size());
    }
    int entryCount() const {
        QJsonParseError err;
        const QJsonDocument doc = QJsonDocument::fromJson(read(path()), &err);
        return (err.error == QJsonParseError::NoError && doc.isObject()) ? doc.object().size() : -1;
    }

private slots:
    void init() {
        QVERIFY(m_dir.isValid());
        // One subdir per test function: a quarantine written by one case must
        // never leak into the next case's fixture.
        m_dataRoot = m_dir.path() + "/" + QString::fromLatin1(QTest::currentTestFunction());
        QVERIFY(QDir().mkpath(m_dataRoot));
    }

    // A fresh install (no file) writes one entry as valid JSON.
    void validRoundTrip() {
        LocalFilesBackend backend(QString(), m_dataRoot);
        QVERIFY(backend.getSavedPosition("/media/a.mkv").isEmpty());
        backend.savePosition("/media/a.mkv", 4200, 2);
        const QVariantMap pos = backend.getSavedPosition("/media/a.mkv");
        QCOMPARE(pos.value("pos").toInt(), 4200);
        QCOMPARE(pos.value("plPos").toInt(), 2);
        QCOMPARE(entryCount(), 1);
    }

    // A second write preserves the first entry (no clobber from stale reads).
    void multiEntryUpdate() {
        LocalFilesBackend backend(QString(), m_dataRoot);
        backend.savePosition("/media/a.mkv", 1000, -1);
        backend.savePosition("/media/b.mkv", 2000, -1);
        QCOMPARE(entryCount(), 2);
        QCOMPARE(backend.getSavedPosition("/media/a.mkv").value("pos").toInt(), 1000);
        QCOMPARE(backend.getSavedPosition("/media/b.mkv").value("pos").toInt(), 2000);
    }

    // Empty file carries no data: the next save normalizes it to a valid map.
    void emptyFileNormalized() {
        write(path(), QByteArray());
        LocalFilesBackend backend(QString(), m_dataRoot);
        QVERIFY(backend.getSavedPosition("/media/a.mkv").isEmpty());
        backend.savePosition("/media/a.mkv", 1234, -1);
        QCOMPARE(entryCount(), 1);
    }

    // Wrong-type JSON (array at root) is equally benign.
    void wrongTypeNormalized() {
        write(path(), QByteArray("[]"));
        LocalFilesBackend backend(QString(), m_dataRoot);
        backend.savePosition("/media/a.mkv", 4321, -1);
        QCOMPARE(entryCount(), 1);
    }

    // The core defect: a truncated JSON file must survive every write attempt
    // byte-for-byte, and its raw bytes must be quarantined beside it.
    void corruptQuarantinedNoClobber() {
        // 79 bytes, truncated mid-string: parseable-looking prefix with no
        // closing quote/brace — the exact shape the original report used.
        const QByteArray corrupt = QByteArray("{\"key\":{\"pos\":1234,\"plPos\":0},\"pad\":\"")
                                   + QByteArray(79 - 37, 'x');
        QCOMPARE(corrupt.size(), 79);
        write(path(), corrupt);

        LocalFilesBackend backend(QString(), m_dataRoot);
        QVERIFY(backend.getSavedPosition("/media/a.mkv").isEmpty());
        backend.savePosition("/media/a.mkv", 9999, -1);
        backend.clearPosition("/media/a.mkv");

        QCOMPARE(read(path()), corrupt);
        QCOMPARE(read(path() + ".corrupt"), corrupt);
    }

    // A fresh process/instance re-detects the corruption and still refuses.
    void corruptStaysProtectedAcrossInstances() {
        const QByteArray corrupt("{\"key\":");
        write(path(), corrupt);

        {
            LocalFilesBackend first(QString(), m_dataRoot);
            first.savePosition("/media/a.mkv", 1, -1);
        }
        QCOMPARE(read(path()), corrupt);

        {
            LocalFilesBackend second(QString(), m_dataRoot);
            second.savePosition("/media/b.mkv", 2, -1);
        }
        QCOMPARE(read(path()), corrupt);
        QCOMPARE(read(path() + ".corrupt"), corrupt);
    }
};

QTEST_MAIN(LocalFilesHistoryTest)
#include "LocalFilesHistoryTest.moc"
