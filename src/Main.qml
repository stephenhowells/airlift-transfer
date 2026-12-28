import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

ApplicationWindow {
    id: win
    width: 1280
    height: 800
    minimumWidth: 640
    minimumHeight: 460
    visible: true
    title: "Airlift"
    color: theme.background
    font.pixelSize: win.ui
    // Instrument Sans ships with Airlift, as with Paper. Scripts it doesn't
    // cover, such as Arabic or Japanese, fall back to the system's fonts.
    font.family: sans.status === FontLoader.Ready ? sans.font.family : "Sans Serif"
    FontLoader { id: sans; source: "qrc:/fonts/InstrumentSans.ttf" }
    FontLoader { source: "qrc:/fonts/InstrumentSans-Italic.ttf" }

    Material.theme: theme.light ? Material.Light : Material.Dark
    Material.accent: theme.accent
    Material.background: theme.background
    Material.foreground: theme.foreground

    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    // All type scales from the desktop's text size (12 px by default).
    readonly property int ui: Math.round(theme.textSize * 1.17)

    // What shows: 3 is the sidebar and both panes, 2 both panes, 1 the
    // pane with the keyboard alone.
    property int panes: 3
    readonly property int sidebarWidth: Math.round(win.ui * 16)
    // A pane keeps room for a name, its size and its date beside it.
    readonly property int paneFloor: Math.round(win.ui * 24)
    // What fits: a narrower window drops the sidebar first, then shows one
    // pane and follows the keyboard from one to the other.
    readonly property int fits: win.width >= win.sidebarWidth + 2 * win.paneFloor ? 3
                              : win.width >= 2 * win.paneFloor ? 2 : 1
    readonly property int shown: Math.min(win.panes, win.fits)
    // The pane the keyboard is in: 0 the left one, 1 the right.
    property int side: 0
    readonly property var focused: win.side === 0 ? backend.left : backend.right
    readonly property var focusedView: win.side === 0 ? leftPane : rightPane

    // Single-key shortcuts are off while a field has the keyboard or a
    // dialog, menu or picker is up, so typing a letter never triggers one.
    readonly property bool typing: (win.activeFocusItem instanceof TextInput) || confirm.visible || help.visible
                                   || optionsMenu.visible || rowMenu.visible || placeMenu.visible || serverMenu.visible
                                   || nameDialog.visible || picker.visible || info.visible || details.visible
                                   || serverDialog.visible || signIn.visible || permissions.visible
                                   || conflict.visible || transferStrip.open || transferMenu.visible
                                   || batchRename.visible || preview.visible || syncDialog.visible

    // What a pane's file system can do (Capabilities in filesystem.h).
    readonly property int canChangePermissions: 2
    readonly property int canTrash: 512
    readonly property int canRenameFolderQuickly: 2048
    // A bucket's folder renamed by copying: the count asked first, then the
    // rename once agreed to.
    property int countRequest: -1
    property int copyRenameRequest: -1
    property var copyRename: null
    property int linkSide: 0

    // "Today" moves on when the window comes forward.
    onActiveChanged: if (win.active) {
        leftPane.now = new Date()
        rightPane.now = new Date()
    }

    function paneShown(side) {
        return win.shown > 1 || win.side === side
    }

    function otherPane() {
        win.side = 1 - win.side
    }

    // The row the keyboard is on, in the pane it is in.
    function currentName() {
        return win.focused.model.nameAt(win.focused.currentIndex)
    }

    function openCurrent() {
        const row = win.focused.currentIndex
        if (row < 0)
            return
        if (!win.focused.openRow(row))
            backend.openFile(win.side, win.focused.model.nameAt(row))
    }

    // Local items go to the trash, with Z to bring them back; a server has
    // no trash, so the question says the delete is for good.
    function askDelete() {
        const names = win.focused.selection()
        if (names.length === 0)
            return
        const side = win.side
        if (win.focused.capabilities & win.canTrash) {
            confirm.ask(names.length === 1 ? qsTr("Move %1 to the trash?").arg(win.focusedView.shownName(names[0]))
                                           : qsTr("Move %Ln items to the trash?", "", names.length),
                        qsTr("You can put them back with Z for a few seconds, or later from the trash."),
                        qsTr("Move to Trash"), () => backend.trash(side, names))
            return
        }
        confirm.ask(names.length === 1 ? qsTr("Delete %1 for good?").arg(win.focusedView.shownName(names[0]))
                                       : qsTr("Delete %Ln items for good?", "", names.length),
                    qsTr("%1 has no trash, so this can't be undone. Folders go with everything in them.").arg(win.focused.sourceName),
                    qsTr("Delete"), () => backend.remove(side, names))
    }

    function changePermissions() {
        const row = win.focused.currentIndex
        if (row < 0 || !(win.focused.capabilities & win.canChangePermissions))
            return
        permissions.ask(win.side, win.focused.model.nameAt(row), win.focused.model.modeAt(row), win.focused.model.isFolder(row))
    }

    function askRemoveServer(id) {
        const server = backend.servers.find((s) => s.id === id)
        if (!server)
            return
        confirm.ask(qsTr("Remove %1?").arg(server.name),
                    qsTr("Its saved password goes from your keyring too. Nothing on the server changes."),
                    qsTr("Remove"), () => backend.removeServer(id))
    }

    function rename() {
        const names = win.focused.selection()
        if (names.length === 0)
            return
        if (names.length > 1) {
            batchRename.ask(win.side, names)
            return
        }
        const side = win.side
        const name = names[0]
        nameDialog.ask(qsTr("Rename"), name, qsTr("Rename"), (newName) => {
            if (newName === name) {
                nameDialog.close()
                return
            }
            nameDialog.busy = true
            const row = win.focused.model.find(name)
            if (row >= 0 && win.focused.model.isFolder(row) && !(win.focused.capabilities & win.canRenameFolderQuickly)) {
                // Say how much it will copy before starting.
                win.copyRename = { side: side, name: name, newName: newName, where: win.focused.sourceName }
                win.countRequest = backend.countItems(side, name)
                return
            }
            nameDialog.request = backend.rename(side, name, newName)
        }, { selectBase: true })
    }

    function newFolder() {
        const side = win.side
        nameDialog.ask(qsTr("New Folder"), "", qsTr("Create"), (name) => {
            nameDialog.busy = true
            nameDialog.request = backend.makeFolder(side, name)
        })
    }

    // A look at the row the keyboard is on (Space).
    function showPreview() {
        const row = win.focused.currentIndex
        if (row < 0)
            return
        const folder = win.focused.model.isFolder(row)
        preview.show(win.side, win.focused.model.nameAt(row), folder ? "" : win.focusedView.bytes(win.focused.model.sizeAt(row)))
    }

    function showInfo() {
        const name = win.currentName()
        if (name !== "")
            info.request = backend.info(win.side, name)
    }

    // Every place, server and recent folder, to go to by typing part of its name.
    function goTo() {
        picker.show(backend.goToItems(), qsTr("Go to"), qsTr("No places yet."))
    }

    function setSort(field) {
        if (backend.sortField === field)
            backend.setSortDescending(!backend.sortDescending)
        else
            backend.setSortField(field)
        leftPane.revealHeader()
        rightPane.revealHeader()
    }

    // A menu at the pointer, or from the keyboard below the row it is for.
    function popupAt(menu, at) {
        if (at)
            menu.popup(at, win.rightToLeft ? at.width - menu.implicitWidth : Math.round(win.ui), at.height)
        else
            menu.popup()
    }

    // The menu opens upward from the ⋯ at the foot of the sidebar; with the
    // sidebar hidden, from the window's corner.
    function openOptions() {
        if (sidebar.visible)
            optionsMenu.popup(sidebar.optionsButton,
                              win.rightToLeft ? 0 : sidebar.optionsButton.width - optionsMenu.implicitWidth,
                              -optionsMenu.implicitHeight - 4)
        else
            optionsMenu.popup(win.rightToLeft ? win.width - optionsMenu.implicitWidth - Math.round(win.ui) : Math.round(win.ui),
                              win.height - optionsMenu.implicitHeight - Math.round(win.ui))
    }

    // Compares this pane's folder with the other's; the dialog lists the changes.
    function openSync() {
        if (backend.openSync(win.side))
            syncDialog.open()
    }

    function showDetails(message, detail) {
        details.show(message, detail)
    }

    Shortcut { sequence: "?"; enabled: !win.typing || help.visible; onActivated: help.visible ? help.close() : help.open() }
    Shortcut { sequence: "Q"; enabled: !win.typing; onActivated: win.close() }
    Shortcut { sequence: "T"; enabled: !win.typing; onActivated: backend.transfer(win.side, win.focused.selection()) }
    Shortcut { sequence: "S"; enabled: !win.typing; onActivated: win.openSync() }
    Shortcut { sequence: "P"; enabled: !win.typing; onActivated: transferStrip.show() }
    Shortcut { sequences: ["J", "Down"]; enabled: !win.typing; onActivated: win.focused.step(1) }
    Shortcut { sequences: ["K", "Up"]; enabled: !win.typing; onActivated: win.focused.step(-1) }
    Shortcut { sequences: ["Shift+J", "Shift+Down"]; enabled: !win.typing; onActivated: win.focused.extend(1) }
    Shortcut { sequences: ["Shift+K", "Shift+Up"]; enabled: !win.typing; onActivated: win.focused.extend(-1) }
    Shortcut { sequence: "PgDown"; enabled: !win.typing; onActivated: win.focused.step(win.focusedView.pageRows()) }
    Shortcut { sequence: "PgUp"; enabled: !win.typing; onActivated: win.focused.step(-win.focusedView.pageRows()) }
    Shortcut { sequence: "Home"; enabled: !win.typing; onActivated: win.focused.currentIndex = 0 }
    Shortcut { sequence: "End"; enabled: !win.typing; onActivated: win.focused.currentIndex = win.focused.model.count - 1 }
    Shortcut { sequence: "X"; enabled: !win.typing; onActivated: win.focused.toggleMark(win.focused.currentIndex) }
    Shortcut { sequence: "Ctrl+A"; enabled: !win.typing; onActivated: win.focused.toggleMarkAll() }
    // Into a folder and back out. The arrows follow the screen, so they
    // swap in a right-to-left language; H and L name the direction.
    Shortcut { sequence: "L"; enabled: !win.typing; onActivated: win.focused.openRow(win.focused.currentIndex) }
    Shortcut { sequences: ["H", "Backspace"]; enabled: !win.typing; onActivated: win.focused.up() }
    Shortcut {
        sequence: "Right"
        enabled: !win.typing
        onActivated: win.rightToLeft ? win.focused.up() : win.focused.openRow(win.focused.currentIndex)
    }
    Shortcut {
        sequence: "Left"
        enabled: !win.typing
        onActivated: win.rightToLeft ? win.focused.openRow(win.focused.currentIndex) : win.focused.up()
    }
    Shortcut { sequences: ["Return", "Enter"]; enabled: !win.typing; onActivated: win.openCurrent() }
    Shortcut { sequence: "Tab"; enabled: !win.typing; onActivated: win.otherPane() }
    Shortcut { sequence: "I"; enabled: !win.typing; onActivated: win.showInfo() }
    Shortcut { sequence: "Space"; enabled: !win.typing; onActivated: win.showPreview() }
    Shortcut { sequence: "E"; enabled: !win.typing; onActivated: backend.edit(win.side) }
    Shortcut { sequence: "F2"; enabled: !win.typing; onActivated: win.rename() }
    Shortcut { sequence: "Shift+N"; enabled: !win.typing; onActivated: win.newFolder() }
    Shortcut { sequence: "Delete"; enabled: !win.typing; onActivated: win.askDelete() }
    Shortcut { sequence: "N"; enabled: !win.typing; onActivated: serverDialog.create() }
    Shortcut { sequence: "C"; enabled: !win.typing; onActivated: backend.copyLink(win.side) }
    Shortcut { sequence: "Shift+C"; enabled: !win.typing; onActivated: backend.copyPath(win.side) }
    Shortcut { sequence: "/"; enabled: !win.typing; onActivated: win.focusedView.openFilter() }
    Shortcut { sequence: "."; enabled: !win.typing; onActivated: backend.showHidden = !backend.showHidden }
    Shortcut { sequence: "Ctrl+L"; enabled: !win.typing; onActivated: win.focusedView.openPath() }
    // Ctrl+P too, where a command palette usually is.
    Shortcut { sequences: ["G, G", "Ctrl+P"]; enabled: !win.typing; onActivated: win.goTo() }
    Shortcut { sequence: "Alt+Left"; enabled: !win.typing; onActivated: win.focused.back() }
    Shortcut { sequence: "Alt+Right"; enabled: !win.typing; onActivated: win.focused.forward() }
    Shortcut { sequence: "R"; enabled: !win.typing; onActivated: win.focused.reload() }
    Shortcut { sequence: "Z"; enabled: !win.typing && backend.undoable; onActivated: { toast.shown = false; backend.undo() } }
    Shortcut { sequence: "1"; enabled: !win.typing; onActivated: win.panes = 1 }
    Shortcut { sequence: "2"; enabled: !win.typing; onActivated: win.panes = 2 }
    Shortcut { sequence: "3"; enabled: !win.typing; onActivated: win.panes = 3 }
    Shortcut { sequence: "D"; enabled: !win.typing; onActivated: theme.toggleAppearance() }
    Shortcut { sequence: "O"; enabled: !win.typing; onActivated: win.openOptions() }
    // The menu key opens the menu for the row the keyboard is on.
    Shortcut {
        sequences: ["Menu", "Shift+F10"]
        enabled: !win.typing && win.focused.currentIndex >= 0
        onActivated: rowMenu.show(win.side, win.focusedView.currentRowItem())
    }
    // Esc clears the marks, then the filter.
    Shortcut {
        sequence: "Escape"
        enabled: !win.typing && (win.focused.model.markedCount > 0 || win.focused.filter !== "")
        onActivated: {
            if (win.focused.model.markedCount > 0)
                win.focused.clearMarks()
            else
                win.focused.filter = ""
        }
    }

    // Two fingers swiped sideways in a narrow tile step to the other pane.
    Binding { target: paneSwipe; property: "area"; value: win.contentItem }
    Binding { target: paneSwipe; property: "enabled"; value: !win.typing && win.shown === 1 }
    Binding { target: paneSwipe; property: "direction"; value: 0 }
    Connections {
        target: paneSwipe
        property real travel: 0
        property bool done: false
        function onMoved(distance) {
            if (done)
                return
            travel += distance
            if (Math.abs(travel) < 30)
                return
            // Toward the right pane is left, or right in a right-to-left language.
            const toRight = (travel < 0) !== win.rightToLeft
            win.side = toRight ? 1 : 0
            done = true
        }
        function onReleased() { travel = 0; done = false }
        function onCancelled() { travel = 0; done = false }
    }

    Connections {
        target: backend
        function onNotice(text, error, detail) {
            if (detail !== "")
                toast.show(text, error, qsTr("Show details"), () => win.showDetails(text, detail))
            else
                toast.show(text, error)
        }
        function onUndoOffered(text) { toast.show(text, false, qsTr("Undo") + "  Z", () => backend.undo(), 8000) }
        function onUndoableChanged() { if (!backend.undoable) toast.dropAction() }
        function onCounted(request, items, error) {
            if (request !== win.countRequest || !nameDialog.visible)
                return
            nameDialog.busy = false
            if (error !== "") {
                nameDialog.error = error
                return
            }
            nameDialog.close()
            const job = win.copyRename
            confirm.ask(qsTr("Rename %1 to %2?").arg(win.focusedView.shownName(job.name)).arg(job.newName),
                        qsTr("%1 can't rename a folder, so Airlift copies its %Ln items to the new name, then deletes the originals.", "",
                             items).arg(job.where),
                        qsTr("Rename"), () => {
                            win.copyRenameRequest = backend.rename(job.side, job.name, job.newName)
                            toast.show(qsTr("Renaming %1…").arg(win.focusedView.shownName(job.name)), false)
                        })
        }
        function onLinkLifetimeWanted(side) {
            win.linkSide = side
            picker.show([{ title: qsTr("1 hour"), detail: "", glyph: "", seconds: 3600 },
                         { title: qsTr("1 day"), detail: "", glyph: "", seconds: 86400 },
                         { title: qsTr("7 days"), detail: qsTr("The longest a link can last"), glyph: "", seconds: 604800 }],
                        qsTr("Link lasts"), "")
        }
        function onAnswered(request, error) {
            if (request === win.copyRenameRequest && error !== "")
                toast.show(error, true)
            if (nameDialog.visible && request === nameDialog.request) {
                nameDialog.busy = false
                if (error !== "")
                    nameDialog.error = error
                else
                    nameDialog.close()
            }
            leftPane.answered(request, error)
            rightPane.answered(request, error)
            permissions.answered(request, error)
        }
        function onPreviewReady(request, details) { preview.answered(request, details) }
        function onInfoReady(request, details) {
            if (request === info.request)
                info.show(details)
        }
        function onOpenRequested(path) { win.focusedView.goTo(path) }
        function onServerOpenRequested(id, path) { backend.openServer(win.side, id, path) }
    }

    // Right-to-left languages mirror the window; the Translator sets the
    // application's layout direction.
    Item {
        id: layout
        anchors.fill: parent
        LayoutMirroring.enabled: win.rightToLeft
        LayoutMirroring.childrenInherit: true

        Sidebar {
            id: sidebar
            objectName: "sidebar"
            anchors.top: parent.top
            anchors.bottom: transferStrip.top
            anchors.left: parent.left
            width: win.shown === 3 ? win.sidebarWidth : 0
            visible: width > 0
            currentSource: win.focused.source
            currentPath: win.focused.path
            onPlaceChosen: (path) => backend.openPlace(win.side, path)
            onServerChosen: (id) => backend.openServer(win.side, id)
            onPlaceMenuRequested: (path, at) => placeMenu.show(path, at)
            onServerMenuRequested: (id, at) => serverMenu.show(id, at)
            onAddServerRequested: serverDialog.create()
            onOptionsRequested: win.openOptions()
            Behavior on width { enabled: win.shown > 1; NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
        }

        // The two panes, side by side, or one at a time in a narrow tile.
        Item {
            id: panesArea
            anchors.top: parent.top
            anchors.bottom: transferStrip.top
            anchors.left: sidebar.right
            anchors.right: parent.right
            readonly property real split: win.shown > 1 ? Math.round(panesArea.width * backend.divider) : 0
            // One pane at a time, the other slides in from the side it lies on.
            transform: Translate { id: paneShift }
            Connections {
                target: win
                function onSideChanged() {
                    if (win.shown !== 1)
                        return
                    const side = (win.side === 1 ? 1 : -1) * (win.rightToLeft ? -1 : 1)
                    paneSlide.from = side * Math.round(win.ui * 2)
                    paneSlide.restart()
                    paneFade.restart()
                }
            }
            NumberAnimation { id: paneSlide; target: paneShift; property: "x"; to: 0; duration: 170; easing.type: Easing.OutCubic }
            NumberAnimation { id: paneFade; target: panesArea; property: "opacity"; from: 0.9; to: 1; duration: 170; easing.type: Easing.OutQuad }

            FilePane {
                id: leftPane
                objectName: "leftPane"
                pane: backend.left
                side: 0
                focused: win.side === 0
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                anchors.left: parent.left
                width: win.shown > 1 ? panesArea.split : panesArea.width
                visible: win.paneShown(0)
                onActivated: win.side = 0
                onFileOpened: (name) => backend.openFile(0, name)
                onRowMenuRequested: (at) => rowMenu.show(0, at)
                onShowDetails: (message, detail) => win.showDetails(message, detail)
                onSortRequested: (field) => win.setSort(field)
                onFieldClosed: win.contentItem.forceActiveFocus()
            }

            FilePane {
                id: rightPane
                objectName: "rightPane"
                pane: backend.right
                side: 1
                focused: win.side === 1
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                anchors.right: parent.right
                width: win.shown > 1 ? panesArea.width - panesArea.split : panesArea.width
                visible: win.paneShown(1)
                onActivated: win.side = 1
                onFileOpened: (name) => backend.openFile(1, name)
                onRowMenuRequested: (at) => rowMenu.show(1, at)
                onShowDetails: (message, detail) => win.showDetails(message, detail)
                onSortRequested: (field) => win.setSort(field)
                onFieldClosed: win.contentItem.forceActiveFocus()
            }

            // The line between the panes, dragged to share the width
            // differently; a double click shares it equally again.
            Rectangle {
                id: divider
                objectName: "divider"
                visible: win.shown > 1
                x: panesArea.split
                width: 1
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                color: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, dividerHover.hovered || dividerDrag.active ? 0.16 : 0.07)
                Behavior on color { ColorAnimation { duration: 90 } }
                Item {
                    anchors.centerIn: parent
                    width: Math.round(win.ui * 0.7)
                    height: parent.height
                    HoverHandler { id: dividerHover; cursorShape: Qt.SplitHCursor }
                    DragHandler {
                        id: dividerDrag
                        target: null
                        xAxis.enabled: true
                        yAxis.enabled: false
                        cursorShape: Qt.SplitHCursor
                        onCentroidChanged: {
                            if (!active)
                                return
                            const x = panesArea.mapFromItem(null, centroid.scenePosition.x, 0).x
                            // Mirrored, the left pane is the one on the right.
                            const share = x / panesArea.width
                            backend.divider = win.rightToLeft ? 1 - share : share
                        }
                    }
                    TapHandler { onDoubleTapped: backend.divider = 0.5 }
                }
            }
        }

        TransferStrip {
            id: transferStrip
            objectName: "transferStrip"
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            z: 2
            onMenuRequested: (row, at) => transferMenu.show(row, at)
            onDetailsRequested: (message, detail) => win.showDetails(message, detail)
            onClosed: win.contentItem.forceActiveFocus()
        }

        Toast {
            id: toast
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: parent.bottom
            anchors.bottomMargin: Math.round(win.ui * 3.6)
        }
    }

    // Rows a little tighter than Material's 48 px, closer to the text, lit
    // under the pointer.
    component AirliftMenuItem: MenuItem {
        id: menuItem
        // A setting that is on: a check at the trailing end, so every label
        // keeps its place.
        property bool ticked: false
        // An on-and-off setting, said so to assistive technology.
        property bool toggle: false
        // Its key, faint at the trailing end, so the menu teaches it, as
        // Paper's do. A setting has its check there instead.
        property string hint
        Accessible.checkable: menuItem.toggle
        Accessible.checked: menuItem.ticked
        // Room for the check and the key, so a long label never runs into them.
        readonly property real trailing: menuItem.toggle ? Math.round(win.ui * 2.6)
                                         : menuItem.hint !== "" ? keyLabel.implicitWidth + Math.round(win.ui * 2.2) : Math.round(win.ui * 1.1)
        // Mirroring moves the label, the key and the check, not the padding.
        rightPadding: win.rightToLeft ? Math.round(win.ui * 1.1) : menuItem.trailing
        leftPadding: win.rightToLeft ? menuItem.trailing : undefined
        // A popup doesn't inherit the window's mirroring: right to left, the
        // label starts at the right and the key and check end at the left.
        LayoutMirroring.enabled: win.rightToLeft
        LayoutMirroring.childrenInherit: true
        implicitHeight: Math.round(win.ui * 2.4)
        leftInset: 5
        rightInset: 5
        background: RowHighlight { id: menuRow; on: menuItem.highlighted; active: menuItem.enabled }
        Label {
            id: keyLabel
            visible: menuItem.hint !== "" && !menuItem.toggle
            anchors.verticalCenter: parent.verticalCenter
            anchors.right: parent.right
            anchors.rightMargin: Math.round(win.ui * 1.1)
            text: menuItem.hint
            font.pixelSize: Math.round(win.ui * 0.82)
            // Faint, and still readable on the row as it is lit.
            color: theme.quiet(0.5, menuRow.shown ? theme.selection : theme.background, 4.5)
            opacity: menuItem.enabled ? 1 : 0.5
        }
        LineIcon {
            visible: menuItem.ticked
            anchors.verticalCenter: parent.verticalCenter
            anchors.right: parent.right
            anchors.rightMargin: Math.round(win.ui * 1.1)
            width: Math.round(win.ui * 1.1)
            height: width
            name: "check"
            color: theme.accent
        }
    }

    // A menu on an opaque surface of its own: Material draws the menu's
    // inside an elevation effect, which the software renderer leaves out.
    component AirliftMenu: Menu {
        id: airliftMenu
        readonly property real widest: {
            let width = 0
            for (let i = 0; i < airliftMenu.count; ++i) {
                const row = airliftMenu.itemAt(i)
                if (row)
                    width = Math.max(width, row.implicitWidth)
            }
            return width
        }
        Material.roundedScale: theme.corner
        topPadding: Math.round(win.ui * 0.35)
        bottomPadding: Math.round(win.ui * 0.35)
        delegate: AirliftMenuItem {}
        background: Rectangle {
            implicitWidth: Math.max(Math.round(win.ui * 14), Math.ceil(airliftMenu.widest))
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.corner
        }
    }

    component AirliftSeparator: MenuSeparator {
        topPadding: Math.round(win.ui * 0.2)
        bottomPadding: Math.round(win.ui * 0.2)
        contentItem: Rectangle { implicitHeight: 1; color: theme.colors.selection }
    }

    AirliftMenu {
        id: optionsMenu
        objectName: "optionsMenu"
        AirliftMenuItem { text: qsTr("New Server…"); hint: "N"; onTriggered: serverDialog.create() }
        AirliftMenuItem {
            // Places are this computer's folders.
            readonly property bool pinned: backend.places.some((place) => place.path === win.focused.path)
            visible: !win.focused.remote
            height: visible ? implicitHeight : 0
            text: pinned ? qsTr("Unpin This Folder") : qsTr("Pin This Folder")
            onTriggered: pinned ? backend.unpin(win.focused.path) : backend.pin(win.side)
        }
        AirliftMenuItem {
            visible: win.focused.remote
            height: visible ? implicitHeight : 0
            text: qsTr("Edit This Server…")
            onTriggered: serverDialog.edit(win.focused.source)
        }
        AirliftMenuItem { text: qsTr("New Folder…"); hint: "Shift+N"; onTriggered: win.newFolder() }
        AirliftMenuItem { text: qsTr("Go to Folder…"); hint: "Ctrl+L"; onTriggered: win.focusedView.openPath() }
        AirliftMenuItem { text: qsTr("Sync Folders…"); hint: "S"; onTriggered: win.openSync() }
        AirliftSeparator {}
        AirliftMenuItem {
            text: qsTr("Show Hidden Files")
            toggle: true
            ticked: backend.showHidden
            onTriggered: backend.showHidden = !backend.showHidden
        }
        AirliftMenuItem { text: qsTr("Sort by Name"); toggle: true; ticked: backend.sortField === 0; onTriggered: win.setSort(0) }
        AirliftMenuItem { text: qsTr("Sort by Size"); toggle: true; ticked: backend.sortField === 1; onTriggered: win.setSort(1) }
        AirliftMenuItem { text: qsTr("Sort by Modified"); toggle: true; ticked: backend.sortField === 2; onTriggered: win.setSort(2) }
        AirliftMenuItem {
            text: qsTr("Reverse Order")
            toggle: true
            ticked: backend.sortDescending
            onTriggered: {
                backend.setSortDescending(!backend.sortDescending)
                leftPane.revealHeader()
                rightPane.revealHeader()
            }
        }
        AirliftSeparator {}
        AirliftMenuItem {
            text: theme.light ? qsTr("Switch to Dark") : qsTr("Switch to Light")
            hint: "D"
            onTriggered: theme.toggleAppearance()
        }
        AirliftMenuItem { text: qsTr("Keyboard Shortcuts"); hint: "?"; onTriggered: help.open() }
        // A colophon at the foot, as Paper has: the app's name and version,
        // small and quiet, there to read and not to choose.
        Item {
            objectName: "versionLine"
            enabled: false
            implicitWidth: colophon.implicitWidth + Math.round(win.ui * 2.2)
            implicitHeight: Math.round(win.ui * 2)
            Accessible.role: Accessible.StaticText
            Accessible.name: qsTr("Airlift %1").arg(Qt.application.version)
            // Where the rows' labels start: at the right, right to left, but
            // read in its own order, as the name and number are Latin.
            Row {
                id: colophon
                anchors.left: win.rightToLeft ? undefined : parent.left
                anchors.right: win.rightToLeft ? parent.right : undefined
                anchors.leftMargin: Math.round(win.ui * 1.1) + 1
                anchors.rightMargin: Math.round(win.ui * 1.1)
                anchors.verticalCenter: parent.verticalCenter
                anchors.verticalCenterOffset: Math.round(win.ui * 0.1)
                spacing: Math.round(win.ui * 0.3)
                readonly property color ink: theme.quiet(0.45, theme.background, 4.5)
                Label {
                    text: "Airlift"
                    font.pixelSize: Math.round(win.ui * 0.74)
                    font.weight: Font.DemiBold
                    font.letterSpacing: 0.3
                    color: colophon.ink
                }
                Label {
                    text: Qt.application.version
                    font.pixelSize: Math.round(win.ui * 0.74)
                    font.letterSpacing: 0.3
                    font.features: { "tnum": 1 }
                    color: colophon.ink
                }
            }
        }
    }

    // A transfer's actions by pointer, as the list's keys do them.
    AirliftMenu {
        id: transferMenu
        objectName: "transferMenu"
        property int row: -1
        readonly property int phase: transferMenu.row >= 0 && transferStrip.list.currentItem ? transferStrip.list.currentItem.phase : -1
        function show(row, at) {
            transferMenu.row = row
            win.popupAt(transferMenu, at)
        }
        onClosed: if (transferStrip.open) transferStrip.list.forceActiveFocus()
        // A failed one has Try Again instead.
        AirliftMenuItem {
            objectName: "transferPause"
            visible: transferMenu.phase !== 5
            height: visible ? implicitHeight : 0
            text: transferMenu.phase === 3 ? qsTr("Carry On") : qsTr("Pause")
            hint: "Space"
            onTriggered: transferMenu.phase === 3 ? backend.transfers.resume(transferMenu.row) : backend.transfers.pause(transferMenu.row)
        }
        AirliftMenuItem { text: qsTr("Try Again"); hint: "R"; enabled: transferMenu.phase === 5; onTriggered: backend.transfers.retry(transferMenu.row) }
        AirliftMenuItem {
            text: qsTr("Show Details")
            enabled: transferMenu.phase === 5
            onTriggered: win.showDetails(transferStrip.list.currentItem.error, transferStrip.list.currentItem.errorDetail)
        }
        AirliftSeparator {}
        AirliftMenuItem { text: qsTr("Move Up"); enabled: transferMenu.row > 0; onTriggered: backend.transfers.move(transferMenu.row, -1) }
        AirliftMenuItem {
            text: qsTr("Move Down")
            enabled: transferMenu.row < backend.transfers.count - 1
            onTriggered: backend.transfers.move(transferMenu.row, 1)
        }
        AirliftSeparator {}
        AirliftMenuItem {
            text: transferMenu.phase === 5 ? qsTr("Dismiss") : qsTr("Cancel")
            hint: "X"
            onTriggered: backend.transfers.cancel(transferMenu.row)
        }
    }

    // Quitting with transfers running asks first; they carry on next time.
    property bool quitting: false
    onClosing: (close) => {
        // A save from an edited file isn't kept to carry on, paused or not:
        // nobody would be editing it next time.
        const editing = backend.edits.sending
        if (win.quitting || (!backend.transfers.active && !editing))
            return
        close.accepted = false
        const copies = backend.displayPath(backend.edits.folder)
        confirm.ask(qsTr("Quit while files are moving?"),
                    !editing ? qsTr("Transfers stop now and carry on from where they stopped next time you open Airlift.")
                    : backend.transfers.active
                    ? qsTr("Transfers stop now and carry on next time you open Airlift. A save from a file you're editing stops too; your edited copy stays in %1.").arg(copies)
                    : qsTr("A save from a file you're editing is still on its way. If you quit, it stops; your edited copy stays in %1.").arg(copies),
                    qsTr("Quit"), () => { win.quitting = true; backend.quit() })
    }
    // A file being edited changed on its server meanwhile.
    Connections {
        target: backend.edits
        function onChangedOnServer(id, name, where) {
            confirm.ask(qsTr("%1 changed on %2").arg(name).arg(where),
                        qsTr("Someone changed it after you opened it. Replace their version with yours? If you don't, your changes stay in the copy you're editing."),
                        qsTr("Replace"), () => backend.edits.replace(id))
        }
    }
    Connections {
        target: backend.transfers
        // One notification for a batch that finished while you were away.
        function onBatchFinished(text, failures) { if (!win.active) backend.notifyDesktop(text) }
    }

    // The menu for a row: what the keyboard's keys do, by pointer.
    AirliftMenu {
        id: rowMenu
        objectName: "rowMenu"
        property int side: 0
        property bool many: false
        property bool folder: false
        function show(side, at) {
            win.side = side
            rowMenu.side = side
            rowMenu.many = win.focused.selection().length > 1
            rowMenu.folder = win.focused.model.isFolder(win.focused.currentIndex)
            win.popupAt(rowMenu, at)
        }
        AirliftMenuItem { text: qsTr("Open"); hint: "Enter"; enabled: !rowMenu.many; onTriggered: win.openCurrent() }
        AirliftMenuItem { text: qsTr("Info"); hint: "I"; enabled: !rowMenu.many; onTriggered: win.showInfo() }
        AirliftMenuItem { text: qsTr("Preview"); hint: "Space"; enabled: !rowMenu.many && !rowMenu.folder; onTriggered: win.showPreview() }
        AirliftMenuItem { text: qsTr("Edit"); hint: "E"; enabled: !rowMenu.many && !rowMenu.folder; onTriggered: backend.edit(rowMenu.side) }
        AirliftMenuItem { text: qsTr("Rename…"); hint: "F2"; onTriggered: win.rename() }
        // T, by pointer.
        AirliftMenuItem {
            objectName: "rowSend"
            text: qsTr("Send to the Other Pane")
            hint: "T"
            onTriggered: backend.transfer(rowMenu.side, win.focused.selection())
        }
        AirliftSeparator {}
        AirliftMenuItem { text: qsTr("Copy Link"); hint: "C"; onTriggered: backend.copyLink(rowMenu.side) }
        AirliftMenuItem { text: qsTr("Copy Path"); hint: "Shift+C"; onTriggered: backend.copyPath(rowMenu.side) }
        AirliftSeparator {}
        AirliftMenuItem {
            text: qsTr("Permissions…")
            enabled: !rowMenu.many && (win.focused.capabilities & win.canChangePermissions)
            onTriggered: win.changePermissions()
        }
        AirliftSeparator {}
        AirliftMenuItem { text: qsTr("New Folder…"); hint: "Shift+N"; onTriggered: win.newFolder() }
        AirliftMenuItem {
            text: (win.focused.capabilities & win.canTrash) ? qsTr("Move to Trash…") : qsTr("Delete…")
            hint: "Del"
            onTriggered: win.askDelete()
        }
    }

    AirliftMenu {
        id: placeMenu
        objectName: "placeMenu"
        property string path
        function show(path, at) {
            placeMenu.path = path
            win.popupAt(placeMenu, at)
        }
        AirliftMenuItem { text: qsTr("Open in the Other Pane"); onTriggered: { win.otherPane(); backend.openPlace(win.side, placeMenu.path) } }
        AirliftMenuItem { text: qsTr("Remove from Places"); onTriggered: backend.unpin(placeMenu.path) }
    }

    AirliftMenu {
        id: serverMenu
        objectName: "serverMenu"
        property string serverId
        readonly property bool connected: backend.servers.some((s) => s.id === serverMenu.serverId && s.connected)
        function show(id, at) {
            serverMenu.serverId = id
            win.popupAt(serverMenu, at)
        }
        AirliftMenuItem { text: qsTr("Open"); onTriggered: backend.openServer(win.side, serverMenu.serverId) }
        AirliftMenuItem { text: qsTr("Open in the Other Pane"); onTriggered: { win.otherPane(); backend.openServer(win.side, serverMenu.serverId) } }
        AirliftSeparator {}
        AirliftMenuItem { text: qsTr("Edit…"); onTriggered: serverDialog.edit(serverMenu.serverId) }
        AirliftMenuItem { text: qsTr("Disconnect"); enabled: serverMenu.connected; onTriggered: backend.disconnectServer(serverMenu.serverId) }
        AirliftMenuItem { text: qsTr("Remove…"); onTriggered: win.askRemoveServer(serverMenu.serverId) }
    }

    ConfirmDialog { id: confirm; objectName: "confirm" }
    NameDialog {
        id: nameDialog
        objectName: "nameDialog"
        // The request this dialog waits on.
        property int request: -1
    }
    BatchRenameDialog { id: batchRename; objectName: "batchRename" }
    SyncDialog {
        id: syncDialog
        objectName: "syncDialog"
        confirm: confirm
        onShowDetails: (message, detail) => win.showDetails(message, detail)
    }
    PreviewDialog {
        id: preview
        objectName: "preview"
        // J and K move on to the next file and show it.
        onStepRequested: (delta) => {
            const row = win.focused.currentIndex
            win.focused.step(delta)
            if (win.focused.currentIndex !== row)
                win.showPreview()
        }
        onShowDetails: (message, detail) => win.showDetails(message, detail)
    }
    HelpOverlay { id: help; objectName: "help" }
    PickerDialog {
        id: picker
        objectName: "picker"
        onPicked: (item) => item.seconds ? backend.copyLink(win.linkSide, item.seconds) : backend.goTo(win.side, item.value)
    }
    InfoDialog {
        id: info
        objectName: "info"
        property int request: -1
        canChangePermissions: (win.focused.capabilities & win.canChangePermissions) !== 0
        onShowDetails: (message, detail) => win.showDetails(message, detail)
        onChangePermissions: { info.close(); win.changePermissions() }
    }
    ServerDialog {
        id: serverDialog
        objectName: "serverDialog"
        // A new server opens where the keyboard is.
        onSaved: (id, added) => { if (added) backend.openServer(win.side, id) }
    }
    SignInDialog { id: signIn; objectName: "signIn" }
    ConflictDialog { id: conflict; objectName: "conflict"; bytes: (size) => transferStrip.bytes(size) }
    PermissionsDialog { id: permissions; objectName: "permissions" }
    DetailsDialog { id: details; objectName: "details" }
}
