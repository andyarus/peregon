pragma ComponentBehavior: Bound
import QtQuick

Rectangle {
    id: window
    required property int session
    width: 1280
    height: 720
    color: "#0d1824"

    component Label: Text {
        color: "#ecf4fa"
        font.pixelSize: 20
        font.weight: Font.Medium
    }

    Item {
        id: panel
        scale: Math.max(1, Math.min(window.width / 1280, window.height / 720))
        transformOrigin: Item.TopLeft
        width: window.width / scale
        height: window.height / scale

        Row {
            x: 48
            y: 30
            spacing: 18
            Item {
                width: 36
                height: 36
                Repeater {
                    model: 3
                    Rectangle {
                        required property int index
                        x: 4 + index * 12
                        y: 6
                        width: 7
                        height: 24
                        rotation: 24
                        color: "#65deca"
                    }
                }
            }
            Label { text: "ПЕРЕГОН"; font.pixelSize: 26; font.letterSpacing: 3; font.bold: true }
            Label { text: "Учебный стенд"; color: "#a9bdce"; anchors.verticalCenter: parent.verticalCenter }
        }

        Label {
            objectName: "session"
            anchors.right: parent.right
            anchors.rightMargin: 48
            y: 34
            text: "Сеанс " + window.session
        }

        Rectangle { x: 48; y: 96; width: parent.width - 96; height: 1; color: "#324657" }

        Item {
            id: dial
            width: Math.min(panel.width * 0.42, panel.height - 176)
            height: width
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.horizontalCenterOffset: -panel.width * 0.254
            y: 96 + (panel.height - 96 - height) / 2

            Repeater {
                model: 41
                Item {
                    id: tick
                    required property int index
                    readonly property bool major: index % 5 === 0
                    anchors.fill: dial
                    rotation: -130 + index * 6.5
                    Rectangle {
                        anchors.horizontalCenter: parent.horizontalCenter
                        width: tick.major ? 4 : 2
                        height: tick.major ? 22 : 11
                        color: tick.major ? "#c5d5e1" : "#536b80"
                    }
                    Label {
                        visible: tick.major
                        y: 44
                        anchors.horizontalCenter: parent.horizontalCenter
                        rotation: -tick.rotation
                        text: tick.index * 4
                        color: "#a9bdce"
                    }
                }
            }

            Label {
                objectName: "speed"
                anchors.centerIn: parent
                anchors.verticalCenterOffset: -24
                text: "—"
                font.pixelSize: 112
            }
            Label {
                anchors.centerIn: parent
                anchors.verticalCenterOffset: 52
                text: "км/ч"
                color: "#a9bdce"
                font.pixelSize: 26
            }
            Label {
                anchors.centerIn: parent
                anchors.verticalCenterOffset: dial.height * 0.36
                text: "Лимит   —   км/ч"
            }
        }

        Column {
            x: parent.width / 2
            width: parent.width / 2 - 48
            anchors.verticalCenter: dial.verticalCenter
            spacing: 24
            Row {
                spacing: 14
                Rectangle {
                    anchors.verticalCenter: parent.verticalCenter
                    width: 16
                    height: 16
                    radius: 8
                    color: "transparent"
                    border.color: "#f3c36a"
                    border.width: 3
                }
                Label {
                    objectName: "status"
                    text: "Ожидание данных"
                    color: "#f3c36a"
                    font.pixelSize: 32
                }
            }
            Grid {
                id: readings
                width: parent.width
                columns: 2
                spacing: 12
                Repeater {
                    model: ["Усилие", "Давление, кПа", "Напряжение, В",
                            "До станции, м", "Двери", "Возраст, мс"]
                    Rectangle {
                        id: card
                        required property string modelData
                        width: (readings.width - readings.spacing) / 2
                        height: 122
                        radius: 8
                        color: "#192a3a"
                        Label { x: 20; y: 17; text: card.modelData; color: "#b1c5d7" }
                        Label { x: 20; y: 55; text: "—"; font.pixelSize: 34 }
                    }
                }
            }
        }
    }
}
