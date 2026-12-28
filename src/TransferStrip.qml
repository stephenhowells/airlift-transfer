import QtQuick
import QtQuick.Controls

// One line at the foot of the window while there is something to say about
// transfers: what is moving, how fast, what is left, and what failed. P or
// a click opens it upward into the full list, which takes the keyboard
// until P or Escape puts it away. It is never a modal progress dialog.
Item {
    id: strip

    readonly property int ui: Math.round(theme.textSize * 1.17)
    readonly property var engine: backend.transfers
    readonly property var summary: engine.summary
    // A batch just finished: said for a few seconds, then the strip goes.
    property string recent
    property bool recentFailed: false
    property bool open: false
    readonly property bool hasNews: strip.engine.count > 0 || strip.recent !== ""
    readonly property int lineHeight: Math.round(strip.ui * 2.3)
    readonly property alias list: list
    signal menuRequested(int row, var at)
    signal detailsRequested(string message, string detail)
    signal closed()

    // The bytes and seconds as the panes write them.
    function bytes(size) {
        void translator.language
        if (size < 1000)
            return qsTr("%1 B").arg(Math.round(size).toLocaleString(Qt.locale(), "f", 0))
        const units = [qsTr("%1 KB"), qsTr("%1 MB"), qsTr("%1 GB"), qsTr("%1 TB")]
        let value = size / 1000
        let unit = 0
        while (value >= 1000 && unit < units.length - 1) {
            value /= 1000
            ++unit
        }
        return units[unit].arg(value.toLocaleString(Qt.locale(), "f", unit > 0 && value < 10 ? 1 : 0))
    }
    function speed(perSecond) { return qsTr("%1/s").arg(strip.bytes(perSecond)) }
    function timeLeft(seconds) {
        void translator.language
        if (seconds < 60)
            return qsTr("%Ln s left", "", Math.max(1, Math.round(seconds)))
        if (seconds < 3600)
            return qsTr("%Ln min left", "", Math.round(seconds / 60))
        return qsTr("%Ln h left", "", Math.round(seconds / 3600))
    }
    function percent(fraction) { return qsTr("%1%").arg(Math.floor(fraction * 100)) }
    // A row's state in words (TransferEngine::State).
    function stateText(state, progress, rowSpeed, found, error) {
        void translator.language
        switch (state) {
        case 0: return qsTr("Waiting")
        case 1: return progress < 0 ? qsTr("Starting…")
                                    : rowSpeed > 1024 ? strip.percent(progress) + "  ·  " + strip.speed(rowSpeed) : strip.percent(progress)
        case 2: return qsTr("Already there")
        case 3: return qsTr("Paused")
        case 4: return qsTr("Trying again soon")
        case 5: return error
        case 8: return qsTr("Counting… %Ln found", "", found)
        }
        return ""
    }

    function show() {
        if (strip.engine.count === 0)
            return
        strip.open = true
        list.currentIndex = Math.max(0, Math.min(list.currentIndex, list.count - 1))
        list.forceActiveFocus()
    }
    function hide() {
        if (!strip.open)
            return
        strip.open = false
        strip.closed()
    }
    function toggle() { strip.open ? strip.hide() : strip.show() }
    // The answer to a key in the open list; true when it was one.
    function act(key, modifiers) {
        const row = list.currentIndex
        const state = row >= 0 && list.currentItem ? list.currentItem.phase : -1
        const shift = (modifiers & Qt.ShiftModifier) !== 0
        if (key === Qt.Key_J || key === Qt.Key_Down) {
            if (shift && row >= 0 && row < list.count - 1) {
                strip.engine.move(row, 1)
                list.currentIndex = row + 1
            } else if (!shift) {
                list.incrementCurrentIndex()
            }
        } else if (key === Qt.Key_K || key === Qt.Key_Up) {
            if (shift && row > 0) {
                strip.engine.move(row, -1)
                list.currentIndex = row - 1
            } else if (!shift) {
                list.decrementCurrentIndex()
            }
        } else if (key === Qt.Key_Space) {
            if (state === 3 || state === 5)
                strip.engine.resume(row)
            else
                strip.engine.pause(row)
        } else if (key === Qt.Key_Delete || key === Qt.Key_X) {
            strip.engine.cancel(row)
        } else if (key === Qt.Key_R) {
            strip.engine.retry(row)
        } else if ((key === Qt.Key_Return || key === Qt.Key_Enter) && state === 5) {
            strip.detailsRequested(list.currentItem.error, list.currentItem.errorDetail)
        } else if (key === Qt.Key_Menu && list.currentItem) {
            strip.menuRequested(row, list.currentItem)
        } else if (key === Qt.Key_P || key === Qt.Key_Escape) {
            strip.hide()
        } else {
            return false
        }
        return true
    }

    implicitHeight: strip.hasNews || strip.open ? strip.lineHeight : 0
    height: implicitHeight
    clip: false
    Behavior on height { NumberAnimation { duration: 150; easing.type: Easing.OutCubic } }

    Connections {
        target: strip.engine
        function onBatchFinished(text, failures) {
            strip.recent = text
            strip.recentFailed = failures
            recentTimer.restart()
        }
        function onCountChanged() { if (strip.engine.count === 0) strip.hide() }
    }
    Timer { id: recentTimer; interval: 4000; onTriggered: strip.recent = "" }

    // The line itself.
    Rectangle {
        id: line
        objectName: "transferLine"
        anchors.fill: parent
        visible: strip.height > 0
        // The line reads as its text; pressing it opens the list, as P does.
        Accessible.role: Accessible.Button
        Accessible.name: lineText.text
        Accessible.onPressAction: strip.toggle()
        color: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.03)
        Rectangle {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            height: 1
            color: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.07)
        }

        Label {
            id: lineText
            objectName: "transferText"
            anchors.left: parent.left
            anchors.leftMargin: Math.round(strip.ui * 1.25)
            anchors.right: lineFigures.left
            anchors.rightMargin: Math.round(strip.ui * 1.2)
            anchors.verticalCenter: parent.verticalCenter
            horizontalAlignment: Text.AlignLeft
            textFormat: Text.PlainText
            elide: Text.ElideMiddle
            font.pixelSize: Math.round(strip.ui * 0.9)
            readonly property bool failing: strip.summary.running === 0 && strip.summary.failed > 0 && strip.summary.waiting === 0
            color: (strip.recent !== "" && strip.recentFailed) || (strip.recent === "" && failing)
                   ? theme.legible(theme.colors.red, theme.background) : theme.foreground
            text: {
                void translator.language
                const s = strip.summary
                if (s.name !== undefined) {
                    const what = s.files > 1 ? qsTr("%Ln files", "", s.files) : s.name
                    return s.to !== undefined ? what + "  →  " + s.to : what
                }
                if (s.counting)
                    return qsTr("Counting what to send…")
                // "Press P" only while the list is closed: P opens it.
                if (strip.recent !== "")
                    return strip.recentFailed && !strip.open ? strip.recent + " " + qsTr("Press P to see why.") : strip.recent
                if (s.failed > 0 && s.waiting === 0)
                    return strip.open ? qsTr("%Ln transfers failed.", "", s.failed)
                                      : qsTr("%Ln transfers failed. Press P to see why.", "", s.failed)
                if (s.paused > 0 && s.waiting === 0)
                    return strip.open ? qsTr("%Ln transfers paused.", "", s.paused)
                                      : qsTr("%Ln transfers paused. Press P to carry on.", "", s.paused)
                if (s.asking > 0 && s.asking === s.waiting)
                    return qsTr("Waiting for your answer.")
                if (s.waiting > 0)
                    return qsTr("Connecting…")
                return ""
            }
        }

        // Figures in tabular numerals, so they don't jump as they change.
        Row {
            id: lineFigures
            anchors.right: parent.right
            anchors.rightMargin: Math.round(strip.ui * 1.25)
            anchors.verticalCenter: parent.verticalCenter
            spacing: Math.round(strip.ui * 1.6)
            Repeater {
                model: {
                    void translator.language
                    const s = strip.summary
                    const figures = []
                    if (s.name !== undefined && s.progress >= 0)
                        figures.push(strip.percent(s.progress))
                    if (s.running > 0 && s.speed > 1024)
                        figures.push(strip.speed(s.speed))
                    if (s.running > 0 && s.eta >= 0)
                        figures.push(strip.timeLeft(s.eta))
                    else if (s.counting)
                        figures.push(qsTr("still counting"))
                    if (s.name !== undefined || s.counting) {
                        if (s.waiting > 0)
                            figures.push(qsTr("%Ln waiting", "", s.waiting))
                        if (s.failed > 0)
                            figures.push(qsTr("%Ln failed", "", s.failed))
                    }
                    return figures
                }
                delegate: Label {
                    required property string modelData
                    text: modelData
                    font.pixelSize: Math.round(strip.ui * 0.9)
                    font.features: { "tnum": 1 }
                    color: theme.quiet(0.62, theme.background)
                }
            }
        }

        HoverHandler { cursorShape: Qt.PointingHandCursor }
        TapHandler { onTapped: strip.toggle() }
    }

    // The full list, opened upward over the panes.
    Rectangle {
        id: panel
        objectName: "transferPanel"
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.top
        readonly property int wanted: Math.min(list.contentHeight + Math.round(strip.ui * 1.2), Math.round(strip.parent ? strip.parent.height * 0.5 : 300))
        height: strip.open ? wanted : 0
        visible: height > 0
        clip: true
        color: theme.background
        Behavior on height { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
        Rectangle {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            height: 1
            color: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.1)
        }

        ListView {
            id: list
            objectName: "transferList"
            anchors.fill: parent
            anchors.topMargin: Math.round(strip.ui * 0.6)
            anchors.bottomMargin: Math.round(strip.ui * 0.6)
            leftMargin: 10
            rightMargin: 10
            clip: true
            model: strip.engine
            boundsBehavior: Flickable.StopAtBounds
            highlightFollowsCurrentItem: false
            // J and K move the keyboard past the edge: the list follows.
            onCurrentIndexChanged: if (currentIndex >= 0) positionViewAtIndex(currentIndex, ListView.Contain)
            ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
            Keys.onPressed: (event) => { event.accepted = strip.act(event.key, event.modifiers) }

            delegate: Item {
                id: row
                required property int index
                required property string name
                required property string detail
                required property int phase
                required property real progress
                required property real speed
                required property string error
                required property string errorDetail
                required property string note
                required property bool folder
                required property int found
                readonly property bool current: row.index === list.currentIndex
                readonly property bool failed: row.phase === 5
                readonly property color surface: row.current && list.activeFocus ? theme.selection : theme.background
                width: ListView.view.width - 20
                height: Math.round(strip.ui * 2.2)
                Accessible.role: Accessible.ListItem
                Accessible.name: row.name + ", " + rowState.text
                Accessible.selected: row.current

                Rectangle {
                    anchors.fill: parent
                    radius: theme.corner
                    color: row.current && list.activeFocus ? theme.selection
                         : rowHover.hovered ? Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.045)
                         : Qt.rgba(theme.selection.r, theme.selection.g, theme.selection.b, 0)
                    Behavior on color { ColorAnimation { duration: 70 } }
                }
                // The same fill as an arriving row in a pane.
                Rectangle {
                    anchors.left: parent.left
                    anchors.top: parent.top
                    anchors.bottom: parent.bottom
                    radius: theme.corner
                    width: Math.max(0, Math.min(1, row.progress)) * parent.width
                    visible: row.phase === 1 && row.progress > 0
                    color: Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, 0.13)
                    Behavior on width { NumberAnimation { duration: 110; easing.type: Easing.OutCubic } }
                }
                LineIcon {
                    id: rowIcon
                    anchors.left: parent.left
                    anchors.leftMargin: 14
                    anchors.verticalCenter: parent.verticalCenter
                    width: Math.round(strip.ui * 1.05)
                    height: width
                    name: row.folder ? "folder" : "file"
                    color: theme.quiet(0.55, row.surface, 3)
                }
                Label {
                    id: rowName
                    anchors.left: rowIcon.right
                    anchors.leftMargin: Math.round(strip.ui * 0.65)
                    anchors.verticalCenter: parent.verticalCenter
                    width: Math.min(implicitWidth, parent.width * 0.45)
                    horizontalAlignment: Text.AlignLeft
                    textFormat: Text.PlainText
                    elide: Text.ElideMiddle
                    text: row.name
                    color: theme.foreground
                }
                Label {
                    anchors.left: rowName.right
                    anchors.leftMargin: Math.round(strip.ui * 0.6)
                    anchors.right: rowState.left
                    anchors.rightMargin: Math.round(strip.ui * 1)
                    anchors.baseline: rowName.baseline
                    horizontalAlignment: Text.AlignLeft
                    textFormat: Text.PlainText
                    elide: Text.ElideRight
                    text: "→  " + row.detail + (row.note !== "" ? "  ·  " + row.note : "")
                    font.pixelSize: Math.round(strip.ui * 0.9)
                    color: theme.quiet(0.55, row.surface)
                }
                Label {
                    id: rowState
                    objectName: "transferState"
                    anchors.right: parent.right
                    anchors.rightMargin: 14
                    anchors.baseline: rowName.baseline
                    width: Math.min(implicitWidth, parent.width * 0.4)
                    horizontalAlignment: Text.AlignRight
                    textFormat: Text.PlainText
                    elide: Text.ElideRight
                    text: strip.stateText(row.phase, row.progress, row.speed, row.found, row.error)
                    font.pixelSize: Math.round(strip.ui * 0.9)
                    font.features: { "tnum": 1 }
                    color: row.failed ? theme.legible(theme.colors.red, row.surface) : theme.quiet(0.62, row.surface)
                }
                HoverHandler { id: rowHover }
                TapHandler {
                    acceptedButtons: Qt.LeftButton
                    onTapped: { list.currentIndex = row.index; list.forceActiveFocus() }
                    onDoubleTapped: if (row.failed) strip.detailsRequested(row.error, row.errorDetail)
                }
                TapHandler {
                    acceptedButtons: Qt.RightButton
                    onTapped: { list.currentIndex = row.index; strip.menuRequested(row.index, row) }
                }
            }
        }
    }
}
