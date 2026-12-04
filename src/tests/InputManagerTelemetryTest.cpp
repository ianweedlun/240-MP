// Key-decision telemetry must observe the raw keyboard/remote channel too.
// The Pi control server injects ordinary Qt key events; those keys navigate
// QML directly and never pass through deliverPress(). These tests use the real
// AppCore state log and the real InputManager event filter, offscreen.
#include <QFile>
#include <QGuiApplication>
#include <QInputMethodQueryEvent>
#include <QKeyEvent>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include "AppCore.h"
#include "input/InputManager.h"

namespace {
constexpr auto kStateLog = "/tmp/240mp_state.log";
constexpr auto kKeyInput = "/tmp/240mp_key.in";

class TestInputManager : public InputManager {
public:
    using InputManager::InputManager;
    bool filter(QKeyEvent *event) { return eventFilter(nullptr, event); }
};

// Records what the window actually receives, without handling it. Used to see
// the event InputManager re-delivers through postKey().
class KeySpy : public QObject {
public:
    struct Row {
        QEvent::Type type;
        int key;
        bool autoRepeat;
    };
    QList<Row> rows;

    bool eventFilter(QObject *, QEvent *event) override
    {
        if (event->type() == QEvent::KeyPress || event->type() == QEvent::KeyRelease) {
            const auto *k = static_cast<QKeyEvent *>(event);
            rows.append(Row{event->type(), k->key(), k->isAutoRepeat()});
        }
        return false;
    }
};

struct Fixture {
    QTemporaryDir dir;
    AppCore core;
    TestInputManager input;

    Fixture()
        : core(QString::fromUtf8(MP240_REPO_ROOT), dir.path())
        , input(dir.path(), &core)
    {}
};

QStringList keyLines()
{
    QFile file(QString::fromLatin1(kStateLog));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return {};
    QStringList result;
    const QStringList lines = QString::fromUtf8(file.readAll()).split(
        QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (const QString &line : lines) {
        if (line.contains(QLatin1String(" key ")))
            result << line;
    }
    return result;
}

class InputManagerTelemetryTest : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void init()
    {
        QFile::remove(QString::fromLatin1(kStateLog));
        QFile::remove(QString::fromLatin1(kKeyInput));
    }

    void rawKeyTapsEmitDeliveredLines()
    {
        Fixture fixture;
        for (int tap = 0; tap < 2; ++tap) {
            QKeyEvent press(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);
            QVERIFY(!fixture.input.filter(&press));
            QKeyEvent release(QEvent::KeyRelease, Qt::Key_Down, Qt::NoModifier);
            QVERIFY(!fixture.input.filter(&release));
        }
        const QStringList lines = keyLines();
        QCOMPARE(lines.size(), 2);
        QVERIFY(lines[0].endsWith(QLatin1String("key down delivered")));
        QVERIFY(lines[1].endsWith(QLatin1String("key down delivered")));
    }

    void rawAutoRepeatDoesNotSpamTelemetry()
    {
        Fixture fixture;
        QKeyEvent press(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);
        QVERIFY(!fixture.input.filter(&press));
        QKeyEvent repeat(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier, QString(), true);
        QVERIFY(!fixture.input.filter(&repeat));
        QCOMPARE(keyLines().size(), 1);
        QKeyEvent release(QEvent::KeyRelease, Qt::Key_Down, Qt::NoModifier);
        QVERIFY(!fixture.input.filter(&release));
        QKeyEvent freshPress(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);
        QVERIFY(!fixture.input.filter(&freshPress));
        QCOMPARE(keyLines().size(), 2);
    }

    // A held seek is controller-side state. MpvController starts its own repeat
    // timer on keydown and only sendKeyUp ends it, while the raw key channel
    // hands direction keys to QML — and every player view except YouTube's
    // lacks Keys.onReleased. A press-release of RIGHT in Plex therefore left the
    // hold running on the Pi: 58 seeks, position 17 s to past 171 s, stopped
    // only by Backspace. The release must end the hold at this chokepoint.
    void rawDirectionReleaseEndsTheMpvHold()
    {
        Fixture fixture;
        QQuickWindow window;
        fixture.input.setTargetWindow(&window);
        window.show();
        window.requestActivate();
        QTRY_VERIFY(window.isActive());

        QSignalSpy spy(&fixture.input, SIGNAL(mpvKeyReleased(QString)));

        QKeyEvent press(QEvent::KeyPress, Qt::Key_Right, Qt::NoModifier);
        QVERIFY(!fixture.input.filter(&press));
        QKeyEvent release(QEvent::KeyRelease, Qt::Key_Right, Qt::NoModifier);
        QVERIFY(!fixture.input.filter(&release));
        QCOMPARE(spy.count(), 1);
        QCOMPARE(spy.at(0).at(0).toString(), QStringLiteral("RIGHT"));

        // Left is symmetric; a non-directional release must not fabricate one.
        QKeyEvent leftPress(QEvent::KeyPress, Qt::Key_Left, Qt::NoModifier);
        QVERIFY(!fixture.input.filter(&leftPress));
        QKeyEvent leftRelease(QEvent::KeyRelease, Qt::Key_Left, Qt::NoModifier);
        QVERIFY(!fixture.input.filter(&leftRelease));
        QCOMPARE(spy.count(), 2);
        QCOMPARE(spy.at(1).at(0).toString(), QStringLiteral("LEFT"));

        QKeyEvent downPress(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);
        QVERIFY(!fixture.input.filter(&downPress));
        QKeyEvent downRelease(QEvent::KeyRelease, Qt::Key_Down, Qt::NoModifier);
        QVERIFY(!fixture.input.filter(&downRelease));
        QCOMPARE(spy.count(), 2);
    }

    // Keypad Enter is a different Qt key from Return (Qt::Key_Enter vs
    // Qt::Key_Return), and QML's Keys.onReturnPressed fires for Return only.
    // InputManager re-delivers it as Return so every view sees a select key.
    void keypadEnterIsRedeliveredAsReturn()
    {
        Fixture fixture;
        QQuickWindow window;
        fixture.input.setTargetWindow(&window);
        window.show();
        KeySpy spy;
        window.installEventFilter(&spy);

        QKeyEvent press(QEvent::KeyPress, Qt::Key_Enter, Qt::NoModifier);
        QVERIFY(fixture.input.filter(&press));   // consumed, re-delivered
        QTRY_COMPARE(spy.rows.size(), 1);
        QCOMPARE(spy.rows[0].type, QEvent::KeyPress);
        QCOMPARE(spy.rows[0].key, int(Qt::Key_Return));
        QVERIFY(!spy.rows[0].autoRepeat);

        // Exactly one decision row for one physical press: the raw event is
        // observed, the re-delivered copy is app-synthetic and skipped.
        const QStringList lines = keyLines();
        QCOMPARE(lines.size(), 1);
        QVERIFY(lines.constLast().endsWith(QLatin1String("key select delivered")));
    }

    void keypadEnterReleaseFollowsThePress()
    {
        Fixture fixture;
        QQuickWindow window;
        fixture.input.setTargetWindow(&window);
        window.show();
        KeySpy spy;
        window.installEventFilter(&spy);

        QKeyEvent press(QEvent::KeyPress, Qt::Key_Enter, Qt::NoModifier);
        QVERIFY(fixture.input.filter(&press));
        QKeyEvent release(QEvent::KeyRelease, Qt::Key_Enter, Qt::NoModifier);
        QVERIFY(fixture.input.filter(&release));

        QTRY_COMPARE(spy.rows.size(), 2);
        QCOMPARE(spy.rows[0].type, QEvent::KeyPress);
        QCOMPARE(spy.rows[0].key, int(Qt::Key_Return));
        QCOMPARE(spy.rows[1].type, QEvent::KeyRelease);
        QCOMPARE(spy.rows[1].key, int(Qt::Key_Return));
    }

    void keypadEnterAutoRepeatKeepsTheRepeatFlag()
    {
        Fixture fixture;
        QQuickWindow window;
        fixture.input.setTargetWindow(&window);
        window.show();
        KeySpy spy;
        window.installEventFilter(&spy);

        QKeyEvent press(QEvent::KeyPress, Qt::Key_Enter, Qt::NoModifier);
        QVERIFY(fixture.input.filter(&press));
        QKeyEvent repeat(QEvent::KeyPress, Qt::Key_Enter, Qt::NoModifier, QString(), true);
        QVERIFY(fixture.input.filter(&repeat));

        QTRY_COMPARE(spy.rows.size(), 2);
        QCOMPARE(spy.rows[0].key, int(Qt::Key_Return));
        QVERIFY(!spy.rows[0].autoRepeat);
        QCOMPARE(spy.rows[1].key, int(Qt::Key_Return));
        QVERIFY(spy.rows[1].autoRepeat);
    }

    // A focused text field must still see keypad Enter as itself (newline /
    // form submit), so the normalization is skipped while ImEnabled is true.
    void keypadEnterIsLeftAloneWhileTextInputHasFocus()
    {
        Fixture fixture;
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(R"qml(
            import QtQuick
            Item {
                width: 320; height: 240
                TextInput { objectName: "field"; anchors.fill: parent; focus: true }
            }
        )qml", QUrl(QStringLiteral("qrc:/enter-focus.qml")));
        QScopedPointer<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *item = qobject_cast<QQuickItem *>(root.data());
        QVERIFY(item);

        QQuickWindow window;
        item->setParentItem(window.contentItem());
        window.show();
        window.requestActivate();
        QTRY_VERIFY(window.isActive());
        item->forceActiveFocus();
        auto *field = item->findChild<QQuickItem *>(QStringLiteral("field"));
        QVERIFY(field);
        field->forceActiveFocus();
        QTRY_VERIFY(window.activeFocusItem() == field);

        // Assert the precondition the guard reads before trusting the negative:
        // textInputHasFocus() is the ImEnabled input-method query.
        QObject *focusObject = QGuiApplication::focusObject();
        QVERIFY(focusObject);
        QInputMethodQueryEvent query(Qt::ImEnabled);
        QCoreApplication::sendEvent(focusObject, &query);
        QVERIFY(query.value(Qt::ImEnabled).toBool());

        fixture.input.setTargetWindow(&window);
        KeySpy spy;
        window.installEventFilter(&spy);
        QKeyEvent press(QEvent::KeyPress, Qt::Key_Enter, Qt::NoModifier);
        QVERIFY(!fixture.input.filter(&press));   // falls through untouched
        QTest::qWait(50);
        QCOMPARE(spy.rows.size(), 0);
    }

    void debugKeyChannelLogsEveryTap()
    {
        Fixture fixture;
        QQuickWindow window;
        fixture.input.setTargetWindow(&window);
        window.show();
        window.requestActivate();
        QTRY_VERIFY(window.isActive());

        for (int tap = 1; tap <= 2; ++tap) {
            QFile input(QString::fromLatin1(kKeyInput));
            QVERIFY(input.open(QIODevice::Append | QIODevice::Text));
            QCOMPARE(input.write("down\n"), qint64(5));
            input.close();
            QTRY_COMPARE(keyLines().size(), tap);
            QVERIFY(keyLines().constLast().endsWith(QLatin1String("key down delivered")));
        }
    }

    void remappedKeyReleaseRearmsTelemetry()
    {
        Fixture fixture;
        fixture.core.save_setting(QString(), QStringLiteral("remote_keymap.down"),
                                  int(Qt::Key_F6));
        QQuickWindow window;
        fixture.input.setTargetWindow(&window);
        window.show();
        window.requestActivate();
        QTRY_VERIFY(window.isActive());

        for (int tap = 0; tap < 2; ++tap) {
            QKeyEvent press(QEvent::KeyPress, Qt::Key_F6, Qt::NoModifier);
            QVERIFY(fixture.input.filter(&press));
            QKeyEvent release(QEvent::KeyRelease, Qt::Key_F6, Qt::NoModifier);
            QVERIFY(fixture.input.filter(&release));
        }
        const QStringList lines = keyLines();
        QCOMPARE(lines.size(), 2);
        QVERIFY(lines[0].endsWith(QLatin1String("key down delivered")));
        QVERIFY(lines[1].endsWith(QLatin1String("key down delivered")));
    }
};
} // namespace

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
    QGuiApplication app(argc, argv);
    InputManagerTelemetryTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "InputManagerTelemetryTest.moc"
