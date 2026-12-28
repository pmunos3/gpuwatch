// gpuwatch — a live nvidia-smi window, refreshing once a second.

#include <QCommandLineParser>
#include <cstdio>
#include <cstring>
#include <memory>

#include "prometheus.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
// NOTE: Qt.labs.platform SystemTrayIcon with a Menu wants QApplication +
// Qt Widgets to get a native menu backend. v0.19.9 tried that briefly
// and QApplication crashed in libnvidia-eglcore on b550's multi-GPU
// Wayland setup (SEGV during EGL init). Kept QGuiApplication and queued
// a safer path (software OpenGL attribute, or switch to QSystemTrayIcon)
// as GH issue #2 (legacy backlog #17). The "No native Menu implementation
// available" warning still appears in the logs.
#include <QGuiApplication>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeySequence>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QStandardPaths>
#include <QTextStream>
#include <QTimer>
#include <QUrl>
#include <QWindow>

#include "backend.h"
#include "theme.h"
#include "translator.h"

namespace {

// Persists whether the main window was showing across process
// restarts, so a path-watcher-driven upgrade (new binary rsynced in
// → systemd restart) doesn't wipe the user's "I had the window open"
// state. Stored under XDG_STATE_HOME as a one-byte file; tiny on
// purpose so no QSettings contention with Backend's config.json.
//
// NOTE on portability: `QStandardPaths::GenericStateLocation` is Qt
// 6.7+ only. Ubuntu 24.04 (the Release workflow runner) still ships
// Qt 6.4, so compiling against that enum there fails. Resolve the
// path by hand from `$XDG_STATE_HOME` with the spec's `~/.local/state`
// fallback — same behaviour, works on every Qt 6.
QString xdgStateHome() {
    const QByteArray env = qgetenv("XDG_STATE_HOME");
    if (!env.isEmpty())
        return QString::fromLocal8Bit(env);
    return QDir::homePath() + "/.local/state";
}

QString windowStateFile() {
    return xdgStateHome() + "/gpuwatch/window-visible";
}

bool readWindowWasVisible() {
    QFile f(windowStateFile());
    if (!f.open(QIODevice::ReadOnly))
        return false;
    return f.readAll().trimmed() == "1";
}

void writeWindowVisible(bool visible) {
    const QString path = windowStateFile();
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return;
    f.write(visible ? "1\n" : "0\n");
}

// A short, unobtrusive beep from the freedesktop sound theme ("bell" or the
// system's warning sound). startDetached fails quietly if the player isn't
// installed, so a machine without libcanberra just stays silent.
void playAlertSound() {
    if (!QProcess::startDetached("canberra-gtk-play", {"-i", "dialog-warning"}))
        QProcess::startDetached("paplay", {"/usr/share/sounds/freedesktop/stereo/bell.oga"});
}

// Softer "all clear" chime used when every alerting card drops back
// below its threshold. Picks a quieter freedesktop event so a walk-away
// user hears the resolution without being startled by a warning tone.
void playClearedSound() {
    if (!QProcess::startDetached("canberra-gtk-play", {"-i", "complete"}))
        QProcess::startDetached("paplay", {"/usr/share/sounds/freedesktop/stereo/complete.oga"});
}

// One sync nvidia-smi call, parsed. Used by --oneshot and --json so the
// scripting path doesn't need a window or an event loop.
QVariantList oneshotLocalPoll(QString *errorOut) {
    QProcess p;
    p.start("nvidia-smi", Backend::defaultQueryArgs());
    if (!p.waitForFinished(10000)) {
        if (errorOut) *errorOut = QObject::tr("nvidia-smi timed out");
        return {};
    }
    if (p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0) {
        if (errorOut) *errorOut = QString::fromUtf8(p.readAllStandardError()).trimmed();
        return {};
    }
    QString parseError;
    QVariantList rows = Backend::parseCsv(QString::fromUtf8(p.readAllStandardOutput()), &parseError);
    if (!parseError.isEmpty() && errorOut) *errorOut = parseError;
    return rows;
}

// Compact "watch-like" one-line-per-GPU print. CSV-ish so a shell can split
// on `|` without escaping surprises.
int runOneshot(bool asJson) {
    QString err;
    const QVariantList rows = oneshotLocalPoll(&err);
    QTextStream out(stdout);
    if (!err.isEmpty()) {
        QTextStream(stderr) << "gpuwatch: " << err << "\n";
        return 2;
    }
    if (asJson) {
        QJsonArray arr;
        for (const QVariant &v : rows) {
            const QVariantMap m = v.toMap();
            QJsonObject obj;
            for (auto it = m.constBegin(); it != m.constEnd(); ++it)
                obj.insert(it.key(), QJsonValue::fromVariant(it.value()));
            arr.append(obj);
        }
        out << QJsonDocument(arr).toJson(QJsonDocument::Compact) << "\n";
    } else {
        // idx | name | temp°C | power W | mem used/total MiB | util %
        for (const QVariant &v : rows) {
            const QVariantMap m = v.toMap();
            out << m.value("index").toString() << " | "
                << m.value("name").toString() << " | "
                << m.value("temperature").toString() << "°C | "
                << m.value("power").toString() << " | "
                << m.value("memoryUsed").toString() << "/" << m.value("memoryTotal").toString() << " | "
                << m.value("utilGpu").toString() << "\n";
        }
    }
    return 0;
}
} // namespace

int main(int argc, char *argv[]) {
    // --version / -v short-circuit BEFORE any Qt setup. On Windows,
    // gpuwatch.exe is a GUI-subsystem binary; QCommandLineParser::process()
    // before QGuiApplication exists doesn't reliably exit() on the GUI
    // subsystem, which left the CI smoke-test hanging. A bare write +
    // return is bulletproof across every platform.
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--version") == 0 || std::strcmp(argv[i], "-v") == 0) {
            std::printf("gpuwatch 0.21.0\n");
            std::fflush(stdout);
            return 0;
        }
    }
    // Parse command line before creating QGuiApplication, so --oneshot / --json
    // don't need a display. QCoreApplication handles the parser and headless
    // modes; only interactive mode upgrades to QApplication.
    QCoreApplication::setApplicationName("gpuwatch");
    QCoreApplication::setApplicationVersion("0.21.0");
    QCommandLineParser parser;
    parser.setApplicationDescription(
        QObject::tr("Live per-GPU nvidia-smi window, with alerts and remote hosts."));
    parser.addHelpOption();
    parser.addVersionOption();
    QCommandLineOption oneshotOpt("oneshot",
        QObject::tr("Print one snapshot of local GPUs as pipe-delimited lines and exit."));
    QCommandLineOption jsonOpt("json",
        QObject::tr("With --oneshot, emit JSON instead of pipe-delimited lines."));
    QCommandLineOption quietOpt("quiet",
        QObject::tr("Run without the main window; keep the tray and alerts."));
    // Off by default: 0 means do not start the exporter. Localhost-only
    // listen; the exporter has no auth, and a world-exposed metrics port
    // leaks which GPUs you own and how hard they're working.
    QCommandLineOption promPortOpt("prometheus-port",
        QObject::tr("Expose a Prometheus-compatible /metrics endpoint on "
                    "127.0.0.1:<port>. 0 (default) means disabled."),
        "port", "0");
    QCommandLineOption promListenOpt("prometheus-listen",
        QObject::tr("Bind address for --prometheus-port. Default 127.0.0.1. "
                    "Use 'any' to listen on every interface (no auth — "
                    "only safe behind a firewall or reverse proxy)."),
        "address", "127.0.0.1");
    QCommandLineOption logOpt("log",
        QObject::tr("Append one row per GPU per poll to <file>. Chooses "
                    "JSON Lines for .json/.jsonl and CSV otherwise."),
        "file");
    QCommandLineOption promTokenOpt("prometheus-token",
        QObject::tr("Require every /metrics request to present "
                    "`Authorization: Bearer <token>`. Empty = open "
                    "(default). Persisted to config.json."),
        "token");
    QCommandLineOption dbOpt("db",
        QObject::tr("Path to the SQLite history DB. Default: "
                    "$XDG_STATE_HOME/gpuwatch/history.db. Pass an "
                    "empty string to disable persistence."),
        "path");
    QCommandLineOption startMinOpt("start-minimized",
        QObject::tr("Start with the main window hidden (tray-only). "
                    "Overrides the persisted visibility state."));
    parser.addOption(oneshotOpt);
    parser.addOption(jsonOpt);
    parser.addOption(quietOpt);
    parser.addOption(promPortOpt);
    parser.addOption(promListenOpt);
    parser.addOption(logOpt);
    parser.addOption(promTokenOpt);
    parser.addOption(dbOpt);
    parser.addOption(startMinOpt);
    // Parse against argv manually, since no QCoreApplication exists yet.
    QStringList args;
    for (int i = 0; i < argc; ++i) args << QString::fromLocal8Bit(argv[i]);
    parser.process(args);

    if (parser.isSet(oneshotOpt)) {
        QCoreApplication coreApp(argc, argv);
        return runOneshot(parser.isSet(jsonOpt));
    }

    QGuiApplication app(argc, argv);
    app.setApplicationName("gpuwatch");
    app.setApplicationVersion("0.21.0");
    // Keep running after the last window closes — the tray icon is a
    // live surface in its own right, and the user closing the main
    // window via its X button should hide it, not quit the app. Qt's
    // default would exit on the last-window-closed event, taking the
    // tray with it, which breaks "Show window" because there's nothing
    // left to show it from.
    app.setQuitOnLastWindowClosed(false);
    const bool quiet = parser.isSet(quietOpt);

    // Matches the window to gpuwatch.desktop, so the compositor (Wayland app_id)
    // and the launcher pick up the installed icon. The compiled-in copy covers
    // a run from build/, and needs qt6-svg's icon engine.
    app.setDesktopFileName("gpuwatch");
    app.setWindowIcon(QIcon::fromTheme("gpuwatch", QIcon(":/gpuwatch.svg")));

    QQuickStyle::setStyle("Material");

    // Installed before anything is translated, and every qsTr() binding is
    // re-evaluated when the Omarchy language changes.
    Translator translator;
    app.installTranslator(&translator);

    Theme theme;
    Backend backend;

    // Prometheus exporter — optional, off by default. The port/listen
    // come from config.json; a CLI flag overrides and the override is
    // persisted so `--prometheus-port 9877` once is enough.
    quint16 promPort = backend.prometheusPort();
    QString promListen = backend.prometheusListen();
    bool promOverride = false;
    if (parser.isSet(promPortOpt)) {
        promPort = parser.value(promPortOpt).toUShort();
        promOverride = true;
    }
    if (parser.isSet(promListenOpt)) {
        promListen = parser.value(promListenOpt);
        promOverride = true;
    }
    if (promOverride)
        backend.setPrometheusConfig(promPort, promListen);

    // #13 — bearer-token override, persisted via backend.
    if (parser.isSet(promTokenOpt))
        backend.setPrometheusToken(parser.value(promTokenOpt));

    // #11 — resolve the history DB path. CLI overrides config; the
    // sentinel empty string disables persistence. Default lives under
    // $XDG_STATE_HOME/gpuwatch/history.db.
    if (parser.isSet(dbOpt)) {
        backend.setHistoryDb(parser.value(dbOpt));
    } else if (backend.historyDbPath().isEmpty()) {
        backend.setHistoryDb(xdgStateHome() + "/gpuwatch/history.db");
    }

    if (parser.isSet(logOpt)) {
        const QString err = backend.openLog(parser.value(logOpt));
        if (!err.isEmpty())
            qWarning("gpuwatch: --log failed: %s", qPrintable(err));
    }

    std::unique_ptr<PrometheusServer> promServer;
    if (promPort > 0) {
        promServer = std::make_unique<PrometheusServer>(&backend);
        if (promServer->start(promListen, promPort)) {
            qInfo("gpuwatch: prometheus /metrics on http://%s:%u",
                  qUtf8Printable(promServer->listen()), promServer->port());
        } else {
            promServer.reset();
        }
    }
    // An audible ping on every fresh crossing; the tray fires a desktop
    // notification in parallel, and the window turns the card red.
    QObject::connect(&backend, &Backend::alertTriggered, &app,
                     [&backend](const QString &, const QString &, double, double) {
                         if (!backend.audibleAlertsMuted())
                             playAlertSound();
                     });
    // Softer "all clear" chime when the final alerting card drops back
    // under its threshold. anyAlerting() is already the aggregated
    // state, so this fires once per resolved event, not once per card.
    bool wasAlerting = false;
    QObject::connect(&backend, &Backend::alertStateChanged, &app,
                     [&backend, &wasAlerting]() {
                         const bool now = backend.anyAlerting();
                         if (wasAlerting && !now && !backend.audibleAlertsMuted())
                             playClearedSound();
                         wasAlerting = now;
                     });
    backend.start();

    QQmlApplicationEngine engine;
    QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
    engine.rootContext()->setContextProperty("translator", &translator);
    engine.rootContext()->setContextProperty("theme", &theme);
    engine.rootContext()->setContextProperty("backend", &backend);
    // v0.19.9 — decide window loading policy up front. A hidden
    // QQuickWindow keeps a live scene graph that touches /dev/nvidia*
    // via EGL (~30 MB/sec of reads on 3 GPUs) and slowly leaks retained
    // allocations. If we're going to start hidden anyway, DON'T
    // instantiate Main.qml. Instead hand the engine + QML URL to
    // Backend so the tray's showMainWindow() can lazy-create it on
    // demand (Backend::setLazyMainWindow / Backend::showMainWindow).
    // When the user closes the window, Backend destroys it, releasing
    // the scene graph and the device fds until the next show request.
    const bool wantsMinimized =
        parser.isSet(startMinOpt) || backend.startMinimized();
    const bool startHidden = wantsMinimized || (quiet && !readWindowWasVisible());

    QQuickWindow *mainWindow = nullptr;
    if (startHidden) {
        backend.setLazyMainWindow(&engine, "qrc:/Main.qml");
    } else {
        engine.load(QUrl("qrc:/Main.qml"));
        if (engine.rootObjects().isEmpty())
            return 1;
        auto *w = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
        if (!w) return 1;
        mainWindow = w;
        // --quiet mode is the systemd-service launch: default to hidden
        // so startup is tray-only. BUT: when the previous session (just
        // killed by a path-watcher upgrade restart) had the window
        // showing, bring it back — losing the open window on every
        // rsync-driven upgrade is what the user sees as "stale session".
        // Main.qml's `visible: true` already set it visible by here, so
        // in --quiet with no prior-visible flag we hide; otherwise leave.
        // #15 — three-way visibility decision at startup:
        //   1. --start-minimized CLI OR config ui.startMinimized true
        //      → hide (user policy wins)
        //   2. --quiet AND last state was NOT visible → hide (v0.18.2)
        //   3. everything else: leave Main.qml's `visible: true`
        // Non-quiet / "should be visible" path: Main.qml's `visible: true`
        // already set it visible by here. Persist visibility going forward
        // so the next restart can make the same call.
        QObject::connect(mainWindow, &QWindow::visibleChanged,
                         [](bool v) { writeWindowVisible(v); });
        engine.rootContext()->setContextProperty("mainWindow",
            QVariant::fromValue<QObject *>(mainWindow));
    }
    engine.load(QUrl("qrc:/Tray.qml"));

    // Tray.qml's root is SystemTrayIcon, which has no child slot for a
    // Connections, so Backend::alertTriggered is wired to its showMessage
    // here. The tray is the last loaded root.
    if (!engine.rootObjects().isEmpty()) {
        QObject *tray = engine.rootObjects().last();
        QObject::connect(&backend, &Backend::alertTriggered, tray,
            [tray](const QString &, const QString &name, double celsius, double threshold) {
                // 2-arg showMessage: works across all Qt.labs.platform
                // backends. The 4-arg (title,msg,MessageIcon,ms) form is
                // dispatched via QMetaObject, but Q_ARG(int, ...) does not
                // satisfy the enum parameter type — invokeMethod logged
                // "No such method ...(QString,QString,int,int)" and the
                // notification never fired.
                QMetaObject::invokeMethod(tray, "showMessage",
                    Q_ARG(QString, QObject::tr("GPU alerting")),
                    Q_ARG(QString, QObject::tr("%1 is at %2°C (threshold %3°C)")
                        .arg(name).arg(qRound(celsius)).arg(qRound(threshold))));
            });
        QObject::connect(&backend, &Backend::alertCleared, tray,
            [tray](const QString &, const QString &name) {
                QMetaObject::invokeMethod(tray, "showMessage",
                    Q_ARG(QString, QObject::tr("GPU back under threshold")),
                    Q_ARG(QString, QObject::tr("%1 is back below its threshold.").arg(name)));
            });
    }

    // `omarchy agent look app` runs the app offscreen with these set, to see
    // the window without a display: size it to OMARCHY_LOOK_SIZE when given,
    // press the keys in OMARCHY_LOOK_KEYS through the window's Shortcuts,
    // save it once it has settled, and quit.
    if (const QString shot = qEnvironmentVariable("OMARCHY_LOOK_SCREENSHOT"); !shot.isEmpty()) {
        const QStringList size = qEnvironmentVariable("OMARCHY_LOOK_SIZE").split('x');
        if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()); window && size.size() == 2)
            window->resize(size[0].toInt(), size[1].toInt());
        const QStringList keys = qEnvironmentVariable("OMARCHY_LOOK_KEYS").split(' ', Qt::SkipEmptyParts);
        for (int i = 0; i < keys.size(); ++i) {
            QTimer::singleShot(800 + i * 300, &app, [&engine, key = QKeySequence(keys[i])] {
                for (QObject *shortcut : engine.rootObjects().constFirst()->findChildren<QObject *>()) {
                    if (qstrcmp(shortcut->metaObject()->className(), "QQuickShortcut") == 0
                        && shortcut->property("enabled").toBool()
                        && QKeySequence(shortcut->property("sequence").toString()) == key) {
                        QMetaObject::invokeMethod(shortcut, "activated");
                        break;
                    }
                }
            });
        }
        const int delay = qEnvironmentVariableIsSet("OMARCHY_LOOK_DELAY_MS") ? qEnvironmentVariableIntValue("OMARCHY_LOOK_DELAY_MS") : 1500;
        QTimer::singleShot(800 + keys.size() * 300 + delay, &app, [&engine, shot] {
            if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()))
                window->grabWindow().save(shot);
            QCoreApplication::quit();
        });
    }

    return app.exec();
}
