import QtQuick

// A tiny animated version of the app icon: a GPU card whose two fans spin
// at a rate that tracks utilization, so the live card shows what the row's
// numbers say too. 0% crawls, 100% sprints.
Item {
    id: root
    property real utilization: 0        // 0..100
    property color bodyColor: "#1C2129"
    property color pcbColor: "#0B3B2E"
    property color bracketColor: "#C8CED6"
    property real angle: 0

    implicitWidth: 64
    implicitHeight: 42

    // Spin: ~0.3°/frame idle, ~5°/frame at 100%. One timer feeds both fans.
    Timer {
        interval: 33
        running: root.visible
        repeat: true
        onTriggered: root.angle = (root.angle + 0.3 + root.utilization * 0.047) % 360
    }

    // PCB
    Rectangle {
        anchors.fill: parent
        anchors.leftMargin: 5
        color: root.pcbColor
        radius: 2
    }

    // Bracket with three DP slots
    Rectangle {
        x: 0; y: 2
        width: 4
        height: root.height - 4
        color: root.bracketColor
        radius: 1
        Repeater {
            model: 3
            delegate: Rectangle {
                required property int index
                x: 1
                y: 4 + index * 7
                width: 2
                height: 4
                color: root.bodyColor
                radius: 0.5
            }
        }
    }

    // Cooler shroud
    Rectangle {
        x: 7; y: 3
        width: root.width - 9
        height: root.height - 6
        color: root.bodyColor
        radius: 3
        border.color: Qt.lighter(root.bodyColor, 1.5)
        border.width: 0.6
    }

    component Fan : Item {
        id: fan
        width: 20
        height: 20

        Rectangle {
            anchors.fill: parent
            radius: width / 2
            color: Qt.darker(root.bodyColor, 1.3)
            border.color: Qt.lighter(root.bodyColor, 1.6)
            border.width: 0.6
        }

        Image {
            anchors.centerIn: parent
            width: 18
            height: 18
            source: "qrc:/fan.svg"
            sourceSize.width: 36
            sourceSize.height: 36
            smooth: true
            rotation: root.angle
            transformOrigin: Item.Center
        }

        Rectangle { // hub
            anchors.centerIn: parent
            width: 4; height: 4
            radius: 2
            color: root.bracketColor
        }
    }

    Fan { x: 9;               y: (root.height - 20) / 2 }
    Fan { x: root.width - 24; y: (root.height - 20) / 2 }
}
