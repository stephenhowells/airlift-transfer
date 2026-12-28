import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// One file pane: the folder's name, its path a step at a time, its items
// (folders first), and a line at the foot. The filter (/) and a typed path
// (Ctrl+L) take the place of the name while they are open.
Item {
    id: view

    required property var pane
    property int side: 0
    property bool focused: false
    signal activated()
    signal fileOpened(string name)
    // `at`: the row, when the keyboard asked; otherwise at the pointer.
    signal rowMenuRequested(var at)
    signal showDetails(string message, string detail)
    signal sortRequested(int field)
    // A field closed: the window takes the keyboard back.
    signal fieldClosed()

    readonly property int ui: Math.round(theme.textSize * 1.17)
    readonly property color fg: theme.foreground
    readonly property color selection: theme.selection
    readonly property color muted: theme.quiet(0.5, theme.background)
    readonly property int rowHeight: Math.round(view.ui * 2.2)
    readonly property int iconSize: Math.round(view.ui * 1.15)
    // The columns, shared by the rows and their headings.
    readonly property int sizeWidth: Math.round(view.ui * 4.6)
    readonly property int dateWidth: Math.round(view.ui * 6.4)
    readonly property bool showDate: view.width >= view.ui * 21
    readonly property int nameIndent: 14 + view.iconSize + Math.round(view.ui * 0.65)

    property bool filtering: false
    property bool typingPath: false
    property int pathRequest: -1
    property string pathError
    property bool detailsShown: false
    // A server signing in, before it has said where its home is; said once
    // that takes long enough to notice.
    readonly property bool connecting: view.pane.remote && view.pane.path === "" && !view.pane.failed && view.pane.loading
    // Moves on when the window comes forward or the folder is listed, so
    // "Today" stays true without a timer ticking.
    property date now: new Date()

    function openFilter() {
        view.typingPath = false
        view.filtering = true
        filterField.text = view.pane.filter
        filterField.forceActiveFocus()
        filterField.selectAll()
    }

    function closeFilter(keep) {
        view.filtering = false
        if (!keep)
            view.pane.filter = ""
        // The window's content is a focus scope that would hand the keyboard
        // straight back to the field it last had, hidden or not.
        filterField.focus = false
        view.fieldClosed()
    }

    function openPath() {
        view.filtering = false
        view.typingPath = true
        view.pathError = ""
        pathField.text = view.pane.remote ? view.pane.path : backend.displayPath(view.pane.path)
        pathField.forceActiveFocus()
        pathField.selectAll()
    }

    function closePath() {
        view.typingPath = false
        view.pathError = ""
        pathField.focus = false
        view.fieldClosed()
    }

    // A folder from elsewhere (a second launch): shown here, as if typed.
    function goTo(path) {
        view.activated()
        view.pathRequest = backend.goToPath(view.side, path, true)
    }

    function answered(request, error) {
        if (request !== view.pathRequest)
            return
        view.pathRequest = -1
        if (error !== "" && view.typingPath)
            view.pathError = error
        else if (error !== "")
            view.showDetails(error, "")
        else if (view.typingPath)
            view.closePath()
    }

    // The column headings show for a moment after the order changes.
    function revealHeader() {
        headings.revealed = true
        reveal.restart()
    }

    function shownName(name) {
        return backend.visibleName(name)
    }

    function pageRows() {
        return Math.max(1, Math.floor(list.height / view.rowHeight) - 1)
    }

    function currentRowItem() {
        return list.itemAtIndex(view.pane.currentIndex)
    }

    // "Today", "Yesterday", a weekday, then a date, as Paper shows times.
    function when(ms) {
        void translator.language
        if (ms <= 0)
            return ""
        const date = new Date(ms)
        const today = new Date(view.now.getFullYear(), view.now.getMonth(), view.now.getDate())
        if (date >= today)
            return qsTr("Today")
        const days = Math.ceil((today - date) / 86400000)
        if (days <= 1)
            return qsTr("Yesterday")
        if (days < 7)
            return date.toLocaleDateString(Qt.locale(), "dddd")
        return date.toLocaleDateString(Qt.locale(), date.getFullYear() === view.now.getFullYear() ? "d MMM" : "d MMM yyyy")
    }

    // Decimal units, as GNOME Files shows them: 12 KB, 4.2 MB.
    function bytes(size) {
        void translator.language
        if (size < 1000)
            return qsTr("%1 B").arg(size.toLocaleString(Qt.locale(), "f", 0))
        const units = [qsTr("%1 KB"), qsTr("%1 MB"), qsTr("%1 GB"), qsTr("%1 TB")]
        let value = size / 1000
        let unit = 0
        while (value >= 1000 && unit < units.length - 1) {
            value /= 1000
            ++unit
        }
        return units[unit].arg(value.toLocaleString(Qt.locale(), "f", unit > 0 && value < 10 ? 1 : 0))
    }

    Connections {
        target: view.pane
        function onCurrentChanged() {
            if (view.pane.currentIndex >= 0)
                list.positionViewAtIndex(view.pane.currentIndex, ListView.Contain)
        }
        function onLocationChanged() {
            view.now = new Date()
            view.detailsShown = false
            if (view.filtering)
                view.closeFilter(false)
            list.positionViewAtBeginning()
        }
    }

    // A click anywhere in the pane gives it the keyboard.
    TapHandler {
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        onTapped: view.activated()
    }

    ColumnLayout {
        id: header
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.leftMargin: 26
        anchors.rightMargin: 26
        anchors.topMargin: Math.round(view.ui * 1.3)
        spacing: 2

        Label {
            objectName: "paneTitle"
            Layout.fillWidth: true
            Layout.preferredHeight: filterField.implicitHeight
            visible: !view.filtering && !view.typingPath
            verticalAlignment: Text.AlignBottom
            textFormat: Text.PlainText
            text: view.pane.title
            horizontalAlignment: Text.AlignLeft
            elide: Text.ElideMiddle
            font.pixelSize: Math.round(view.ui * 1.7)
            font.weight: Font.DemiBold
            // The pane without the keyboard steps back a little.
            color: view.focused ? view.fg : theme.quiet(0.72, theme.background)
            Behavior on color { ColorAnimation { duration: 120 } }
        }

        Field {
            id: filterField
            objectName: "filterField"
            Layout.fillWidth: true
            visible: view.filtering
            label: qsTr("Filter this folder")
            onTextEdited: view.pane.filter = text
            onAccepted: view.closeFilter(true)
            Keys.onEscapePressed: view.closeFilter(false)
            Keys.onDownPressed: view.closeFilter(true)
        }

        Field {
            id: pathField
            objectName: "pathField"
            Layout.fillWidth: true
            visible: view.typingPath
            label: qsTr("Go to folder")
            onTextEdited: view.pathError = ""
            onAccepted: view.pathRequest = backend.goToPath(view.side, text)
            Keys.onEscapePressed: view.closePath()
        }

        // The path, each step clickable. A long one shows its end, where the
        // folder is, and an ellipsis where it was cut.
        Item {
            id: crumbsBox
            Layout.fillWidth: true
            Layout.preferredHeight: crumbs.implicitHeight
            clip: true
            visible: view.pathError === ""
            readonly property bool cut: crumbs.implicitWidth > crumbsBox.width

            Row {
                id: crumbs
                objectName: "crumbs"
                // Mirrored with the pane, so the end stays in view either way.
                x: crumbsBox.cut ? (view.LayoutMirroring.enabled ? 0 : crumbsBox.width - crumbs.implicitWidth) : 0
                Repeater {
                    model: view.pane.crumbs
                    delegate: Row {
                        id: crumb
                        required property var modelData
                        required property int index
                        // Root is a "/" step already; "~" needs one after it. A
                        // server's path reads from its name, with room around
                        // each step: "web-01 / var / www".
                        Label {
                            visible: crumb.index > (!view.pane.remote && view.pane.crumbs[0].path === "/" ? 1 : 0)
                            text: view.pane.remote ? " / " : "/"
                            font.pixelSize: Math.round(view.ui * 0.86)
                            color: view.muted
                        }
                        Label {
                            text: crumb.modelData.name
                            textFormat: Text.PlainText
                            font.pixelSize: Math.round(view.ui * 0.86)
                            color: crumbHover.hovered ? view.fg : view.muted
                            Accessible.role: Accessible.Link
                            Accessible.name: crumb.modelData.name
                            Accessible.onPressAction: view.pane.open(crumb.modelData.path)
                            HoverHandler { id: crumbHover; cursorShape: Qt.PointingHandCursor }
                            TapHandler {
                                onTapped: {
                                    view.activated()
                                    view.pane.open(crumb.modelData.path)
                                }
                            }
                        }
                    }
                }
            }
            Rectangle {
                visible: crumbsBox.cut
                anchors.left: parent.left
                height: parent.height
                width: ellipsis.implicitWidth + Math.round(view.ui * 0.3)
                color: theme.background
                Label {
                    id: ellipsis
                    text: "…"
                    font.pixelSize: Math.round(view.ui * 0.86)
                    color: view.muted
                }
            }
        }

        Label {
            objectName: "pathError"
            Layout.fillWidth: true
            visible: view.pathError !== ""
            textFormat: Text.PlainText
            text: view.pathError
            wrapMode: Text.Wrap
            horizontalAlignment: Text.AlignLeft
            font.pixelSize: Math.round(view.ui * 0.86)
            color: theme.legible(theme.colors.red, theme.background)
        }
    }

    // Name, Size and Modified: out of sight until the pointer comes near or
    // the order changes, and a click there sorts.
    Item {
        id: headings
        objectName: "headings"
        property bool revealed: false
        readonly property bool wanted: headings.revealed || headingsHover.hovered
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: header.bottom
        anchors.topMargin: Math.round(view.ui * 0.5)
        anchors.leftMargin: 10
        anchors.rightMargin: 10
        height: Math.round(view.ui * 1.5)
        visible: list.count > 0
        HoverHandler { id: headingsHover }
        Timer { id: reveal; interval: 1600; onTriggered: headings.revealed = false }

        component Heading: Label {
            id: heading
            property int field
            readonly property bool sorted: backend.sortField === heading.field
            anchors.verticalCenter: parent.verticalCenter
            text: ""
            font.pixelSize: Math.round(view.ui * 0.78)
            font.weight: Font.DemiBold
            font.capitalization: Font.AllUppercase
            font.letterSpacing: 0.9
            opacity: headings.wanted ? 1 : 0
            Behavior on opacity { NumberAnimation { duration: 140; easing.type: Easing.OutCubic } }
            color: heading.sorted ? theme.quiet(0.75, theme.background) : view.muted
            Accessible.role: Accessible.Button
            Accessible.name: heading.text
            Accessible.checkable: true
            Accessible.checked: heading.sorted
            Accessible.onPressAction: view.sortRequested(heading.field)
            HoverHandler { cursorShape: Qt.PointingHandCursor }
            TapHandler { onTapped: view.sortRequested(heading.field) }
        }

        Heading {
            objectName: "nameHeading"
            field: 0
            anchors.left: parent.left
            anchors.leftMargin: view.nameIndent
            text: qsTr("Name") + (sorted ? (backend.sortDescending ? "  ↓" : "  ↑") : "")
        }
        Heading {
            field: 1
            anchors.right: parent.right
            anchors.rightMargin: 14 + (view.showDate ? view.dateWidth + Math.round(view.ui * 0.8) : 0)
            text: (sorted ? (backend.sortDescending ? "↓  " : "↑  ") : "") + qsTr("Size")
        }
        Heading {
            field: 2
            visible: view.showDate
            anchors.right: parent.right
            anchors.rightMargin: 14
            text: (sorted ? (backend.sortDescending ? "↓  " : "↑  ") : "") + qsTr("Modified")
        }
    }

    ListView {
        id: list
        objectName: "fileList"
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: headings.bottom
        anchors.bottom: footer.top
        leftMargin: 10
        rightMargin: 10
        clip: true
        model: view.pane.model
        currentIndex: view.pane.currentIndex
        boundsBehavior: Flickable.StopAtBounds
        highlightFollowsCurrentItem: false
        reuseItems: true
        cacheBuffer: Math.max(0, list.height)
        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

        // Labels say AlignLeft so mirroring puts them on the right in a
        // right-to-left language even when a name is in English.
        delegate: Item {
            id: row
            required property int index
            required property string name
            required property string displayName
            required property real size
            required property real modified
            required property bool folder
            required property string icon
            required property bool marked
            required property bool arriving
            required property real progress
            required property bool arrived

            readonly property bool current: row.index === view.pane.currentIndex
            readonly property bool anyMarked: view.pane.model.markedCount > 0
            // Marked rows, and the row the keyboard is on when nothing is
            // marked, are what an action applies to: they take the selection.
            // The pane without the keyboard keeps them at reduced strength.
            readonly property bool selected: row.marked || (row.current && !row.anyMarked)
            readonly property color surface: row.selected ? (view.focused ? view.selection : Qt.rgba(view.selection.r, view.selection.g, view.selection.b, 0.55))
                                                          : row.current && view.focused ? Qt.rgba(view.fg.r, view.fg.g, view.fg.b, 0.06)
                                                          : theme.background

            width: ListView.view.width - 20
            height: view.rowHeight
            // Read out as the row shows it: name, size or "Folder", date.
            Accessible.role: Accessible.ListItem
            Accessible.name: [row.displayName, row.folder ? qsTr("Folder") : view.bytes(row.size),
                              dateLabel.visible ? dateLabel.text : "", row.arriving ? qsTr("Arriving") : ""]
                             .filter((part) => part !== "").join(", ")
            Accessible.selected: row.selected

            Rectangle {
                anchors.fill: parent
                radius: theme.corner
                // Clear is a clear copy of the selection's colour: "transparent" is
                // clear black, and a fade from it to a light grey passes through a dark one.
                color: row.selected || (row.current && view.focused) ? row.surface
                     : hover.hovered ? Qt.rgba(view.fg.r, view.fg.g, view.fg.b, 0.045)
                     : Qt.rgba(view.selection.r, view.selection.g, view.selection.b, 0)
                Behavior on color { ColorAnimation { duration: 70 } }
            }

            // The signature moment: a row on its way fills from the leading
            // edge as bytes land, then the fill fades once it is checked.
            Rectangle {
                objectName: "arrivalFill"
                anchors.left: parent.left
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                radius: theme.corner
                width: (row.arrived ? 1 : Math.max(0, Math.min(1, row.progress))) * parent.width
                color: Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, 0.14)
                opacity: row.arriving ? 1 : 0
                Behavior on width { NumberAnimation { duration: 110; easing.type: Easing.OutCubic } }
                Behavior on opacity { NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
            }

            LineIcon {
                id: icon
                anchors.left: parent.left
                anchors.leftMargin: 14
                anchors.verticalCenter: parent.verticalCenter
                width: view.iconSize
                height: width
                name: row.icon
                // The accent marks where the keyboard is.
                color: row.current && view.focused ? theme.accent : theme.quiet(0.55, row.surface, 3)
            }

            Label {
                id: nameLabel
                anchors.left: parent.left
                anchors.leftMargin: view.nameIndent
                anchors.right: sizeLabel.left
                anchors.rightMargin: Math.round(view.ui * 0.8)
                anchors.verticalCenter: parent.verticalCenter
                horizontalAlignment: Text.AlignLeft
                textFormat: Text.PlainText
                // Laid out in the window's direction, not the name's: an Arabic
                // name in an English window keeps its extension at the end.
                text: (view.LayoutMirroring.enabled ? "\u200F" : "\u200E") + row.displayName
                // In the middle, so the extension stays in view.
                elide: Text.ElideMiddle
                // Quieter until it has landed and been checked, and still
                // legible on the fill.
                color: row.arriving ? theme.quiet(0.5, Qt.tint(row.surface, Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, 0.14)))
                                    : view.fg
                Behavior on color { ColorAnimation { duration: 180; easing.type: Easing.OutCubic } }
            }

            Label {
                id: sizeLabel
                anchors.right: dateLabel.visible ? dateLabel.left : parent.right
                anchors.rightMargin: dateLabel.visible ? Math.round(view.ui * 0.8) : 14
                anchors.baseline: nameLabel.baseline
                width: view.sizeWidth
                horizontalAlignment: Text.AlignRight
                text: row.folder ? "" : view.bytes(row.size)
                font.pixelSize: Math.round(view.ui * 0.9)
                font.features: { "tnum": 1 }
                color: theme.quiet(0.55, row.surface)
            }

            Label {
                id: dateLabel
                visible: view.showDate
                anchors.right: parent.right
                anchors.rightMargin: 14
                anchors.baseline: nameLabel.baseline
                width: view.dateWidth
                horizontalAlignment: Text.AlignRight
                elide: Text.ElideRight
                text: view.when(row.modified)
                font.pixelSize: Math.round(view.ui * 0.9)
                font.features: { "tnum": 1 }
                color: theme.quiet(0.55, row.surface)
            }

            // Local files drag out to other apps, and to the other pane, as
            // file:// addresses. A server's can't: out of scope (brief, 1).
            Drag.dragType: Drag.Automatic
            Drag.supportedActions: Qt.CopyAction
            DragHandler {
                objectName: "rowDrag"
                enabled: !view.pane.remote
                target: null
                onActiveChanged: {
                    if (!active)
                        return
                    view.activated()
                    // A marked row takes the marks with it; otherwise just itself.
                    if (!row.marked) {
                        view.pane.clearMarks()
                        view.pane.currentIndex = row.index
                    }
                    row.Drag.mimeData = { "text/uri-list": backend.dragUrls(view.side).join("\r\n") }
                    row.Drag.active = true
                }
            }

            HoverHandler { id: hover }
            TapHandler {
                acceptedButtons: Qt.LeftButton
                onTapped: (point) => {
                    view.activated()
                    if (point.modifiers & Qt.ControlModifier) {
                        view.pane.toggleMark(row.index)
                    } else if (point.modifiers & Qt.ShiftModifier) {
                        view.pane.markTo(row.index)
                    } else {
                        view.pane.clearMarks()
                        view.pane.currentIndex = row.index
                    }
                }
                onDoubleTapped: {
                    if (!view.pane.openRow(row.index))
                        view.fileOpened(row.name)
                }
            }
            TapHandler {
                acceptedButtons: Qt.RightButton
                onTapped: {
                    view.activated()
                    if (!row.marked) {
                        view.pane.clearMarks()
                        view.pane.currentIndex = row.index
                    }
                    view.rowMenuRequested(null)
                }
            }
        }
    }

    WheelScroll { flickable: list; notch: view.rowHeight * 3 }

    // Files dropped here from another app, or the other pane, are sent to
    // the folder shown; a quiet outline says where they will go.
    DropArea {
        id: drop
        objectName: "dropArea"
        anchors.fill: parent
        keys: ["text/uri-list"]
        onEntered: (drag) => { drag.accepted = drag.hasUrls && view.pane.path !== "" }
        onDropped: (drop) => {
            view.activated()
            backend.dropUrls(view.side, drop.urls)
            drop.accept(Qt.CopyAction)
        }
    }
    Rectangle {
        objectName: "dropOutline"
        anchors.fill: list
        anchors.leftMargin: 6
        anchors.rightMargin: 6
        radius: theme.corner
        color: Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, 0)
        border.width: 2
        border.color: theme.accent
        opacity: drop.containsDrag ? 1 : 0
        Behavior on opacity { NumberAnimation { duration: 120; easing.type: Easing.OutCubic } }
    }

    // The empty state is a sentence, never a blank pane, and a folder that
    // can't be shown says why and what to do.
    ColumnLayout {
        anchors.centerIn: list
        width: Math.min(list.width - 48, view.ui * 22)
        spacing: Math.round(view.ui * 0.6)
        visible: (list.count === 0 && view.pane.settled && !view.pane.model.busy) || view.connecting

        Label {
            objectName: "emptyText"
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            textFormat: Text.PlainText
            color: view.pane.failed ? theme.quiet(0.75, theme.background) : view.muted
            text: view.pane.failed ? view.pane.errorMessage
                : view.connecting ? qsTr("Connecting to %1…").arg(view.pane.sourceName)
                : view.pane.filter !== "" ? qsTr("Nothing here matches “%1”.").arg(view.pane.filter)
                : view.pane.model.hiddenCount > 0 ? qsTr("Only hidden items here. Press . to show them.")
                : qsTr("This folder is empty.")
        }
        Label {
            objectName: "showDetails"
            Layout.alignment: Qt.AlignHCenter
            visible: view.pane.failed && view.pane.errorDetail !== ""
            text: view.detailsShown ? qsTr("Hide details") : qsTr("Show details")
            font.pixelSize: Math.round(view.ui * 0.86)
            font.underline: true
            // Quiet, like the path: the accent is for focus and work in progress.
            color: detailsHover.hovered ? view.fg : view.muted
            Accessible.role: Accessible.Button
            Accessible.name: text
            Accessible.onPressAction: view.detailsShown = !view.detailsShown
            HoverHandler { id: detailsHover; cursorShape: Qt.PointingHandCursor }
            TapHandler { onTapped: view.detailsShown = !view.detailsShown }
        }
        Label {
            Layout.fillWidth: true
            visible: view.detailsShown && view.pane.failed
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.WrapAnywhere
            textFormat: Text.PlainText
            text: view.pane.errorDetail
            font.pixelSize: Math.round(view.ui * 0.82)
            color: view.muted
        }
        Label {
            Layout.alignment: Qt.AlignHCenter
            visible: view.detailsShown && view.pane.failed
            text: qsTr("Copy details")
            font.pixelSize: Math.round(view.ui * 0.86)
            font.underline: true
            color: copyHover.hovered ? view.fg : view.muted
            Accessible.role: Accessible.Button
            Accessible.name: text
            Accessible.onPressAction: backend.copyText(view.pane.errorMessage + "\n" + view.pane.errorDetail)
            HoverHandler { id: copyHover; cursorShape: Qt.PointingHandCursor }
            TapHandler { onTapped: backend.copyText(view.pane.errorMessage + "\n" + view.pane.errorDetail) }
        }
    }

    // One line at the foot: how many items, and what is going on.
    RowLayout {
        id: footer
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.leftMargin: 26
        anchors.rightMargin: 26
        height: Math.round(view.ui * 3)
        spacing: Math.round(view.ui * 0.8)

        Label {
            objectName: "footerText"
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignLeft
            elide: Text.ElideRight
            font.pixelSize: Math.round(view.ui * 0.82)
            color: view.muted
            readonly property var model: view.pane.model
            text: {
                // Nothing counted until the first items arrive: a server
                // still connecting has no "0 items".
                if (view.pane.failed || view.pane.path === "" || (!view.pane.settled && model.count === 0))
                    return view.pane.protocol
                const items = view.pane.filter !== "" ? qsTr("%1 of %Ln items", "", model.total).arg(model.count.toLocaleString(Qt.locale(), "f", 0))
                                                      : qsTr("%Ln items", "", model.count)
                const shown = model.markedCount > 0 ? items + "  ·  " + qsTr("%Ln selected", "", model.markedCount) : items
                return view.pane.protocol !== "" ? shown + "  ·  " + view.pane.protocol : shown
            }
        }
        Label {
            visible: view.pane.loading && !view.connecting
            font.pixelSize: Math.round(view.ui * 0.82)
            color: view.muted
            text: qsTr("Reading…")
        }
    }
}
