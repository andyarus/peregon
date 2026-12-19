pragma ComponentBehavior: Bound
import QtQuick

Rectangle {
    id: window
    required property var snapshot
    property bool dayTheme: false
    property bool diagnostics: false
    readonly property bool effectiveLive: snapshot.live

    function current(value) {
        return effectiveLive ? value : "—"
    }

    readonly property color pageColor: dayTheme ? "#edf3f7" : "#0d1824"
    readonly property color cardColor: dayTheme ? "#ffffff" : "#192a3a"
    readonly property color textColor: dayTheme ? "#172838" : "#ecf4fa"
    readonly property color mutedColor: dayTheme ? "#526879" : "#a9bdce"
    readonly property color lineColor: dayTheme ? "#c8d5de" : "#324657"
    readonly property color accentColor: dayTheme ? "#087f73" : "#65deca"
    readonly property color warningColor: dayTheme ? "#9b5900" : "#f3c36a"
    readonly property int margin: Math.max(24, Math.round(width * 0.03))

    width: 1280
    height: 720
    color: pageColor

    component Label: Text {
        color: window.textColor
        font.pixelSize: 18
        font.weight: Font.Medium
        textFormat: Text.PlainText
    }

    component ActionButton: Rectangle {
        id: action
        required property string label
        signal activated
        width: 144
        height: 42
        radius: 7
        color: mouse.pressed ? window.lineColor : window.cardColor
        border.color: window.lineColor
        Label { anchors.centerIn: parent; text: action.label; font.pixelSize: 16 }
        MouseArea { id: mouse; anchors.fill: parent; onClicked: action.activated() }
    }

    component MetricCard: Rectangle {
        id: metric
        required property string key
        required property string title
        required property string value
        required property string unit
        radius: 8
        color: window.cardColor
        border.color: window.lineColor
        Label { x: 16; y: 13; text: metric.title; color: window.mutedColor; font.pixelSize: 16 }
        Label {
            objectName: metric.key
            x: 16
            y: 45
            width: parent.width - 32
            text: metric.value + (metric.unit.length ? "  " + metric.unit : "")
            font.pixelSize: 25
            wrapMode: Text.Wrap
        }
    }

    component AlarmChip: Rectangle {
        id: alarm
        required property string key
        required property bool active
        required property bool confirmed
        required property string title
        height: 44
        radius: 7
        color: active ? (window.dayTheme ? "#fff2d9" : "#4a3921") : window.cardColor
        border.color: active ? window.warningColor : window.lineColor
        Label {
            objectName: alarm.key
            anchors.fill: parent
            anchors.margins: 10
            text: (alarm.active ? "!  " : "✓  ") + alarm.title
                  + (alarm.active && !alarm.confirmed ? " · не подтверждено" : "")
            color: alarm.active ? window.warningColor : window.mutedColor
            font.pixelSize: 16
            verticalAlignment: Text.AlignVCenter
        }
    }

    Row {
        id: brand
        x: window.margin
        y: 20
        spacing: 16
        Label { text: "ПЕРЕГОН"; font.pixelSize: 25; font.letterSpacing: 3; font.bold: true }
        Label {
            text: "Учебный стенд"
            color: window.mutedColor
            anchors.verticalCenter: parent.verticalCenter
        }
    }

    Row {
        anchors.right: parent.right
        anchors.rightMargin: window.margin
        y: 15
        spacing: 10
        ActionButton {
            objectName: "screenButton"
            label: window.diagnostics ? "Движение" : "Диагностика"
            onActivated: window.diagnostics = !window.diagnostics
        }
        ActionButton {
            objectName: "themeButton"
            label: window.dayTheme ? "Ночная тема" : "Дневная тема"
            onActivated: window.dayTheme = !window.dayTheme
        }
    }

    Rectangle {
        x: window.margin
        y: 75
        width: parent.width - window.margin * 2
        height: 1
        color: window.lineColor
    }

    Item {
        id: instruments
        x: window.margin
        y: 90
        width: parent.width - window.margin * 2
        height: Math.min(340, parent.height * 0.40)

        Rectangle {
            id: speedCard
            width: Math.max(280, instruments.width * 0.29)
            height: parent.height
            radius: 10
            color: window.cardColor
            border.color: window.lineColor

            Row {
                x: 18
                y: 14
                spacing: 10
                Rectangle {
                    anchors.verticalCenter: parent.verticalCenter
                    width: 14
                    height: 14
                    radius: 7
                    color: window.effectiveLive ? window.accentColor : "transparent"
                    border.color: window.effectiveLive ? window.accentColor : window.warningColor
                    border.width: 2
                }
                Label {
                    objectName: "status"
                    text: window.snapshot.connection
                    color: window.effectiveLive ? window.accentColor : window.warningColor
                    font.pixelSize: 20
                }
            }
            Label {
                objectName: "speed"
                anchors.horizontalCenter: parent.horizontalCenter
                y: 47
                text: window.current(window.snapshot.speed)
                font.pixelSize: 78
            }
            Label {
                anchors.horizontalCenter: parent.horizontalCenter
                y: 138
                text: "км/ч"
                color: window.mutedColor
            }
            Label {
                anchors.horizontalCenter: parent.horizontalCenter
                y: 170
                objectName: "limit"
                text: "Лимит  " + window.current(window.snapshot.limit) + "  км/ч"
            }
            Label {
                objectName: "session"
                x: 18
                y: parent.height - 68
                text: "Сеанс " + window.snapshot.session
                color: window.mutedColor
                font.pixelSize: 16
            }
            Label {
                x: 18
                y: parent.height - 40
                text: "Возраст " + window.snapshot.age + " мс"
                color: window.mutedColor
                font.pixelSize: 16
            }
        }

        Grid {
            id: metrics
            x: speedCard.width + 14
            width: parent.width - x
            height: parent.height
            columns: 3
            spacing: 10
            MetricCard { key: "effort"; width: (metrics.width - 20) / 3; height: (metrics.height - 10) / 2; title: "Усилие"; value: window.current(window.snapshot.effort); unit: "" }
            MetricCard { key: "pressure"; width: (metrics.width - 20) / 3; height: (metrics.height - 10) / 2; title: "Давление"; value: window.current(window.snapshot.pressure); unit: "кПа" }
            MetricCard { key: "voltage"; width: (metrics.width - 20) / 3; height: (metrics.height - 10) / 2; title: "Напряжение"; value: window.current(window.snapshot.voltage); unit: "В" }
            MetricCard { key: "distance"; width: (metrics.width - 20) / 3; height: (metrics.height - 10) / 2; title: "До станции"; value: window.current(window.snapshot.distance); unit: "м" }
            MetricCard { key: "doors"; width: (metrics.width - 20) / 3; height: (metrics.height - 10) / 2; title: "Двери"; value: window.current(window.snapshot.doors); unit: "" }
            MetricCard { key: "frame"; width: (metrics.width - 20) / 3; height: (metrics.height - 10) / 2; title: "Последний кадр"; value: window.snapshot.frame === undefined || window.snapshot.frame === null ? "—" : String(window.snapshot.frame); unit: "" }
        }
    }

    Item {
        id: lower
        x: window.margin
        y: instruments.y + instruments.height + 12
        width: parent.width - window.margin * 2
        height: parent.height - y - 18

        Row {
            id: commonAlarms
            width: parent.width
            spacing: 12
            AlarmChip { key: "speedAlarm"; width: (parent.width - 12) / 2; active: window.snapshot.speedAlarm; confirmed: window.effectiveLive && window.snapshot.speedConfirmed; title: "Превышение скорости" }
            AlarmChip { key: "doorsAlarm"; width: (parent.width - 12) / 2; active: window.snapshot.doorsAlarm; confirmed: window.effectiveLive && window.snapshot.doorsConfirmed; title: "Двери открыты в движении" }
        }
        Label {
            id: sourceStatus
            objectName: "sourceStatus"
            y: 49
            width: parent.width
            height: implicitHeight
            text: window.snapshot.udpOpen
                  ? "UDP 127.0.0.1:" + window.snapshot.udpPort
                    + (window.snapshot.inputFault ? "  ·  ! Сбой операций входа" : "")
                  : "Ошибка приёма · UDP 127.0.0.1:" + window.snapshot.udpPort
                    + " · " + window.snapshot.udpError
            color: window.snapshot.udpOpen && !window.snapshot.inputFault ? window.mutedColor : window.warningColor
            font.pixelSize: 15
            wrapMode: Text.WrapAnywhere
        }

        Item {
            x: 0
            y: sourceStatus.y + sourceStatus.height + 5
            width: parent.width
            height: parent.height - y
            visible: !window.diagnostics
            Rectangle {
                anchors.fill: parent
                radius: 8
                color: window.cardColor
                border.color: window.lineColor
                Label { x: 16; y: 12; text: "Последние события"; color: window.mutedColor; font.pixelSize: 16 }
                Row {
                    x: 16
                    y: 42
                    width: parent.width - 32
                    spacing: 18
                    Repeater {
                        model: window.snapshot.events
                        Label {
                            required property var modelData
                            width: (parent.width - 54) / 4
                            required property int index
                            objectName: "summaryEvent" + index
                            text: "#" + modelData.sequence + "\n" + modelData.title + "\nкадр " + modelData.frame
                            font.pixelSize: 14
                            wrapMode: Text.Wrap
                        }
                    }
                    Label {
                        visible: window.snapshot.events.length === 0
                        text: "Событий текущего запуска пока нет"
                        color: window.mutedColor
                        font.pixelSize: 15
                    }
                }
            }
        }

        Item {
            x: 0
            y: sourceStatus.y + sourceStatus.height + 5
            width: parent.width
            height: parent.height - y
            visible: window.diagnostics
            Label {
                objectName: "diagnosticsTitle"
                text: "Текущий запуск · ревизия " + window.snapshot.revision
                font.pixelSize: 19
            }
            Label {
                anchors.right: parent.right
                objectName: "accepted"
                text: "Принято кадров: " + window.snapshot.accepted
                font.pixelSize: 17
            }
            Row {
                y: 28
                width: parent.width
                spacing: 10
                Repeater {
                    model: window.snapshot.events
                    Label {
                        required property var modelData
                        required property int index
                        objectName: "diagnosticEvent" + index
                        wrapMode: Text.Wrap
                        width: (parent.width - 30) / 4
                        text: "#" + modelData.sequence + " " + modelData.title
                        color: window.mutedColor
                        font.pixelSize: 14
                    }
                }
                Label {
                    visible: window.snapshot.events.length === 0
                    text: "Текущий журнал пуст"
                    color: window.mutedColor
                    font.pixelSize: 14
                }
            }
            Row {
                id: services
                y: window.snapshot.events.length === 0 ? 49 : 72
                width: parent.width
                spacing: 8
                Repeater {
                    model: [
                        ["UDP", window.snapshot.udpOpen
                            ? "Работает" : "Ошибка привязки"],
                        ["Вход", !window.snapshot.udpOpen ? "Отключён" : window.snapshot.inputFault
                            ? "Сбой операций" : "Работает"],
                        ["HTTP", window.snapshot.httpStatus],
                        ["SQLite", window.snapshot.sqliteStatus],
                        ["Несохранено", window.snapshot.unsaved]
                    ]
                    Rectangle {
                        required property var modelData
                        width: (services.width - services.spacing * 4) / 5
                        height: 46
                        radius: 5
                        color: window.cardColor
                        border.color: window.lineColor
                        Label {
                            anchors.fill: parent
                            anchors.margins: 3
                            objectName: "service" + parent.modelData[0]
                            text: parent.modelData[0] + ": " + parent.modelData[1]
                            color: window.mutedColor
                            font.pixelSize: 14
                            verticalAlignment: Text.AlignVCenter
                            wrapMode: Text.Wrap
                        }
                    }
                }
            }
            Grid {
                id: counters
                objectName: "counters"
                y: services.y + services.height + 4
                width: parent.width
                columns: 6
                rowSpacing: 5
                columnSpacing: 12
                Repeater {
                    model: [
                        ["Длина", window.snapshot.length], ["Сигнатура", window.snapshot.signature],
                        ["Версия", window.snapshot.version], ["Флаги", window.snapshot.flags],
                        ["CRC", window.snapshot.crc], ["Диапазон", window.snapshot.range],
                        ["Сеанс", window.snapshot.sessionRejected], ["Дубликаты", window.snapshot.duplicate],
                        ["Старые", window.snapshot.old], ["Сбои входа", window.snapshot.inputFailures],
                        ["После паузы", window.snapshot.discardedPause], ["После ошибки", window.snapshot.discardedError]
                    ]
                    Rectangle {
                        required property var modelData
                        width: (counters.width - counters.columnSpacing * 5) / 6
                        height: 40
                        radius: 6
                        color: window.cardColor
                        border.color: window.lineColor
                        Label { x: 8; y: 3; text: parent.modelData[0]; color: window.mutedColor; font.pixelSize: 14 }
                        Label { anchors.right: parent.right; anchors.rightMargin: 8; objectName: "counter" + parent.modelData[0]; y: 20; text: parent.modelData[1]; font.pixelSize: 15 }
                    }
                }
            }
        }
    }
}
