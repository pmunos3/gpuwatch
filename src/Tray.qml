import QtQml
import QtQuick
import Qt.labs.platform

// The tray indicator: a quick-look tooltip over each GPU, and a menu to show
// or hide the window, pause polling, or quit. Loaded only by main.cpp (the
// test loads only Main.qml) so a desktop without an SNI host can't fail the
// window test.
SystemTrayIcon {
    id: tray
    visible: true
    // Swap the icon to the warning badge while any GPU is over its threshold,
    // so the status bar reads "something is wrong" at a glance.
    icon.source: backend.anyAlerting ? "qrc:/gpuwatch-alert.svg" : "qrc:/gpuwatch.svg"

    // Shared with Main.qml's fmt(): [N/A] and empty values become a translated
    // "Not Reported" instead of leaking the raw sentinel into the tooltip.
    function fmt(v) {
        return (!v || v === "[N/A]" || v === "N/A") ? qsTr("Not Reported") : v
    }

    tooltip: {
        const g = backend.gpus
        const header = qsTr("GPU Watch") + " v" + backend.appVersion
        if (g.length === 0)
            return header
        return header + "\n" + g.map(function (row) {
            const alertMark = row.tempAlert ? "⚠ " : ""
            const fanPart = row.fan && row.fan.length > 0 ? " · " + qsTr("Fan %1").arg(fmt(row.fan)) : ""
            return alertMark + "#" + row.index + " " + row.name
                + " · " + fmt(row.utilGpu) + " · " + fmt(row.memoryUsed) + "/" + fmt(row.memoryTotal)
                + " · " + fmt(row.temperature) + "°C · " + fmt(row.power) + fanPart
                + "\n   " + fmt(row.uuid) + "  S/N " + fmt(row.serial) + "  PCI " + fmt(row.pci)
        }).join("\n")
    }

    // Robust show across X11, Wayland (Hyprland/GNOME), and the
    // "window was closed via X button" case. `show()` alone fails on
    // Wayland when the surface was fully released, so set
    // `visibility = Window.Windowed` (defeats a minimized/hidden state),
    // flip `visible` explicitly, then raise + requestActivate. The
    // activate may be refused by the compositor (Wayland rejects
    // self-focus from a background process) but the window will at
    // least reappear.
    // v0.19.5 — the window may not exist yet. Under --quiet with no
    // prior visibility, main.cpp hands lazy-instantiation off to
    // Backend::showMainWindow(), which creates the QQuickWindow on
    // first call, publishes it as the `mainWindow` context property,
    // and shows it. Subsequent hides destroy it so the scene graph
    // isn't leaking GPU memory in the background.
    function showMainWindow() {
        backend.showMainWindow()
    }

    onActivated: function (reason) {
        if (reason === SystemTrayIcon.Trigger || reason === SystemTrayIcon.DoubleClick) {
            if (mainWindow && mainWindow.visible && mainWindow.active)
                backend.hideMainWindow()
            else
                showMainWindow()
        }
    }

    menu: Menu {
        MenuItem {
            text: qsTr("Show window")
            onTriggered: showMainWindow()
        }
        MenuItem {
            text: qsTr("Pause polling")
            checkable: true
            checked: backend.paused
            onTriggered: backend.primaryAction()
        }
        Menu {
            // Silences only the beep; the red card border and the desktop
            // notification still fire on a threshold crossing, so a muted
            // user won't miss the alert, just the ping. The temporary
            // options exist for the "I'm fixing the cooler right now"
            // case so you don't have to remember to un-mute later.
            // Submenu title shows the remaining time when a timed mute
            // is active. muteSecondsRemaining() has no NOTIFY signal, so
            // we drive a 1 Hz counter (`tick`) that invalidates the
            // binding; the counter only runs while a timed mute is live.
            id: muteMenu
            property int tick: 0
            title: {
                const _ = tick  // force re-eval each tick
                const base = qsTr("Mute alert sound")
                if (!backend.audibleAlertsMuted) return base
                const sec = backend.muteSecondsRemaining()
                if (sec <= 0) return base
                const mm = Math.floor(sec / 60)
                const ss = ("0" + (sec % 60)).slice(-2)
                return qsTr("Mute alert sound (%1:%2 left)").arg(mm).arg(ss)
            }
            Timer {
                interval: 1000; repeat: true
                running: backend.audibleAlertsMuted
                         && backend.muteSecondsRemaining() > 0
                onTriggered: muteMenu.tick++
            }

            MenuItem {
                text: qsTr("Mute permanently")
                checkable: true
                checked: backend.audibleAlertsMuted
                onTriggered: backend.audibleAlertsMuted = !backend.audibleAlertsMuted
            }
            MenuItem {
                text: qsTr("Mute for 10 minutes")
                onTriggered: backend.muteFor(600)
            }
            MenuItem {
                text: qsTr("Mute for 1 hour")
                onTriggered: backend.muteFor(3600)
            }
            MenuItem {
                text: qsTr("Mute until temperature clears")
                onTriggered: backend.muteUntilCleared()
            }
            MenuSeparator {}
            MenuItem {
                text: qsTr("Unmute")
                enabled: backend.audibleAlertsMuted
                onTriggered: backend.clearMute()
            }
        }
        MenuSeparator {}
        MenuItem {
            text: qsTr("Quit")
            onTriggered: Qt.quit()
        }
    }

    // The desktop notification on crossing is wired in main.cpp (SystemTrayIcon
    // has no default child slot for Connections, so the C++ side connects
    // Backend::alertTriggered to this object's showMessage method).
}
