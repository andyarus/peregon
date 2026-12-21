pragma ComponentBehavior: Bound
import QtQuick

Rectangle {
    id: window
    required property var snapshot
    signal historyAction(string action)
    property bool dayTheme: false
    property bool diagnostics: false
    readonly property bool effectiveLive: snapshot.live
    readonly property bool shuttingDown: !!snapshot.shuttingDown
    readonly property var history: snapshot.history && snapshot.history.available !== undefined
                                   ? snapshot.history : null

    property var currentRows: []
    property var historyRows: []
    property bool historyOpen: false
    property string historyGeneration: ""
    property string historyPage: ""
    readonly property var rows: historyOpen ? historyRows : currentRows
    property var selection: null
    property bool trackTransfers: false
    property var presented: null
    // Keep the immutable rows and geometry belonging to the visible pixels.
    // Publishing a later snapshot does not change this hit test.
    function framePresented() {
        const area = diagnostics ? listGesture : overviewGesture
        const origin = area.mapToItem(window, 0, 0)
        presented = { rows: diagnostics ? rows : currentRows, offset: offset, generation: viewGeneration,
                      enabled: area.visible, left: origin.x, top: origin.y,
                      width: area.width, height: area.height }
    }
    property bool journalOpen: true
    property int viewGeneration: 0
    property real offset: 0
    readonly property int rowHeight: 52
    readonly property int selectedIndex: findKey(rows, selection ? selection.key : "")
    readonly property real lastOffset: Math.max(0, rows.length * rowHeight - journal.height)
    readonly property bool outside: selection !== null && selectedIndex < 0
    onDiagnosticsChanged: viewGeneration++
    onJournalOpenChanged: {
        viewGeneration++
        if (!journalOpen && historyOpen) {
            switchSource(false)
        } else if (!journalOpen) {
            closeCard()
            offset = 0
        }
    }
    function switchSource(useHistory) {
        if (historyOpen === useHistory) return
        viewGeneration++
        closeCard()
        offset = 0
        historyOpen = useHistory
        historyGeneration = ""
        historyPage = ""
        historyRows = []
        if (!snapshot.shuttingDown) historyAction(useHistory ? "open" : "close")
    }
    function updateHistory(state) {
        if (!historyOpen || !state || !state.open) return
        // A hidden page can change while a press is in progress on the overview.
        if (diagnostics && (historyGeneration !== state.generation || historyPage !== state.page))
            viewGeneration++
        historyGeneration = state.generation
        if (historyPage === state.page) return
        // The controller advances page only when it replaces the displayed copy.
        historyPage = state.page
        historyRows = Array.from(state.rows, row => Object.assign({}, row))
        offset = 0
    }
    function findKey(collection, key) {
        if (key.length) {
            for (let i = 0; i < collection.length; ++i)
                if (collection[i].key === key) return i
        }
        return -1
    }
    function limitScroll(value) {
        return Math.max(0, Math.min(lastOffset, value))
    }
    function updateJournal(incoming) {
        if (currentRows.length === incoming.length &&
            (!incoming.length || currentRows[0].key === incoming[0].key)) return
        const updated = Array.from(incoming, row => Object.assign({}, row))
        if (historyOpen) {
            currentRows = updated
            return
        }
        const first = Math.floor(offset / rowHeight)
        const last = Math.min(rows.length, Math.ceil((offset + journal.height) / rowHeight))
        let next = 0
        if (selection || offset > 0) {
            const chosen = selectedIndex
            let i = (chosen >= first && chosen < last) ? chosen : first
            let position = i < last ? findKey(incoming, rows[i].key) : -1
            if (position < 0) {
                for (i = first; i < last; ++i) {
                    position = findKey(incoming, rows[i].key)
                    if (position >= 0) break
                }
            }
            if (position >= 0) next = offset + (position - i) * rowHeight
        }
        currentRows = updated
        offset = limitScroll(next)
    }
    onSnapshotChanged: {
        if (!snapshot || currentRows === undefined) return
        if (snapshot.shuttingDown) {
            journalOpen = false
            return
        }
        if (snapshot.events) updateJournal(snapshot.events)
        updateHistory(snapshot.history)
    }
    Component.onCompleted: {
        updateJournal(snapshot.events)
        historyOpen = !!(history && history.open && journalOpen && !shuttingDown)
        updateHistory(history)
    }
    function closeCard() {
        selection = null
        cardText.scrollY = 0
    }
    function selectRow(row, overview) {
        if (!row || shuttingDown) return
        if (!trackTransfers && findKey(overview ? currentRows : rows, row.key) < 0) return
        if (overview && historyOpen) switchSource(false)
        journalOpen = true
        selection = Object.assign({}, row)
        cardText.scrollY = 0
        if (overview) {
            diagnostics = true
            offset = limitScroll(findKey(currentRows, row.key) * rowHeight)
        }
    }

    component ScrollPane: Item {
        id: pane
        default property alias contents: sheet.data
        property real scrollY: 0
        required property real extent
        readonly property real maxY: Math.max(0, extent - height)
        function moveTo(y) { scrollY = Math.max(0, Math.min(maxY, y)) }
        readonly property real displayedY: Math.min(maxY, scrollY)
        clip: true
        Item { id: sheet; y: -pane.displayedY; width: pane.width - 10; height: pane.extent }
        Rectangle {
            visible: pane.maxY > 0
            width: 4; radius: 2; color: window.mutedColor
            x: parent.width - width
            height: Math.max(10, pane.height * pane.height / Math.max(1, pane.extent))
            y: (pane.height - height) * pane.displayedY / Math.max(1, pane.maxY)
        }
        MouseArea {
            anchors.fill: parent
            property real y0
            property real at
            onPressed: mouse => { y0 = mouse.y; at = pane.displayedY }
            onPositionChanged: mouse => { if (pressed && pane.maxY > 0) pane.moveTo(at + y0 - mouse.y) }
            onWheel: wheel => {
                // A wheel step must not skip a line in a two-line error pane.
                const step = Math.min(40, Math.max(1, pane.height - 18))
                if (pane.maxY > 0) pane.moveTo(pane.displayedY - (wheel.pixelDelta.y || wheel.angleDelta.y * step / 120))
            }
        }
    }

    component RowGesture: MouseArea {
        id: gesture
        required property bool overview
        property string pressedKey: ""
        property int generation
        property real startY
        property real lastY
        property bool dragged
        function at(x, y) {
            let source = overview ? window.currentRows : window.rows
            let top = window.offset
            let w = width
            let h = height
            if (window.trackTransfers) {
                const frame = window.presented
                if (!frame || !frame.enabled || frame.generation !== window.viewGeneration)
                    return null
                const point = mapToItem(window, x, y)
                x = point.x - frame.left
                y = point.y - frame.top
                w = frame.width
                h = frame.height
                source = frame.rows
                top = frame.offset
            }
            if (x < 0 || y < 0 || x >= w || y >= h) return null
            if (overview) {
                const pitch = (w + 18) / 4
                if (x % pitch >= pitch - 18) return null
                return source[Math.floor(x / pitch)] || null
            }
            if ((top + y) % window.rowHeight >= window.rowHeight - 2) return null
            return source[Math.floor((top + y) / window.rowHeight)] || null
        }
        onPressed: mouse => {
            const row = at(mouse.x, mouse.y)
            pressedKey = row ? row.key : ""
            generation = window.viewGeneration
            // The journal itself can move when the layout changes mid-press.
            startY = mapToItem(window, mouse.x, mouse.y).y
            lastY = startY
            dragged = false
        }
        onCanceled: pressedKey = ""
        onPositionChanged: mouse => {
            if (!pressed || overview || generation !== window.viewGeneration) return
            const pointerY = mapToItem(window, mouse.x, mouse.y).y
            if (!dragged && Math.abs(startY - pointerY) <= 4) return
            // Only a scroll by this gesture cancels a same-key release.
            const next = window.limitScroll(window.offset + (lastY - pointerY))
            if (next !== window.offset) {
                dragged = true
                window.offset = next
            }
            lastY = pointerY
        }
        onReleased: mouse => {
            const row = at(mouse.x, mouse.y)
            if (!dragged && generation === window.viewGeneration && row && row.key === pressedKey)
                window.selectRow(row, overview)
            pressedKey = ""
        }
        onWheel: wheel => {
            if (!overview)
                window.offset = window.limitScroll(window.offset - (wheel.pixelDelta.y || wheel.angleDelta.y / 3))
        }
    }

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
        opacity: enabled ? 1 : 0.65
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

    component QualityGroup: Rectangle {
        id: group
        required property string heading
        required property var entries
        property bool saturated: false
        color: window.cardColor
        border.color: window.lineColor
        radius: 7
        readonly property bool spacious: height > 320 && width > 340
        readonly property real pitch: (height - 16) / (entries.length + 2)
        Label {
            x: 12; y: 8
            text: group.heading
            font.pixelSize: group.spacious ? 20 : 16
            font.bold: true
        }
        Repeater {
            model: group.entries.length
            Item {
                id: entry
                required property int index
                readonly property var field: group.entries[index]
                readonly property bool summary: index === group.entries.length - 1
                x: 12; y: 8 + (index + 1) * group.pitch
                width: group.width - 24
                height: group.pitch
                Rectangle {
                    visible: group.spacious
                    y: -14
                    width: parent.width; height: 1
                    color: window.lineColor
                }
                Label {
                    text: entry.field[3] && entry.field[2].length > 9 ? entry.field[3] : entry.field[1]
                    color: window.mutedColor
                    font.pixelSize: group.spacious ? 18 : 14
                }
                Label {
                    objectName: "quality" + entry.field[0]
                    anchors.right: parent.right
                    y: entry.summary ? Math.min(38, group.pitch) : 0
                    text: entry.field[2]
                    color: entry.summary ? window.accentColor : window.textColor
                    font.pixelSize: entry.summary ? (group.spacious ? 24 : 16) : (group.spacious ? 18 : 14)
                    font.bold: entry.summary && text.length < 16
                }
            }
        }
        Label {
            objectName: "qualitySaturated"
            visible: group.saturated
            anchors.right: parent.right
            anchors.rightMargin: 12
            y: 8 + group.entries.length * group.pitch
            text: "Насыщение"
            font.pixelSize: 14
            color: window.warningColor
        }
    }

    component AlarmChip: Rectangle {
        id: alarm
        required property string key
        required property bool active
        required property bool confirmed
        required property string title
        height: commonAlarms.compact ? 21 : 44
        radius: commonAlarms.compact ? 4 : 7
        color: active ? (window.dayTheme ? "#fff2d9" : "#4a3921") : window.cardColor
        border.color: active ? window.warningColor : window.lineColor
        Label {
            objectName: alarm.key
            anchors.fill: parent
            anchors.leftMargin: 10
            anchors.rightMargin: 10
            text: (alarm.active ? "!  " : "✓  ") + alarm.title
                  + (alarm.active && !alarm.confirmed ? " · Данные устарели" : "")
            color: alarm.active ? window.warningColor : window.mutedColor
            font.pixelSize: commonAlarms.compact ? 14 : 16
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
        id: settings
        visible: !window.shuttingDown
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

    Column {
        visible: window.shuttingDown
        anchors.centerIn: parent
        spacing: 18
        Label {
            objectName: "shutdownStatus"
            text: window.snapshot.shutdownDone ? "Запись журнала завершена" : "Завершение записи журнала…"
            font.pixelSize: 26
        }
        Label {
            objectName: "shutdownUnsaved"
            text: "Несохранённых событий: " + window.snapshot.unsaved
            color: Number(window.snapshot.unsaved) > 0 ? window.warningColor : window.mutedColor
        }
        Label {
            objectName: "shutdownClose"
            visible: !!window.snapshot.shutdownDone && Number(window.snapshot.unsaved) > 0
            text: "Чтобы выйти, ещё раз нажмите × в заголовке окна."
        }
    }

    Item {
        id: instruments
        visible: !window.shuttingDown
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
                objectName: "age"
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
        visible: !window.shuttingDown
        x: window.margin
        y: instruments.y + instruments.height + 12
        width: parent.width - window.margin * 2
        height: parent.height - y - 18

        Item {
            id: commonAlarms
            readonly property bool compact: window.width < 1100
            width: parent.width
            height: 44
            AlarmChip {
                id: doorsChip
                key: "doorsAlarm"
                width: commonAlarms.compact ? parent.width : (parent.width - 12) / 2
                active: window.snapshot.doorsAlarm
                confirmed: window.effectiveLive && window.snapshot.doorsConfirmed
                title: "Двери открыты в движении"
            }
            AlarmChip {
                key: "speedAlarm"
                x: commonAlarms.compact ? 0 : doorsChip.width + 12
                y: commonAlarms.compact ? doorsChip.height + 2 : 0
                width: doorsChip.width
                active: window.snapshot.speedAlarm
                confirmed: window.effectiveLive && window.snapshot.speedConfirmed
                title: "Превышение скорости"
            }
        }
        Label {
            id: serviceWarning
            objectName: "storageWarning"
            x: sourcePane.width + 12
            y: sourcePane.y
            width: Math.max(0, parent.width - x)
            visible: text.length > 0
            text: [window.snapshot.storageWarning || "", window.snapshot.httpFailed
                   ? "Ошибка HTTP" : ""].filter(value => value.length > 0).join(" · ")
            color: window.warningColor
            font.pixelSize: 15
            wrapMode: Text.Wrap
        }
        ScrollPane {
            id: sourcePane
            y: commonAlarms.height + 5
            width: serviceWarning.visible ? Math.floor(parent.width * 0.36) : parent.width
            extent: sourceStatus.height
            height: window.history ? Math.min(36, extent) : extent
            Label {
                id: sourceStatus
                objectName: "sourceStatus"
                width: parent.width
                text: window.snapshot.udpOpen
                      ? "UDP 127.0.0.1:" + window.snapshot.udpPort
                        + (window.snapshot.inputFault ? "  ·  ! Сбой операций входа" : "")
                      : "Ошибка приёма · UDP 127.0.0.1:" + window.snapshot.udpPort
                        + " · " + window.snapshot.udpError
                color: window.snapshot.udpOpen && !window.snapshot.inputFault ? window.mutedColor : window.warningColor
                font.pixelSize: 15
                wrapMode: Text.WrapAnywhere
            }
        }

        readonly property real detailsTop: sourcePane.y
            + Math.max(sourcePane.height, serviceWarning.visible ? serviceWarning.height : 0) + 5
        Item {
            x: 0
            y: lower.detailsTop
            width: parent.width
            height: parent.height - y
            visible: !window.diagnostics
            Rectangle {
                anchors.fill: parent
                radius: 8
                color: window.cardColor
                border.color: window.lineColor
                Label { x: 16; y: 12; text: "Последние события"; color: window.mutedColor; font.pixelSize: 16 }
                Item {
                    id: overviewList
                    x: 16; y: 42
                    width: parent.width - 32
                    height: parent.height - y - 10
                    Repeater {
                        model: Math.min(4, window.currentRows.length)
                        Rectangle {
                            id: tile
                            required property int index
                            readonly property var row: window.currentRows[index] || null
                            x: index * (width + 18)
                            width: (overviewList.width - 54) / 4
                            height: overviewList.height
                            radius: 5
                            color: !window.historyOpen && window.selection && row && row.key === window.selection.key
                                   ? window.lineColor : window.pageColor
                            Label {
                                objectName: "summaryEvent" + tile.index
                                x: 10; y: 8; width: parent.width - 20
                                text: tile.row ? "#" + tile.row.sequence + "\n" + tile.row.title
                                                 + "\nкадр " + tile.row.frame : ""
                                font.pixelSize: 15
                                wrapMode: Text.Wrap
                            }
                        }
                    }
                    Label {
                        visible: !window.currentRows.length
                        text: "Событий текущего запуска пока нет"
                        color: window.mutedColor
                        font.pixelSize: 15
                    }
                    RowGesture { id: overviewGesture; anchors.fill: parent; overview: true; objectName: "overviewGesture" }
                }
            }
        }
        Item {
            id: details
            y: lower.detailsTop
            width: parent.width
            height: parent.height - y
            visible: window.diagnostics
            Label {
                objectName: "diagnosticsTitle"
                text: (window.historyOpen ? "История" : "Текущий запуск")
                      + " · ревизия " + window.snapshot.revision
                font.pixelSize: window.history ? 15 : 17
            }
            Label {
                x: Math.round(parent.width * (window.history ? 0.36 : 0.44))
                objectName: "accepted"
                text: "Принято кадров: " + window.snapshot.accepted
                font.pixelSize: window.history ? 14 : 16
            }
            ActionButton {
                id: sourceButton
                objectName: "historySource"
                visible: !!window.history && window.journalOpen
                enabled: !!window.history && window.history.available
                anchors.right: journalButton.left
                anchors.rightMargin: 8
                width: 184; height: 32
                label: window.historyOpen ? "Текущий запуск" : enabled ? "История" : "История недоступна"
                onActivated: window.switchSource(!window.historyOpen)
            }
            ActionButton {
                id: journalButton
                objectName: "toggleJournal"
                anchors.right: parent.right
                width: 180; height: 32
                label: window.journalOpen ? "Качество связи" : "Открыть журнал"
                onActivated: window.journalOpen = !window.journalOpen
            }
            Label {
                objectName: "latest"
                y: 24
                text: "Последнее событие запуска · " + (window.currentRows.length
                      ? "#" + window.currentRows[0].sequence + " " + window.currentRows[0].title : "—")
                font.pixelSize: 14
                color: window.accentColor
            }
            ActionButton {
                objectName: "historyRefresh"
                visible: window.historyOpen
                anchors.right: sourceButton.right
                y: 38; width: sourceButton.width; height: 32
                label: "Обновить"
                onActivated: {
                    window.viewGeneration++
                    window.historyAction("refresh")
                }
            }
            ActionButton {
                objectName: "historyNext"
                visible: window.historyOpen
                enabled: window.historyOpen && window.history && window.history.canNext
                anchors.right: journalButton.right
                y: 38; width: journalButton.width; height: 32
                label: "Далее"
                onActivated: window.historyAction("next")
            }
            ScrollPane {
                id: historyMessage
                visible: window.historyOpen
                y: 42
                width: sourceButton.x - 8
                height: 34
                extent: historyStatus.height
                Label {
                    id: historyStatus
                    objectName: "historyStatus"
                    width: parent.width
                    font.pixelSize: 14
                    wrapMode: Text.Wrap
                    color: window.history && window.history.error ? window.warningColor : window.mutedColor
                    text: {
                        const state = window.history
                        if (!window.historyOpen || !state) return ""
                        const wait = state.loading || !state.open ? "Чтение истории…" : ""
                        if (state.error) return (wait ? wait + "  " : "") + "Ошибка чтения истории: " + state.error
                        if (wait) return wait
                        return state.end ? "Конец истории" : "На странице: " + window.rows.length
                    }
                    onTextChanged: historyMessage.scrollY = 0
                }
            }
            Rectangle {
                id: services
                y: window.historyOpen ? 76 : 49
                width: Math.floor(details.width * 0.265)
                height: details.height - y
                color: window.cardColor
                border.color: window.lineColor
                radius: 7
                Column {
                    id: serviceLabels
                    x: 9; y: 6; width: parent.width - 18
                    Repeater {
                        model: [
                            ["UDP", window.snapshot.udpOpen ? "Работает" : "Ошибка привязки"],
                            ["Вход", !window.snapshot.udpOpen ? "Отключён" : window.snapshot.inputFault
                                ? "Сбой операций" : "Работает"]
                        ]
                        Label {
                            required property var modelData
                            objectName: "service" + modelData[0]
                            text: modelData[0] + ": " + modelData[1]
                            color: window.mutedColor
                            font.pixelSize: 14
                        }
                    }
                    ScrollPane {
                        width: parent.width
                        extent: httpLabel.height
                        height: Math.min(34, extent)
                        Label {
                            id: httpLabel
                            objectName: "serviceHTTP"
                            width: parent.width
                            text: "HTTP: " + window.snapshot.httpStatus
                            color: window.snapshot.httpFailed ? window.warningColor : window.mutedColor
                            font.pixelSize: 14
                            wrapMode: Text.Wrap
                        }
                    }
                    ScrollPane {
                        id: sqliteDetails
                        width: parent.width
                        extent: sqliteLabel.height
                        height: Math.min(34, extent)
                        Label {
                            id: sqliteLabel
                            objectName: "serviceSQLite"
                            width: parent.width
                            text: "SQLite: " + window.snapshot.sqliteStatus
                            color: window.snapshot.storageWarning ? window.warningColor : window.mutedColor
                            font.pixelSize: 14
                            wrapMode: Text.Wrap
                            onTextChanged: sqliteDetails.scrollY = 0
                        }
                    }
                    Label {
                        objectName: "serviceНесохранено"
                        text: "Несохранено: " + window.snapshot.unsaved
                        color: Number(window.snapshot.unsaved) > 0 ? window.warningColor : window.mutedColor
                        font.pixelSize: 14
                    }
                }
                ScrollPane {
                    id: counts
                    objectName: "counters"
                    x: 9; y: serviceLabels.y + serviceLabels.height + 5
                    width: parent.width - 18
                    height: Math.max(1, parent.height - y - 5)
                    extent: 12 * 24
                    Repeater {
                        model: [
                            ["Длина", window.snapshot.length], ["Сигнатура", window.snapshot.signature],
                            ["Версия", window.snapshot.version], ["Флаги", window.snapshot.flags],
                            ["CRC", window.snapshot.crc], ["Диапазон", window.snapshot.range],
                            ["Сеанс", window.snapshot.sessionRejected], ["Дубликаты", window.snapshot.duplicate],
                            ["Старые", window.snapshot.old], ["Сбои входа", window.snapshot.inputFailures],
                            ["После паузы", window.snapshot.discardedPause], ["После ошибки", window.snapshot.discardedError]
                        ]
                        Item {
                            id: stat
                            required property int index
                            required property var modelData
                            width: parent.width
                            y: index * 24
                            height: 24
                            Label { text: stat.modelData[0]; font.pixelSize: 14 }
                            Label {
                                objectName: "counter" + stat.modelData[0]
                                anchors.right: parent.right
                                text: stat.modelData[1]
                                font.pixelSize: 14
                            }
                        }
                    }
                }
            }
            Loader {
                active: window.diagnostics && !window.journalOpen && !window.shuttingDown
                x: journal.x; y: services.y
                width: details.width - x
                height: services.height
                sourceComponent: Item {
                    id: qualityPanel
                    objectName: "qualityPanel"
                    readonly property var dataSet: window.snapshot.quality
                    Rectangle {
                        id: chart
                        width: Math.floor(qualityPanel.width * 0.32)
                        height: parent.height
                        color: window.cardColor
                        border.color: window.lineColor
                        radius: 7
                        readonly property var samples: Array.from(qualityPanel.dataSet.recent)
                        readonly property real maximum: Math.max(0, ...samples)
                        Label {
                            x: 12; y: 8
                            text: "Интервалы, мс"
                            font.bold: true
                            font.pixelSize: 16
                        }
                        Label {
                            objectName: "qualityWindow"
                            anchors.right: parent.right
                            anchors.rightMargin: 12
                            y: 9
                            text: chart.samples.length + " / 32"
                            color: window.accentColor
                            font.pixelSize: 14
                        }
                        Label {
                            objectName: "qualityEmpty"
                            anchors.centerIn: parent
                            visible: !chart.samples.length
                            text: "Пока нет интервалов"
                            color: window.mutedColor
                            font.pixelSize: 14
                        }
                        Label {
                            x: 12; y: 34
                            visible: chart.samples.length > 0
                            text: "Пик  " + chart.maximum + " мс"
                            color: window.mutedColor
                            font.pixelSize: 14
                        }
                        Item {
                            id: plot
                            visible: chart.samples.length > 0
                            x: 12; y: 58
                            width: chart.width - 24
                            height: chart.height - y - 35
                            readonly property real pitch: width / 32
                            Repeater {
                                model: 3
                                Rectangle {
                                    required property int index
                                    y: index * plot.height / 2
                                    width: plot.width; height: 1
                                    color: window.lineColor
                                }
                            }
                            Repeater {
                                model: chart.samples.length
                                Rectangle {
                                    required property int index
                                    objectName: "qualityBar" + index
                                    readonly property string sample: chart.samples[index] ?? "0"
                                    x: (32 - chart.samples.length + index) * plot.pitch
                                    width: plot.pitch - 2
                                    anchors.bottom: parent.bottom
                                    height: 3 + (plot.height - 3) * Number(sample) / Math.max(1, chart.maximum)
                                    color: index === chart.samples.length - 1 ? window.textColor : window.accentColor
                                }
                            }
                            Label {
                                anchors.top: parent.bottom
                                anchors.topMargin: 6
                                text: "Раньше"
                                color: window.mutedColor
                                font.pixelSize: 14
                            }
                            Label {
                                anchors.top: parent.bottom
                                anchors.topMargin: 6
                                anchors.right: parent.right
                                text: "Последний"
                                font.pixelSize: 14
                            }
                        }
                    }
                    QualityGroup {
                        id: totals
                        x: chart.width + 10
                        width: Math.floor(qualityPanel.width * 0.32)
                        height: parent.height
                        heading: "За весь запуск"
                        saturated: qualityPanel.dataSet.saturated
                        entries: [
                            ["Intervals", "Интервалов", qualityPanel.dataSet.intervals],
                            ["Min", "Минимум, мс", qualityPanel.dataSet.min, "Мин., мс"],
                            ["Max", "Максимум, мс", qualityPanel.dataSet.max, "Макс., мс"],
                            ["Last", "Последний, мс", qualityPanel.dataSet.last, "Посл., мс"],
                            ["Gaps", saturated ? "Пропуски" : "Пропуски номеров", qualityPanel.dataSet.gaps]
                        ]
                    }
                    QualityGroup {
                        x: totals.x + totals.width + 10
                        width: parent.width - x
                        height: parent.height
                        heading: "Обрывы связи"
                        entries: [
                            ["Outages", "Обрывов", qualityPanel.dataSet.outages],
                            ["Recoveries", "Восстановлений", qualityPanel.dataSet.recoveries],
                            ["LostFrame", "До обрыва, №", qualityPanel.dataSet.lostFrame],
                            ["RestoredFrame", "Возврат, №", qualityPanel.dataSet.restoredFrame],
                            ["LastOutage", "Завершённый обрыв, мс", qualityPanel.dataSet.lastOutage]
                        ]
                    }
                }
            }
            Item {
                id: journal
                objectName: "journal"
                visible: window.journalOpen
                clip: true
                x: services.width + 10; y: services.y
                width: window.selection ? Math.round(details.width * 0.265) : details.width - x
                height: services.height
                onHeightChanged: window.offset = window.limitScroll(window.offset)
                Label {
                    x: 10; y: 8
                    visible: window.rows.length === 0 && (!window.historyOpen
                             || (window.history && window.history.end && !window.history.error))
                    text: window.historyOpen ? "История пуста" : "Текущий журнал пуст"
                    color: window.mutedColor
                    font.pixelSize: 15
                }
                Repeater {
                    model: Math.min(window.rows.length, Math.max(0, Math.ceil(journal.height / window.rowHeight) + 1))
                    Rectangle {
                        id: slot
                        required property int index
                        readonly property int itemIndex: index + Math.floor(window.offset / window.rowHeight)
                        readonly property var entry: window.rows[itemIndex] || null
                        readonly property bool selected: !!(entry && window.selection && entry.key === window.selection.key)
                        objectName: "row" + index
                        visible: entry !== null
                        width: journal.width - 7
                        height: window.rowHeight - 2
                        y: itemIndex * window.rowHeight - window.offset
                        radius: 5
                        color: selected ? window.lineColor : window.cardColor
                        border.color: selected ? window.accentColor : window.lineColor
                        Label {
                            objectName: "diagnosticEvent" + slot.index
                            x: 8; y: 5
                            width: parent.width - 16
                            text: slot.entry ? "#" + slot.entry.sequence + " " + slot.entry.title : ""
                            font.pixelSize: 14
                            wrapMode: Text.Wrap
                        }
                    }
                }
                Rectangle {
                    visible: window.lastOffset > 0
                    width: 4; radius: 2; color: window.mutedColor
                    x: parent.width - width
                    height: Math.max(10, journal.height * journal.height / Math.max(1, window.rows.length * window.rowHeight))
                    y: (journal.height - height) * window.offset / Math.max(1, window.lastOffset)
                }
                RowGesture { id: listGesture; anchors.fill: parent; anchors.rightMargin: 7; overview: false; objectName: "listGesture" }
            }
            Rectangle {
                id: card
                objectName: "card"
                visible: !!window.selection && window.journalOpen
                x: journal.x + journal.width + 10; y: services.y
                width: Math.max(1, parent.width - x)
                height: services.height
                radius: 8
                color: window.cardColor
                border.color: window.lineColor
                ActionButton {
                    objectName: "closeCard"
                    width: 32; height: 30
                    anchors.right: parent.right
                    anchors.rightMargin: 6
                    y: 5; label: "×"
                    onActivated: window.closeCard()
                }
                Column {
                    id: heading
                    x: 10; y: 7; width: parent.width - 20
                    Label {
                        objectName: "cardTitle"
                        width: parent.width - 34
                        text: window.selection ? window.selection.title : ""
                        color: window.accentColor
                        font.pixelSize: 16
                        wrapMode: Text.Wrap
                    }
                    Label {
                        objectName: "cardOrigin"
                        width: parent.width - 34
                        wrapMode: Text.Wrap
                        text: !window.selection ? "" : window.historyOpen
                              ? "История · На момент события · Копия при чтении"
                              : "Текущий запуск · На момент события"
                        font.pixelSize: 14
                    }
                    Label {
                        objectName: "cardKey"
                        width: parent.width
                        text: window.selection ? window.selection.key : ""
                        wrapMode: Text.WrapAnywhere
                        color: window.mutedColor
                        font.pixelSize: 14
                    }
                    Label {
                        objectName: "outside"
                        visible: window.outside
                        text: !window.outside ? "" : window.historyOpen ? "Вне страницы" : "Вне текущего журнала"
                        color: window.warningColor
                        font.pixelSize: 14
                    }
                }
                ScrollPane {
                    id: cardText
                    objectName: "cardScroll"
                    x: 10; y: heading.y + heading.height + 6
                    width: parent.width - 20
                    height: Math.max(1, parent.height - y - 6)
                    extent: copy.height
                    Label {
                        id: copy
                        objectName: "cardBody"
                        width: parent.width
                        readonly property var eventCopy: window.selection
                        text: eventCopy ? "Сеанс " + eventCopy.session + " · кадр " + eventCopy.frame
                              + "\nUTC " + eventCopy.utc + "\n" + eventCopy.facts
                              + "\n\n" + eventCopy.reason + "\n\nПроверка стенда. " + eventCopy.check : ""
                        lineHeight: 1.18
                        wrapMode: Text.Wrap
                        font.pixelSize: 14
                    }
                }
            }
        }
    }
}
