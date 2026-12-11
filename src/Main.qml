import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

ApplicationWindow {
    id: win
    width: 820
    height: 560
    minimumWidth: 560
    minimumHeight: 360
    visible: true
    title: "GPU Watch"
    color: theme.background

    Material.theme: theme.light ? Material.Light : Material.Dark
    Material.accent: theme.accent
    Material.background: theme.background
    Material.foreground: theme.foreground

    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    readonly property color subtleFg: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.70)

    // nvidia-smi returns [N/A] for fields a card doesn't expose (power on
    // the T400, serial on consumer cards). Render those as a translated
    // "Not Reported" everywhere instead of propagating the raw sentinel.
    function fmt(value) {
        return (!value || value === "[N/A]" || value === "N/A") ? qsTr("Not Reported") : value
    }

    // PCI ids arrive as domain:bus:device.function (domain almost always 0);
    // show the short BDF so the subtitle fits.
    function shortPci(value) {
        if (!value || value === "[N/A]" || value === "N/A")
            return qsTr("Not Reported")
        const parts = value.split(":")
        return parts.length >= 3 ? parts.slice(-2).join(":") : value
    }

    Shortcut { sequence: "?"; onActivated: help.opened ? help.close() : help.open() }
    Shortcut { sequence: "Q"; onActivated: Qt.quit() }
    Shortcut { sequence: "Space"; onActivated: backend.primaryAction() }
    Shortcut { sequence: "R"; onActivated: backend.refreshNow() }

    Item {
        anchors.fill: parent
        LayoutMirroring.enabled: win.rightToLeft
        LayoutMirroring.childrenInherit: true

        ColumnLayout {
            anchors.fill: parent
            anchors.margins: 16
            spacing: 12

            // Status bar: paused / last update / any error.
            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label {
                    objectName: "status"
                    text: backend.paused
                        ? qsTr("Paused")
                        : (backend.lastUpdated.length > 0
                            ? qsTr("Updated %1").arg(backend.lastUpdated)
                            : qsTr("Reading…"))
                    color: backend.paused ? theme.accent : win.subtleFg
                    font.pixelSize: 14
                }

                Item { Layout.fillWidth: true }

                Label {
                    objectName: "errorLabel"
                    visible: backend.error.length > 0
                    text: backend.error
                    color: theme.colors.red !== undefined ? theme.colors.red : theme.accent
                    font.pixelSize: 14
                    elide: Text.ElideRight
                    Layout.maximumWidth: 420
                }
            }

            ListView {
                id: gpuList
                objectName: "gpuList"
                Layout.fillWidth: true
                Layout.fillHeight: true
                model: backend.gpus
                clip: true
                spacing: 10
                boundsBehavior: Flickable.StopAtBounds

                delegate: Item {
                    required property var modelData
                    width: ListView.view.width
                    height: card.implicitHeight

                    Rectangle {
                        id: card
                        anchors.fill: parent
                        color: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.06)
                        border.color: theme.colors.selection !== undefined ? theme.colors.selection : theme.accent
                        radius: theme.radius
                        implicitHeight: content.implicitHeight + 24

                        ColumnLayout {
                            id: content
                            anchors.fill: parent
                            anchors.margins: 12
                            spacing: 8

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 12

                                CardIcon {
                                    // Spin at the real fan speed when the card reports it; fall
                                    // back to GPU utilization when it doesn't.
                                    utilization: modelData.fanPct >= 0 ? modelData.fanPct : modelData.utilGpuPct
                                    Layout.preferredWidth: 64
                                    Layout.preferredHeight: 42
                                    Layout.alignment: Qt.AlignTop
                                }
                                ColumnLayout {
                                    Layout.fillWidth: true
                                    Layout.alignment: Qt.AlignTop
                                    spacing: 3
                                    Label {
                                        text: "#" + modelData.index + "  " + modelData.name
                                        font.pixelSize: 16
                                        font.bold: true
                                        Layout.fillWidth: true
                                        elide: Text.ElideRight
                                    }
                                    Label {
                                        text: win.fmt(modelData.uuid)
                                              + "  ·  " + qsTr("S/N: %1").arg(win.fmt(modelData.serial))
                                        font.pixelSize: 11
                                        font.family: "monospace"
                                        color: win.subtleFg
                                        Layout.fillWidth: true
                                        elide: Text.ElideRight
                                    }
                                }
                                Label {
                                    readonly property string fanPart: modelData.fan && modelData.fan.length > 0
                                        ? "  ·  " + qsTr("Fan %1").arg(win.fmt(modelData.fan)) : ""
                                    text: win.fmt(modelData.temperature) + "°C  ·  "
                                          + win.fmt(modelData.power) + fanPart
                                    color: theme.accent
                                    font.pixelSize: 15
                                    font.bold: true
                                    // Sits on the name line so the subtitle below has clear room.
                                    Layout.alignment: Qt.AlignTop
                                    topPadding: 2
                                }
                            }

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 12
                                Label {
                                    text: qsTr("GPU")
                                    Layout.preferredWidth: 72
                                    color: win.subtleFg
                                }
                                ProgressBar {
                                    Layout.fillWidth: true
                                    from: 0
                                    to: 100
                                    value: modelData.utilGpuPct
                                }
                                Label {
                                    Layout.preferredWidth: 60
                                    horizontalAlignment: Text.AlignRight
                                    text: modelData.utilGpu
                                }
                            }

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 12
                                Label {
                                    text: qsTr("Memory")
                                    Layout.preferredWidth: 72
                                    color: win.subtleFg
                                }
                                ProgressBar {
                                    Layout.fillWidth: true
                                    from: 0
                                    to: modelData.memoryTotalMiB > 0 ? modelData.memoryTotalMiB : 1
                                    value: modelData.memoryUsedMiB
                                }
                                Label {
                                    Layout.preferredWidth: 180
                                    horizontalAlignment: Text.AlignRight
                                    text: win.fmt(modelData.memoryUsed) + " / " + win.fmt(modelData.memoryTotal)
                                }
                            }

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 18
                                Label {
                                    text: qsTr("Free: %1").arg(win.fmt(modelData.memoryFree))
                                    font.pixelSize: 12
                                    color: win.subtleFg
                                }
                                Label {
                                    text: qsTr("Reserved: %1").arg(win.fmt(modelData.memoryReserved))
                                    font.pixelSize: 12
                                    color: win.subtleFg
                                }
                                Label {
                                    text: qsTr("Mem bus: %1").arg(win.fmt(modelData.utilMemory))
                                    font.pixelSize: 12
                                    color: win.subtleFg
                                }
                                Item { Layout.fillWidth: true }
                                Label {
                                    text: qsTr("PCI: %1").arg(win.shortPci(modelData.pci))
                                    font.pixelSize: 12
                                    font.family: "monospace"
                                    color: win.subtleFg
                                }
                            }
                        }
                    }
                }

                // Only shown when the model is still empty; otherwise invisible.
                Label {
                    anchors.centerIn: parent
                    visible: gpuList.count === 0
                    text: backend.error.length > 0 ? backend.error : qsTr("Waiting for nvidia-smi…")
                    color: win.subtleFg
                }
            }
        }
    }

    Popup {
        id: help
        objectName: "help"
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        padding: 24
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection !== undefined ? theme.colors.selection : theme.accent
            radius: theme.radius
        }

        ColumnLayout {
            spacing: 8
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Repeater {
                model: [
                    { keys: "Space", action: qsTr("Pause or resume") },
                    { keys: "R", action: qsTr("Refresh now") },
                    { keys: "?", action: qsTr("Show or hide the shortcuts") },
                    { keys: "Q", action: qsTr("Quit") }
                ]
                delegate: RowLayout {
                    required property var modelData
                    spacing: 24

                    Label {
                        Layout.preferredWidth: 80
                        text: modelData.keys
                        color: theme.accent
                        font.bold: true
                    }
                    Label { text: modelData.action }
                }
            }
        }
    }
}
