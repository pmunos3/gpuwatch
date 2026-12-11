import Qt.labs.platform

// The tray indicator: a quick-look tooltip over each GPU, and a menu to show
// or hide the window, pause polling, or quit. Loaded only by main.cpp (the
// test loads only Main.qml) so a desktop without an SNI host can't fail the
// window test.
SystemTrayIcon {
    visible: true
    icon.source: "qrc:/gpuwatch.svg"

    tooltip: {
        const g = backend.gpus
        if (g.length === 0)
            return qsTr("GPU Watch")
        return g.map(function (row) {
            const sn = (row.serial && row.serial !== "[N/A]") ? "  S/N " + row.serial : ""
            return "#" + row.index + " " + row.name
                + " · " + row.utilGpu + " · " + row.memoryUsed + "/" + row.memoryTotal
                + " · " + row.temperature + "°C"
                + "\n   " + row.uuid + sn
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
        MenuSeparator {}
        MenuItem {
            text: qsTr("Quit")
            onTriggered: Qt.quit()
        }
    }
}
