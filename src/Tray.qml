import Qt.labs.platform

// The tray indicator: a quick-look tooltip over each GPU, and a menu to show
// or hide the window, pause polling, or quit. Loaded only by main.cpp (the
// test loads only Main.qml) so a desktop without an SNI host can't fail the
// window test.
SystemTrayIcon {
    visible: true
    icon.source: "qrc:/gpuwatch.svg"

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
            const fanPart = row.fan && row.fan.length > 0 ? " · " + qsTr("Fan %1").arg(fmt(row.fan)) : ""
            return "#" + row.index + " " + row.name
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
        MenuSeparator {}
        MenuItem {
            text: qsTr("Quit")
            onTriggered: Qt.quit()
        }
    }
}
