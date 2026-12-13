import QtQml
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
        if (g.length === 0)
            return qsTr("GPU Watch")
        return g.map(function (row) {
            const alertMark = row.tempAlert ? "⚠ " : ""
            const fanPart = row.fan && row.fan.length > 0 ? " · " + qsTr("Fan %1").arg(fmt(row.fan)) : ""
            return alertMark + "#" + row.index + " " + row.name
                + " · " + fmt(row.utilGpu) + " · " + fmt(row.memoryUsed) + "/" + fmt(row.memoryTotal)
                + " · " + fmt(row.temperature) + "°C · " + fmt(row.power) + fanPart
                + "\n   " + fmt(row.uuid) + "  S/N " + fmt(row.serial) + "  PCI " + fmt(row.pci)
        }).join("\n")
    }

    onActivated: function (reason) {
        if (reason === SystemTrayIcon.Trigger || reason === SystemTrayIcon.DoubleClick) {
            if (mainWindow.visible && mainWindow.active)
                mainWindow.hide()
            else {
                mainWindow.show()
                mainWindow.raise()
                mainWindow.requestActivate()
            }
        }
    }

    menu: Menu {
        MenuItem {
            text: qsTr("Show window")
            onTriggered: {
                mainWindow.show()
                mainWindow.raise()
                mainWindow.requestActivate()
            }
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
            title: qsTr("Mute alert sound")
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
