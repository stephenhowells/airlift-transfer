// Portage, a file transfer app for Omarchy.

#include <QDir>
#include <QGuiApplication>
#include <QIcon>
#include <QKeyEvent>
#include <QKeySequence>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QStyleHints>
#include <QTimer>
#include <QUrl>

#include "backend.h"
#include "singleinstance.h"
#include "swipegesture.h"
#include "theme.h"
#include "translator.h"
#include "wheelclock.h"

int main(int argc, char *argv[]) {
    QGuiApplication app(argc, argv);
    app.setApplicationName("portage-transfer");
    app.setApplicationVersion(PORTAGE_VERSION);

    // Matches the window to portage-transfer.desktop, so the compositor
    // (Wayland app_id) and the launcher pick up the installed icon. The
    // compiled-in copy covers a run from build/, and needs qt6-svg.
    app.setDesktopFileName("portage-transfer");
    app.setWindowIcon(QIcon::fromTheme("portage-transfer", QIcon(":/portage-transfer.svg")));

    const bool looking = qEnvironmentVariableIsSet("OMARCHY_LOOK_SCREENSHOT");
    // One Portage at a time: a second launch hands over what it was given.
    SingleInstance instance;
    const QStringList arguments = app.arguments().mid(1);
    if (!looking && instance.handOver(arguments, QDir::currentPath()))
        return 0;
    if (!looking)
        instance.listen();

    QQuickStyle::setStyle("Material");
    // Menus and buttons light up under the pointer. Qt Quick Controls follow
    // the platform theme here, and some, such as qt6ct's by default, turn
    // hover off for every control.
    QGuiApplication::styleHints()->setUseHoverEffects(true);

    // Installed before anything is translated, and every qsTr() binding is
    // re-evaluated when the Omarchy language changes.
    Translator translator;
    app.installTranslator(&translator);

    Theme theme;
    Backend backend;
    // The panes swiped from one to the next in a narrow tile. Made before
    // the engine, so it outlives the bindings that read it.
    SwipeGesture paneSwipe;
    paneSwipe.setObjectName("panes");
    WheelClock wheelClock;
    QQmlApplicationEngine engine;
    QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
    engine.rootContext()->setContextProperty("translator", &translator);
    engine.rootContext()->setContextProperty("theme", &theme);
    engine.rootContext()->setContextProperty("backend", &backend);
    engine.rootContext()->setContextProperty("wheelClock", &wheelClock);
    engine.rootContext()->setContextProperty("paneSwipe", &paneSwipe);
    engine.load(QUrl("qrc:/Main.qml"));
    if (engine.rootObjects().isEmpty())
        return 1;
    auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());

    // A later launch raises this window and opens what it was given.
    QObject::connect(&instance, &SingleInstance::launched, &backend,
                     [&backend, window](const QStringList &arguments, const QString &directory) {
                         if (window) {
                             window->show();
                             window->raise();
                             window->requestActivate();
                         }
                         backend.openArguments(arguments, directory);
                     });
    if (!arguments.isEmpty())
        backend.openArguments(arguments, QDir::currentPath());

    // `omarchy agent look app` runs the app offscreen with these set, to see
    // the window without a display: size it to OMARCHY_LOOK_SIZE when given,
    // press the keys in OMARCHY_LOOK_KEYS through the window's Shortcuts,
    // save it once it has settled, and quit.
    if (looking) {
        const QString shot = qEnvironmentVariable("OMARCHY_LOOK_SCREENSHOT");
        const QStringList size = qEnvironmentVariable("OMARCHY_LOOK_SIZE").split('x');
        if (window && size.size() == 2)
            window->resize(size[0].toInt(), size[1].toInt());
        const QStringList keys = qEnvironmentVariable("OMARCHY_LOOK_KEYS").split(' ', Qt::SkipEmptyParts);
        for (int i = 0; i < keys.size(); ++i) {
            QTimer::singleShot(800 + i * 300, &app, [&engine, token = keys[i], key = QKeySequence(keys[i])] {
                QObject *root = engine.rootObjects().constFirst();
                for (QObject *shortcut : root->findChildren<QObject *>()) {
                    if (qstrcmp(shortcut->metaObject()->className(), "QQuickShortcut") != 0
                        || !shortcut->property("enabled").toBool())
                        continue;
                    // A Shortcut may answer to several sequences.
                    QStringList sequences = shortcut->property("sequences").toStringList();
                    sequences << shortcut->property("sequence").toString();
                    for (const QString &sequence : sequences) {
                        if (!sequence.isEmpty() && QKeySequence(sequence) == key) {
                            QMetaObject::invokeMethod(shortcut, "activated");
                            return;
                        }
                    }
                }
                // No shortcut takes it: typed, into whatever has the keyboard.
                auto *window = qobject_cast<QQuickWindow *>(root);
                if (!window || key.isEmpty())
                    return;
                const QKeyCombination combination = key[0];
                const QString text = token == "Space" ? QStringLiteral(" ") : token.size() == 1 ? token : QString();
                QKeyEvent press(QEvent::KeyPress, combination.key(), combination.keyboardModifiers(), text);
                QKeyEvent release(QEvent::KeyRelease, combination.key(), combination.keyboardModifiers(), text);
                QCoreApplication::sendEvent(window, &press);
                QCoreApplication::sendEvent(window, &release);
            });
        }
        const int delay = qEnvironmentVariableIsSet("OMARCHY_LOOK_DELAY_MS") ? qEnvironmentVariableIntValue("OMARCHY_LOOK_DELAY_MS") : 1500;
        QTimer::singleShot(800 + keys.size() * 300 + delay, &app, [window, shot] {
            if (window)
                window->grabWindow().save(shot);
            QCoreApplication::quit();
        });
    }

    return app.exec();
}
