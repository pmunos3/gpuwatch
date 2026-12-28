import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import QtQuick.Shapes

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
    readonly property color alertColor: theme.colors.red !== undefined ? theme.colors.red : "#E54B4B"

    // Process-view expansion lives here instead of on the ListView delegate,
    // because the delegate is rebuilt every poll when backend.gpus changes
    // identity — the previous in-delegate flag flashed and reset. Keyed by
    // GPU UUID so cards keep their state across re-renders and hosts.
    property var expandedUuids: ({})
    function toggleExpanded(uuid) {
        if (!uuid) return
        const next = Object.assign({}, expandedUuids)
        if (next[uuid]) delete next[uuid]; else next[uuid] = true
        expandedUuids = next
    }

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
    Shortcut { sequence: "T"; onActivated: thresholds.opened ? thresholds.close() : thresholds.open() }
    Shortcut { sequence: "H"; onActivated: hostsPopup.opened ? hostsPopup.close() : hostsPopup.open() }
    Shortcut { sequence: "G"; onActivated: historyPopup.opened ? historyPopup.close() : historyPopup.open() }
    Shortcut { sequence: "A"; onActivated: aboutPopup.opened ? aboutPopup.close() : aboutPopup.open() }
    Shortcut { sequence: "M"; onActivated: backend.audibleAlertsMuted = !backend.audibleAlertsMuted }

    Item {
        anchors.fill: parent
        LayoutMirroring.enabled: win.rightToLeft
        LayoutMirroring.childrenInherit: true

        ColumnLayout {
            anchors.fill: parent
            anchors.margins: 16
            spacing: 12

            // Title bar: app name + live wall clock + version pill.
            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label {
                    text: "GPU Watch"
                    font.pixelSize: 22
                    font.bold: true
                    color: theme.accent
                }
                // Wall clock, ticked by a 1 Hz Timer. The space of
                // "Updated HH:MM:SS" would cover this, but a steady
                // clock is nicer when the stream briefly stalls.
                Label {
                    id: wallClock
                    text: Qt.formatDateTime(new Date(), "ddd MMM d  HH:mm:ss")
                    color: win.subtleFg
                    font.pixelSize: 13
                    Timer {
                        interval: 1000; repeat: true; running: true
                        onTriggered: wallClock.text =
                            Qt.formatDateTime(new Date(), "ddd MMM d  HH:mm:ss")
                    }
                }
                Item { Layout.fillWidth: true }
                // Version pill in the top-right. Clicking opens About.
                Rectangle {
                    radius: height / 2
                    color: Qt.darker(theme.accent, 2.0)
                    border.color: theme.accent
                    border.width: 1
                    implicitWidth: vlbl.implicitWidth + 16
                    implicitHeight: vlbl.implicitHeight + 6
                    Label {
                        id: vlbl
                        anchors.centerIn: parent
                        text: "v" + backend.appVersion
                        color: theme.accent
                        font.pixelSize: 11
                        font.bold: true
                    }
                    MouseArea {
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: aboutPopup.open()
                    }
                }
            }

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

                Label {
                    objectName: "alertSummary"
                    visible: backend.anyAlerting
                    // Alert summary counts ANY axis crossing, not just
                    // temperature. The old `tempAlert`-only sum could
                    // read 0 while anyAlerting was true (another axis
                    // firing), producing a "0 GPUs" badge.
                    text: {
                        const n = Object.keys(backend.gpus).reduce(function (acc, k) {
                            return acc + (backend.gpus[k].anyAxisAlert ? 1 : 0)
                        }, 0)
                        return "⚠ " + qsTr("%n GPUs alerting", "", n)
                    }
                    color: win.alertColor
                    font.pixelSize: 14
                    font.bold: true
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
                // v0.21.2: visible scrollbar + reserved right-margin so an
                // expanded last-GPU process list can always be reached
                // without hunting for a wheel scroll affordance.
                rightMargin: 10
                ScrollBar.vertical: ScrollBar {
                    policy: ScrollBar.AsNeeded
                    active: true
                }
                // v0.21.3: `backend.gpus` is a QVariantList re-emitted on
                // every 1 Hz poll. ListView re-materialises its delegates
                // and resets `contentY` to 0 each time, which made the
                // user scroll down only to be snapped back to the top.
                // Enabling delegate reuse keeps instances across model
                // updates, and we also save/restore contentY defensively
                // in case reuse misses a frame.
                reuseItems: true
                property real _savedY: 0
                Connections {
                    target: backend
                    function onGpusChanged() {
                        gpuList._savedY = gpuList.contentY
                    }
                }
                onContentHeightChanged: {
                    if (_savedY > 0 && contentHeight > height) {
                        const maxY = Math.max(0, contentHeight - height)
                        contentY = Math.min(_savedY, maxY)
                    }
                }

                // Group rows by host so cards from the same machine sit
                // together under one header. A single-host install still
                // shows the header; it reads "local" and the UI is
                // otherwise unchanged.
                section.property: "host"
                section.criteria: ViewSection.FullString
                section.delegate: Rectangle {
                    width: ListView.view.width
                    height: sectionRow.implicitHeight + 10
                    color: "transparent"
                    required property string section

                    RowLayout {
                        id: sectionRow
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 10

                        Rectangle {
                            width: 8; height: 8; radius: 4
                            property string status: {
                                // Find any row in this section to read hostStatus.
                                for (let i = 0; i < backend.gpus.length; ++i)
                                    if (backend.gpus[i].host === parent.parent.section)
                                        return backend.gpus[i].hostStatus
                                return "pending"
                            }
                            color: status === "ok"       ? "#4CC38A"
                                 : status === "polling"  ? win.subtleFg
                                 : status === "offline"  ? win.alertColor
                                                         : win.subtleFg
                        }
                        Label {
                            text: parent.parent.section
                            font.bold: true
                            font.pixelSize: 13
                            color: theme.foreground
                        }
                        Label {
                            text: {
                                for (let i = 0; i < backend.gpus.length; ++i) {
                                    if (backend.gpus[i].host === parent.parent.section) {
                                        const s = backend.gpus[i].hostStatus
                                        if (s === "offline")
                                            return "· " + qsTr("offline")
                                        if (s === "polling")
                                            return "· " + qsTr("polling…")
                                        return ""
                                    }
                                }
                                return ""
                            }
                            color: win.subtleFg
                            font.pixelSize: 12
                        }
                        Item { Layout.fillWidth: true }
                    }
                }

                delegate: Item {
                    id: cardItem
                    required property var modelData
                    width: ListView.view.width
                    height: card.implicitHeight
                    // Expansion state lives on the window keyed by UUID, so
                    // polling cycles (which replace the model list) don't
                    // collapse a card the user just opened.
                    readonly property bool processesExpanded:
                        win.expandedUuids[modelData.uuid] === true

                    Rectangle {
                        id: card
                        anchors.fill: parent
                        color: modelData.tempAlert
                            ? Qt.rgba(win.alertColor.r, win.alertColor.g, win.alertColor.b, 0.08)
                            : Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.06)
                        border.color: modelData.tempAlert
                            ? win.alertColor
                            : (theme.colors.selection !== undefined ? theme.colors.selection : theme.accent)
                        border.width: modelData.tempAlert ? 2 : 1
                        radius: theme.radius
                        implicitHeight: content.implicitHeight + 24

                        Behavior on border.color { ColorAnimation { duration: 180 } }
                        Behavior on color { ColorAnimation { duration: 180 } }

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
                                    RowLayout {
                                        spacing: 8
                                        Layout.fillWidth: true
                                        Label {
                                            // Display name override from #14; falls back to the
                                            // hardware model. Accent colour too — a user can tint
                                            // a specific card to pick it out of a dense grid.
                                            text: "#" + modelData.index + "  "
                                                  + (modelData.displayName && modelData.displayName.length > 0
                                                     ? modelData.displayName : modelData.name)
                                            color: modelData.displayColor && modelData.displayColor.length > 0
                                                   ? modelData.displayColor : theme.foreground
                                            font.pixelSize: 16
                                            font.bold: true
                                            Layout.fillWidth: true
                                            elide: Text.ElideRight
                                        }
                                        // "Best for next workload" badge: shown on the card
                                        // with the most headroom across temp / util / VRAM /
                                        // fan. Picker hints align with the ollama-pick-gpu.sh
                                        // scoring but live in the backend so every machine
                                        // agrees. Hidden on single-GPU hosts — pointless.
                                        Rectangle {
                                            visible: !!modelData.recommended && backend.gpus.length > 1
                                            Layout.alignment: Qt.AlignVCenter
                                            radius: 10
                                            color: Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, 0.18)
                                            border.color: theme.accent
                                            border.width: 1
                                            implicitHeight: badgeText.implicitHeight + 6
                                            implicitWidth:  badgeText.implicitWidth + 16
                                            Label {
                                                id: badgeText
                                                anchors.centerIn: parent
                                                text: "✦ " + qsTr("Pick next job")
                                                color: theme.accent
                                                font.pixelSize: 11
                                                font.bold: true
                                            }
                                            ToolTip.text: qsTr("Most free VRAM and lowest load — best candidate for a new CUDA/Ollama job")
                                            ToolTip.visible: badgeMouse.containsMouse
                                            MouseArea {
                                                id: badgeMouse
                                                anchors.fill: parent
                                                hoverEnabled: true
                                            }
                                        }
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
                                    readonly property string alertPart: modelData.tempAlert
                                        ? "  ⚠ " + qsTr("> %1°C").arg(Math.round(modelData.threshold)) : ""
                                    // Intel iGPUs don't report a temperature through
                                    // intel_gpu_top; show an em-dash instead of
                                    // "Not Reported°C".
                                    readonly property string tempPart:
                                        !modelData.temperature || modelData.temperature === "[N/A]"
                                            ? "—" : (modelData.temperature + "°C")
                                    text: tempPart + alertPart + "  ·  "
                                          + win.fmt(modelData.power) + fanPart
                                    color: modelData.tempAlert ? win.alertColor : theme.accent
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

                            // 60-second sparkline strip: temp, util, power.
                            // Hidden on brand-new cards (no history yet) so
                            // we don't paint three flat lines on first poll.
                            // Any one of the three series having data is
                            // enough to show the strip — Intel iGPUs have
                            // no temp, so util/power alone qualify.
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 18
                                visible: (modelData.tempHistory && modelData.tempHistory.length > 1)
                                         || (modelData.utilHistory && modelData.utilHistory.length > 1)
                                         || (modelData.powerHistory && modelData.powerHistory.length > 1)

                                Sparkline {
                                    label: qsTr("Temp")
                                    unit: "°C"
                                    series: modelData.tempHistory
                                    strokeColor: modelData.tempAlert ? win.alertColor : theme.accent
                                    minHint: 20
                                    maxHint: Math.max(85, modelData.threshold + 5)
                                    visible: modelData.tempHistory && modelData.tempHistory.length > 1
                                }
                                Sparkline {
                                    label: qsTr("Util")
                                    unit: "%"
                                    series: modelData.utilHistory
                                    strokeColor: theme.accent
                                    minHint: 0
                                    maxHint: 100
                                    visible: modelData.utilHistory && modelData.utilHistory.length > 1
                                }
                                Sparkline {
                                    label: qsTr("Power")
                                    unit: "W"
                                    series: modelData.powerHistory
                                    strokeColor: theme.accent
                                    minHint: 0
                                    maxHint: -1  // auto-fit
                                    visible: modelData.powerHistory && modelData.powerHistory.length > 1
                                }
                            }

                            // Expandable process list. Hidden entirely when
                            // the card reports zero running compute apps so
                            // the row stays compact for most people.
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 6
                                visible: modelData.processes !== undefined
                                         && modelData.processes.length > 0
                                Label {
                                    text: cardItem.processesExpanded ? "▼" : "▶"
                                    color: win.subtleFg
                                    font.pixelSize: 11
                                }
                                Label {
                                    text: qsTr("%1 process(es)").arg(
                                        modelData.processes ? modelData.processes.length : 0)
                                    font.pixelSize: 12
                                    color: win.subtleFg
                                    MouseArea {
                                        anchors.fill: parent
                                        cursorShape: Qt.PointingHandCursor
                                        onClicked: win.toggleExpanded(modelData.uuid)
                                    }
                                }
                                Item { Layout.fillWidth: true }
                            }

                            ColumnLayout {
                                Layout.fillWidth: true
                                spacing: 2
                                visible: cardItem.processesExpanded
                                         && modelData.processes !== undefined
                                         && modelData.processes.length > 0

                                Repeater {
                                    model: modelData.processes
                                    delegate: RowLayout {
                                        required property var modelData
                                        spacing: 10
                                        Layout.fillWidth: true

                                        Label {
                                            text: modelData.pid
                                            font.family: "monospace"
                                            font.pixelSize: 11
                                            color: win.subtleFg
                                            Layout.preferredWidth: 60
                                        }
                                        Label {
                                            text: modelData.name
                                            font.pixelSize: 11
                                            Layout.fillWidth: true
                                            elide: Text.ElideRight
                                        }
                                        Label {
                                            text: modelData.memoryUsed
                                            font.family: "monospace"
                                            font.pixelSize: 11
                                            color: win.subtleFg
                                            Layout.preferredWidth: 90
                                            horizontalAlignment: Text.AlignRight
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                // Shown only when every source is empty. Picks an honest
                // message by looking at the hosts list — "waiting" only for
                // sources that haven't polled yet; anything else surfaces
                // the real offline state so the user knows to press H.
                Label {
                    anchors.centerIn: parent
                    visible: gpuList.count === 0
                    width: parent.width - 48
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.WordWrap
                    color: win.subtleFg
                    text: {
                        if (backend.error.length > 0)
                            return backend.error
                        let offline = 0, pending = 0, errs = []
                        for (let i = 0; i < backend.hosts.length; ++i) {
                            const h = backend.hosts[i]
                            if (h.status === "offline") {
                                offline++
                                if (h.error && h.error.length > 0)
                                    errs.push(h.displayName + ": " + h.error)
                            } else if (h.status !== "ok") {
                                pending++
                            }
                        }
                        if (offline === backend.hosts.length && offline > 0) {
                            let msg = qsTr("All hosts unreachable. Press H to review.")
                            if (errs.length > 0)
                                msg += "\n\n" + errs.join("\n")
                            return msg
                        }
                        if (pending > 0 && offline === 0)
                            return qsTr("Waiting for nvidia-smi…")
                        return qsTr("No GPUs yet. Press H to add a host.")
                    }
                }
            }
        }
    }

    // Per-GPU temperature thresholds, keyed by UUID and persisted by the backend.
    // Each spinbox shows the card's current override (or the default if none),
    // and changes take effect at once.
    Popup {
        id: aboutPopup
        objectName: "aboutPopup"
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        padding: 0
        width: 540
        implicitHeight: aboutColumn.implicitHeight + 40
        background: Rectangle {
            color: theme.background
            border.color: theme.accent
            border.width: 2
            radius: theme.radius
            // Very subtle inner shadow via a nested rect gradient so it
            // reads as a floating card rather than a flat overlay.
            Rectangle {
                anchors.fill: parent
                anchors.margins: 1
                radius: parent.radius - 1
                color: "transparent"
                gradient: Gradient {
                    GradientStop { position: 0.0; color: Qt.rgba(1, 1, 1, 0.03) }
                    GradientStop { position: 1.0; color: Qt.rgba(0, 0, 0, 0.12) }
                }
            }
        }
        ColumnLayout {
            id: aboutColumn
            anchors.fill: parent
            anchors.margins: 24
            spacing: 14

            RowLayout {
                Layout.alignment: Qt.AlignHCenter
                Layout.fillWidth: true
                spacing: 24

                // Stylised GPU card. PCB + heatsink strip + two
                // spinning cooler fans + I/O bracket on the right.
                // Fan speed scales with the hottest card's utilization,
                // so under load the medallion visibly spins up like a
                // real cooler. The two fans spin at slightly different
                // rates so they don't move in lockstep.
                Item {
                    id: gpuMedallion
                    width: 200; height: 110
                    // Shared hottest-util reading so both fans track it.
                    property real hottestUtil: {
                        let u = 10
                        for (let i = 0; i < backend.gpus.length; ++i)
                            u = Math.max(u, backend.gpus[i].utilGpuPct || 0)
                        return u
                    }
                    // PCB body.
                    Rectangle {
                        anchors.fill: parent
                        anchors.rightMargin: 14  // leave room for the bracket
                        radius: 10
                        gradient: Gradient {
                            GradientStop { position: 0.0; color: Qt.darker(theme.background, 1.1) }
                            GradientStop { position: 1.0; color: Qt.darker(theme.background, 1.6) }
                        }
                        border.color: theme.accent
                        border.width: 2
                        // Top heatsink strip.
                        Rectangle {
                            anchors.top: parent.top
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.margins: 10
                            height: 12
                            radius: 3
                            color: Qt.darker(theme.accent, 1.8)
                            // Heatsink fin lines.
                            Row {
                                anchors.centerIn: parent
                                spacing: 3
                                Repeater {
                                    model: 24
                                    delegate: Rectangle {
                                        width: 1; height: 8
                                        color: Qt.darker(theme.accent, 2.5)
                                    }
                                }
                            }
                        }
                        // Two fan openings (circular wells) side by side.
                        Row {
                            anchors.horizontalCenter: parent.horizontalCenter
                            anchors.bottom: parent.bottom
                            anchors.bottomMargin: 10
                            spacing: 10
                            Repeater {
                                model: 2
                                delegate: Rectangle {
                                    width: 62; height: 62; radius: 31
                                    color: Qt.darker(theme.background, 1.6)
                                    border.color: Qt.darker(theme.accent, 1.5)
                                    border.width: 1
                                    // Fan: seven-blade Canvas spinning
                                    // on a RotationAnimation. Odd fan
                                    // (index 1) runs 15% faster so the
                                    // two look independent instead of a
                                    // reflection.
                                    Item {
                                        id: fanWrap
                                        anchors.centerIn: parent
                                        width: 54; height: 54
                                        RotationAnimation on rotation {
                                            from: 0
                                            to: index % 2 === 0 ? 360 : -360
                                            duration: Math.max(500, 4000 - gpuMedallion.hottestUtil * 30)
                                                      * (index === 1 ? 0.85 : 1.0)
                                            loops: Animation.Infinite
                                            running: !backend.paused
                                        }
                                        Canvas {
                                            anchors.fill: parent
                                            renderStrategy: Canvas.Threaded
                                            onPaint: {
                                                const ctx = getContext("2d")
                                                ctx.reset()
                                                ctx.fillStyle = theme.accent
                                                for (let i = 0; i < 7; ++i) {
                                                    const a0 = (i * 51.4 - 10) * Math.PI / 180
                                                    const a1 = (i * 51.4 + 20) * Math.PI / 180
                                                    ctx.beginPath()
                                                    ctx.moveTo(27, 27)
                                                    ctx.lineTo(27 + 23 * Math.cos(a0),
                                                               27 + 23 * Math.sin(a0))
                                                    ctx.lineTo(27 + 23 * Math.cos(a1),
                                                               27 + 23 * Math.sin(a1))
                                                    ctx.closePath()
                                                    ctx.fill()
                                                }
                                            }
                                        }
                                        Rectangle {
                                            anchors.centerIn: parent
                                            width: 12; height: 12; radius: 6
                                            color: Qt.darker(theme.background, 2.0)
                                            border.color: theme.accent
                                            border.width: 1
                                        }
                                    }
                                }
                            }
                        }
                    }
                    // I/O bracket on the right edge, with two "port"
                    // slots so it reads as a PCIe card.
                    Rectangle {
                        anchors.top: parent.top
                        anchors.bottom: parent.bottom
                        anchors.right: parent.right
                        width: 14
                        radius: 2
                        color: Qt.darker(theme.background, 2.0)
                        border.color: theme.accent
                        border.width: 1
                        Column {
                            anchors.centerIn: parent
                            spacing: 6
                            Rectangle { width: 6; height: 4; color: theme.accent; radius: 1 }
                            Rectangle { width: 6; height: 4; color: theme.accent; radius: 1 }
                        }
                    }
                }
                ColumnLayout {
                    spacing: 4
                    Layout.fillWidth: true
                    Label {
                        text: "GPU Watch"
                        font.pixelSize: 26
                        font.bold: true
                        color: theme.accent
                    }
                    Label {
                        text: qsTr("Version %1").arg(backend.appVersion)
                        font.pixelSize: 13
                        color: win.subtleFg
                    }
                    Label {
                        text: qsTr("A live per-GPU window for NVIDIA, Intel and AMD cards.")
                        font.pixelSize: 11
                        color: win.subtleFg
                        wrapMode: Text.WordWrap
                        // Fill the column — don't hard-code a width.
                        // That way the text wraps within whatever the
                        // popup's own margins leave (popup width minus
                        // the GPU medallion width minus the RowLayout
                        // spacing minus the two column margins).
                        Layout.fillWidth: true
                    }
                }
            }

            Rectangle {
                Layout.fillWidth: true
                height: 1
                color: Qt.rgba(1, 1, 1, 0.08)
            }

            GridLayout {
                columns: 2
                columnSpacing: 20
                rowSpacing: 4
                Layout.alignment: Qt.AlignHCenter
                Label { text: qsTr("Author");    color: win.subtleFg; font.pixelSize: 11 }
                Label { text: "omega23gamma";     color: theme.accent; font.pixelSize: 11; font.bold: true }
                Label { text: qsTr("Project");   color: win.subtleFg; font.pixelSize: 11 }
                Label { text: "github.com/pmunos3/gpuwatch"; color: theme.accent; font.pixelSize: 11 }
                Label { text: qsTr("License");   color: win.subtleFg; font.pixelSize: 11 }
                Label { text: "MIT";              color: theme.accent; font.pixelSize: 11 }
                Label { text: qsTr("Built with");color: win.subtleFg; font.pixelSize: 11 }
                Label { text: "Qt 6 · QML · C++"; color: theme.accent; font.pixelSize: 11 }
            }

            Label {
                Layout.alignment: Qt.AlignHCenter
                text: qsTr("Co-developed with Claude")
                font.pixelSize: 10
                font.italic: true
                color: win.subtleFg
            }

            Button {
                Layout.alignment: Qt.AlignHCenter
                text: qsTr("Close")
                onClicked: aboutPopup.close()
                Material.roundedScale: theme.radius
            }
        }
    }

    Popup {
        id: historyPopup
        objectName: "historyPopup"
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        padding: 20
        width: Math.min(parent.width - 40, 820)
        height: Math.min(parent.height - 40, 560)
        background: Rectangle {
            color: theme.background
            border.color: theme.accent
            radius: theme.radius
        }
        // Refresh every second while open so freshly-sampled points
        // show up without the user closing/reopening the popup.
        Timer {
            interval: 1000; repeat: true
            running: historyPopup.opened
            onTriggered: historyRepeater.model = backend.gpus
        }
        ColumnLayout {
            anchors.fill: parent
            spacing: 12
            Label {
                text: qsTr("History — last 15 minutes")
                font.pixelSize: 18
                font.bold: true
            }
            ScrollView {
                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: true
                ColumnLayout {
                    width: historyPopup.availableWidth - 20
                    spacing: 16
                    Repeater {
                        id: historyRepeater
                        model: backend.gpus
                        delegate: ColumnLayout {
                            required property var modelData
                            spacing: 2
                            Layout.fillWidth: true
                            Label {
                                text: modelData.host + " #" + modelData.index
                                      + "  " + modelData.name
                                font.bold: true
                                elide: Text.ElideRight
                                Layout.fillWidth: true
                            }
                            // Temperature trace. Canvas lets us draw a
                            // full line without pulling in a charting
                            // dep; 15 min at 1 Hz = 900 points, well
                            // within what Canvas handles smoothly.
                            Canvas {
                                id: canv
                                Layout.fillWidth: true
                                Layout.preferredHeight: 100
                                renderStrategy: Canvas.Threaded
                                property var samples: backend.history(modelData.uuid)
                                onPaint: {
                                    const ctx = getContext("2d")
                                    ctx.reset()
                                    const n = samples ? samples.length : 0
                                    if (n < 2) { ctx.fillStyle = "#888";
                                        ctx.fillText(qsTr("Collecting…"), 8, 20); return }
                                    let lo = Infinity, hi = -Infinity
                                    for (let i = 0; i < n; ++i) {
                                        const v = samples[i].temp
                                        if (v < lo) lo = v
                                        if (v > hi) hi = v
                                    }
                                    const pad = Math.max(1, (hi - lo) * 0.1)
                                    lo -= pad; hi += pad
                                    const w = width, h = height
                                    // Alert threshold line
                                    const th = modelData.threshold
                                    if (th > lo && th < hi) {
                                        const ty = h - (th - lo) / (hi - lo) * h
                                        ctx.strokeStyle = win.alertColor
                                        ctx.setLineDash([4, 3])
                                        ctx.beginPath()
                                        ctx.moveTo(0, ty); ctx.lineTo(w, ty)
                                        ctx.stroke()
                                        ctx.setLineDash([])
                                    }
                                    // Temp trace
                                    ctx.strokeStyle = win.accent
                                    ctx.lineWidth = 1.5
                                    ctx.beginPath()
                                    for (let i = 0; i < n; ++i) {
                                        const x = (i / (n - 1)) * w
                                        const v = samples[i].temp
                                        const y = h - (v - lo) / (hi - lo) * h
                                        if (i === 0) ctx.moveTo(x, y)
                                        else         ctx.lineTo(x, y)
                                    }
                                    ctx.stroke()
                                    // Axis labels
                                    ctx.fillStyle = win.subtleFg
                                    ctx.font = "10px sans-serif"
                                    ctx.fillText(hi.toFixed(0) + "°C", 2, 10)
                                    ctx.fillText(lo.toFixed(0) + "°C", 2, h - 2)
                                }
                                Connections {
                                    target: historyRepeater
                                    function onModelChanged() {
                                        canv.samples = backend.history(modelData.uuid)
                                        canv.requestPaint()
                                    }
                                }
                            }
                        }
                    }
                }
            }
            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                Button {
                    text: qsTr("Close")
                    onClicked: historyPopup.close()
                    Material.roundedScale: theme.radius
                }
            }
        }
    }

    Popup {
        id: thresholds
        objectName: "thresholds"
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        padding: 20
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection !== undefined ? theme.colors.selection : theme.accent
            radius: theme.radius
        }

        ColumnLayout {
            spacing: 12
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Label {
                text: qsTr("Alert thresholds")
                font.pixelSize: 16
                font.bold: true
            }
            Label {
                text: qsTr("Each card alerts when any axis crosses its threshold. Defaults: %1°C temp, %2% fan, %3% power, %4% util.")
                      .arg(backend.defaultThresholds.temp)
                      .arg(backend.defaultThresholds.fanPct)
                      .arg(backend.defaultThresholds.powerPct)
                      .arg(backend.defaultThresholds.utilPct)
                color: win.subtleFg
                font.pixelSize: 12
                wrapMode: Text.WordWrap
                Layout.preferredWidth: 640
            }

            Repeater {
                model: backend.gpus
                delegate: ColumnLayout {
                    required property var modelData
                    spacing: 6
                    Layout.fillWidth: true

                    Label {
                        text: "#" + modelData.index + "  " + modelData.name
                        font.bold: true
                        elide: Text.ElideRight
                        Layout.preferredWidth: 640
                    }
                    // Material SpinBox's up/down indicators each eat
                    // `Material.touchTarget` (48 px) of inner width. The
                    // old 90–110 px boxes left ≤14 px for the digits,
                    // so the number was clipped out (user saw only the
                    // +/− arrows). Each SpinBox below is ≥ 150 px: 96 px
                    // for the two indicators plus ≥54 px for three-digit
                    // readouts.
                    RowLayout {
                        spacing: 10
                        Layout.fillWidth: true
                        // Temperature °C, 30..110
                        Label { text: qsTr("Temp"); Layout.preferredWidth: 46; color: win.subtleFg }
                        SpinBox {
                            objectName: "threshold_" + modelData.index
                            from: 30; to: 110; editable: true
                            value: Math.round(backend.thresholdAxis(modelData.uuid, "temp"))
                            onValueModified: backend.setThresholdAxis(modelData.uuid, "temp", value)
                            Layout.preferredWidth: 160
                        }
                        Label { text: "°C"; color: win.subtleFg; Layout.preferredWidth: 22 }
                        // Fan %
                        Label { text: qsTr("Fan"); Layout.preferredWidth: 32; color: win.subtleFg }
                        SpinBox {
                            objectName: "thresholdFan_" + modelData.index
                            from: 0; to: 100; editable: true
                            value: Math.round(backend.thresholdAxis(modelData.uuid, "fanPct"))
                            onValueModified: backend.setThresholdAxis(modelData.uuid, "fanPct", value)
                            Layout.preferredWidth: 150
                        }
                        Label { text: "%"; color: win.subtleFg; Layout.preferredWidth: 14 }
                        // Power % of TDP
                        Label { text: qsTr("Power"); Layout.preferredWidth: 46; color: win.subtleFg }
                        SpinBox {
                            objectName: "thresholdPower_" + modelData.index
                            from: 0; to: 100; editable: true
                            value: Math.round(backend.thresholdAxis(modelData.uuid, "powerPct"))
                            onValueModified: backend.setThresholdAxis(modelData.uuid, "powerPct", value)
                            Layout.preferredWidth: 150
                        }
                        Label { text: "%"; color: win.subtleFg; Layout.preferredWidth: 14 }
                        // Util %
                        Label { text: qsTr("Util"); Layout.preferredWidth: 34; color: win.subtleFg }
                        SpinBox {
                            objectName: "thresholdUtil_" + modelData.index
                            from: 0; to: 100; editable: true
                            value: Math.round(backend.thresholdAxis(modelData.uuid, "utilPct"))
                            onValueModified: backend.setThresholdAxis(modelData.uuid, "utilPct", value)
                            Layout.preferredWidth: 150
                        }
                        Label { text: "%"; color: win.subtleFg; Layout.preferredWidth: 14 }
                        // Per-card reset to defaults (every axis at once)
                        Button {
                            text: qsTr("Reset")
                            objectName: "reset_" + modelData.index
                            flat: true
                            onClicked: backend.resetThresholds(modelData.uuid)
                            Material.roundedScale: theme.radius
                        }
                    }
                    // #14 — Per-card display-name + accent-color overrides.
                    // One narrow row so the thresholds row stays the primary focus.
                    RowLayout {
                        spacing: 10
                        Layout.fillWidth: true
                        Label { text: qsTr("Name");  Layout.preferredWidth: 46; color: win.subtleFg }
                        TextField {
                            id: nameField
                            objectName: "displayName_" + modelData.index
                            placeholderText: modelData.name
                            // v0.21.3: break the text binding while this
                            // field has focus so a backend.gpusChanged
                            // (1 Hz under alert thresholds) can't clobber
                            // what the user is typing mid-edit.
                            Binding on text {
                                value: backend.gpuDisplayName(modelData.uuid)
                                when: !nameField.activeFocus
                            }
                            onEditingFinished: backend.setGpuDisplayName(modelData.uuid, text)
                            Layout.preferredWidth: 220
                        }
                        Label { text: qsTr("Color"); Layout.preferredWidth: 42; color: win.subtleFg }
                        TextField {
                            id: colorField
                            objectName: "displayColor_" + modelData.index
                            placeholderText: "#4a90e2"
                            Binding on text {
                                value: backend.gpuColor(modelData.uuid)
                                when: !colorField.activeFocus
                            }
                            onEditingFinished: backend.setGpuColor(modelData.uuid, text)
                            Layout.preferredWidth: 100
                        }
                        // Swatch next to the field so the user sees the colour live.
                        Rectangle {
                            Layout.preferredWidth: 22; Layout.preferredHeight: 22; radius: 4
                            color: {
                                const c = backend.gpuColor(modelData.uuid)
                                return c && c.length > 0 ? c : "transparent"
                            }
                            border.color: win.subtleFg; border.width: 1
                        }
                        // Theme-palette chips. `theme.colors` is a
                        // QVariantMap populated from the active Omarchy
                        // theme, so the chips follow whatever keys that
                        // theme exposes. Theme.accent is prepended so
                        // the primary accent is always available even
                        // if a theme doesn't list it under `colors`.
                        Repeater {
                            id: paletteChips
                            // Capture the card's modelData.uuid once —
                            // the delegate's own `modelData` is a chip
                            // colour string, so it shadows the outer
                            // modelData.
                            property string ownerUuid: modelData.uuid
                            model: {
                                const seen = {}
                                const out = []
                                const push = function (c) {
                                    if (!c) return
                                    const s = c.toString().toLowerCase()
                                    if (s === "#00000000" || seen[s]) return
                                    seen[s] = true
                                    out.push(s)
                                }
                                push(theme.accent)
                                const keys = Object.keys(theme.colors || {})
                                for (let i = 0; i < keys.length; ++i)
                                    push(theme.colors[keys[i]])
                                return out.slice(0, 9)
                            }
                            delegate: Rectangle {
                                Layout.preferredWidth: 20; Layout.preferredHeight: 20
                                radius: 4
                                color: modelData
                                border.color: (backend.gpuColor(paletteChips.ownerUuid) || "").toLowerCase() === modelData
                                              ? theme.foreground : win.subtleFg
                                border.width: (backend.gpuColor(paletteChips.ownerUuid) || "").toLowerCase() === modelData ? 2 : 1
                                MouseArea {
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    cursorShape: Qt.PointingHandCursor
                                    onClicked: backend.setGpuColor(paletteChips.ownerUuid, modelData)
                                    ToolTip.visible: containsMouse
                                    ToolTip.delay: 400
                                    ToolTip.text: modelData
                                }
                            }
                        }
                        Button {
                            text: qsTr("Clear name/colour")
                            flat: true
                            onClicked: backend.resetGpuOverride(modelData.uuid)
                            Material.roundedScale: theme.radius
                        }
                        Item { Layout.fillWidth: true }
                    }
                }
            }

            // #15 — Start minimized toggle. When on, launch hides the
            // window regardless of its last-known visibility state, so
            // tray-first users don't get surprised by a popped window
            // on every login.
            RowLayout {
                Layout.fillWidth: true
                CheckBox {
                    id: startMinChk
                    objectName: "startMinimized"
                    text: qsTr("Start minimized to tray (hide window on launch)")
                    checked: backend.startMinimized
                    onToggled: backend.setStartMinimized(checked)
                }
            }

            RowLayout {
                Layout.fillWidth: true
                Button {
                    text: qsTr("Reset all to defaults")
                    flat: true
                    onClicked: {
                        for (let i = 0; i < backend.gpus.length; ++i)
                            backend.resetThresholds(backend.gpus[i].uuid)
                    }
                    Material.roundedScale: theme.radius
                }
                Item { Layout.fillWidth: true }
                Button {
                    text: qsTr("Close")
                    onClicked: thresholds.close()
                    Material.roundedScale: theme.radius
                }
            }
        }
    }

    // Remote hosts over SSH. One row per configured host with Remove; a
    // footer row to type an alias and add it. Credentials live in the user's
    // ~/.ssh/config — gpuwatch only stores the alias and display name.
    Popup {
        id: hostsPopup
        objectName: "hostsPopup"
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        padding: 20
        width: 520
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection !== undefined ? theme.colors.selection : theme.accent
            radius: theme.radius
        }

        ColumnLayout {
            spacing: 12
            width: parent.width
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Label {
                text: qsTr("Hosts")
                font.pixelSize: 16
                font.bold: true
            }
            Label {
                text: qsTr("Add a remote machine. gpuwatch runs `ssh <target> nvidia-smi` on it, where <target> is anything your SSH already resolves — an alias from ~/.ssh/config, a plain hostname, or an IP. Key-based auth must already be set up; gpuwatch runs ssh in BatchMode and will not prompt for a password.")
                color: win.subtleFg
                font.pixelSize: 12
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }

            Repeater {
                model: backend.hosts
                delegate: ColumnLayout {
                    required property var modelData
                    spacing: 2
                    Layout.fillWidth: true

                    RowLayout {
                        spacing: 12
                        Layout.fillWidth: true

                        Rectangle {
                            width: 8; height: 8; radius: 4
                            color: modelData.status === "ok"      ? "#4CC38A"
                                 : modelData.status === "offline" ? win.alertColor
                                                                  : win.subtleFg
                        }
                        Label {
                            text: modelData.displayName
                            font.bold: true
                            Layout.preferredWidth: 140
                            elide: Text.ElideRight
                        }
                        Label {
                            text: modelData.kind === "local" ? qsTr("(local)")
                                                             : "ssh " + modelData.alias
                            color: win.subtleFg
                            font.pixelSize: 12
                            Layout.fillWidth: true
                            elide: Text.ElideRight
                        }
                        Button {
                            text: qsTr("Remove")
                            objectName: "removeHost_" + modelData.id
                            flat: true
                            visible: modelData.kind !== "local"
                            onClicked: backend.removeHost(modelData.id)
                            Material.roundedScale: theme.radius
                        }
                    }
                    // Per-vendor breakdown: one row per vendor stream so
                    // "nvidia ok, intel offline (intel_gpu_top not found)"
                    // is legible instead of hiding behind the worst-wins
                    // host dot. Also surface the per-vendor error.
                    Repeater {
                        model: modelData.sources || []
                        delegate: ColumnLayout {
                            required property var modelData
                            spacing: 1
                            Layout.fillWidth: true
                            Layout.leftMargin: 20
                            RowLayout {
                                spacing: 8
                                Rectangle {
                                    width: 6; height: 6; radius: 3
                                    color: modelData.status === "ok"      ? "#4CC38A"
                                         : modelData.status === "offline" ? win.alertColor
                                                                          : win.subtleFg
                                }
                                Label {
                                    text: modelData.vendor
                                    color: win.subtleFg
                                    font.pixelSize: 11
                                    Layout.preferredWidth: 60
                                }
                                Label {
                                    text: modelData.status
                                    color: win.subtleFg
                                    font.pixelSize: 11
                                }
                            }
                            Label {
                                visible: modelData.status === "offline" && modelData.error.length > 0
                                text: "      ⚠ " + modelData.error
                                color: win.alertColor
                                font.pixelSize: 11
                                wrapMode: Text.WordWrap
                                Layout.fillWidth: true
                            }
                        }
                    }
                }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 8

                TextField {
                    id: newHostAlias
                    objectName: "newHostAlias"
                    placeholderText: qsTr("SSH alias, hostname, or IP")
                    Layout.fillWidth: true
                }
                Button {
                    text: qsTr("Add")
                    objectName: "addHost"
                    enabled: newHostAlias.text.trim().length > 0
                    onClicked: {
                        backend.addHost(newHostAlias.text.trim(), "")
                        newHostAlias.text = ""
                    }
                    Material.roundedScale: theme.radius
                }
            }

            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                Button {
                    text: qsTr("Close")
                    onClicked: hostsPopup.close()
                    Material.roundedScale: theme.radius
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
                    { keys: "T", action: qsTr("Temperature thresholds") },
                    { keys: "H", action: qsTr("Hosts") },
                    { keys: "G", action: qsTr("History (last 15 min)") },
                    { keys: "A", action: qsTr("About gpuwatch") },
                    { keys: "M", action: qsTr("Mute or unmute the alert sound") },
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
