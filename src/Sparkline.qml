import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// A small inline line chart of the last N samples of one metric. Repaints on
// each new `series` value; renders a muted stroke over a soft band so the
// row stays legible without dominating the card.
//
// Usage:
//   Sparkline {
//       label: "Temp"; unit: "°C"
//       series: modelData.tempHistory
//       strokeColor: theme.accent
//       minHint: 20; maxHint: 90      // maxHint < 0 = auto-fit to series
//   }
Item {
    id: root
    implicitWidth: label.implicitWidth + chart.implicitWidth + currentLabel.implicitWidth + 12
    implicitHeight: 22
    Layout.preferredHeight: 22
    Layout.fillWidth: true

    property string label: ""
    property string unit: ""
    property var series: []
    property color strokeColor: "#888"
    property real minHint: 0
    property real maxHint: -1  // negative means auto-fit

    RowLayout {
        anchors.fill: parent
        spacing: 6

        Label {
            id: label
            text: root.label
            font.pixelSize: 11
            color: Qt.rgba(1, 1, 1, 0.55)
            Layout.preferredWidth: 44
        }

        Canvas {
            id: chart
            Layout.fillWidth: true
            Layout.preferredHeight: 20
            implicitWidth: 80

            // Repaint whenever the series or stroke color changes.
            Connections {
                target: root
                function onSeriesChanged() { chart.requestPaint() }
                function onStrokeColorChanged() { chart.requestPaint() }
            }

            onPaint: {
                const ctx = getContext("2d")
                ctx.reset()
                const s = root.series
                if (!s || s.length < 2) return

                // Auto-fit vertical range with a floor/ceiling from the
                // hints, so a mostly-flat line still has a sensible scale.
                let lo = root.minHint, hi = root.maxHint
                let sMin = s[0], sMax = s[0]
                for (let i = 1; i < s.length; ++i) {
                    if (s[i] < sMin) sMin = s[i]
                    if (s[i] > sMax) sMax = s[i]
                }
                if (hi < 0) {
                    // Pure auto-fit with a touch of padding so the stroke
                    // doesn't hit the canvas edges.
                    const pad = Math.max(1, (sMax - sMin) * 0.1)
                    lo = sMin - pad
                    hi = sMax + pad
                } else {
                    lo = Math.min(lo, sMin)
                    hi = Math.max(hi, sMax)
                }
                if (hi - lo < 0.001) hi = lo + 1  // avoid div0

                const w = width, h = height
                const xStep = s.length > 1 ? w / (s.length - 1) : w

                // A soft fill under the line so empty cards still look like
                // charts, then the stroke itself.
                ctx.beginPath()
                for (let i = 0; i < s.length; ++i) {
                    const x = i * xStep
                    const y = h - ((s[i] - lo) / (hi - lo)) * h
                    if (i === 0) ctx.moveTo(x, y)
                    else ctx.lineTo(x, y)
                }
                ctx.lineTo(w, h)
                ctx.lineTo(0, h)
                ctx.closePath()
                ctx.fillStyle = Qt.rgba(root.strokeColor.r, root.strokeColor.g, root.strokeColor.b, 0.12)
                ctx.fill()

                ctx.beginPath()
                for (let i = 0; i < s.length; ++i) {
                    const x = i * xStep
                    const y = h - ((s[i] - lo) / (hi - lo)) * h
                    if (i === 0) ctx.moveTo(x, y)
                    else ctx.lineTo(x, y)
                }
                ctx.lineWidth = 1.5
                ctx.strokeStyle = root.strokeColor
                ctx.stroke()
            }
        }

        Label {
            id: currentLabel
            text: {
                const s = root.series
                if (!s || s.length === 0) return "—"
                const v = s[s.length - 1]
                return (Math.round(v * 10) / 10) + root.unit
            }
            font.pixelSize: 11
            font.family: "monospace"
            color: Qt.rgba(1, 1, 1, 0.75)
            Layout.preferredWidth: 46
            horizontalAlignment: Text.AlignRight
        }
    }
}
