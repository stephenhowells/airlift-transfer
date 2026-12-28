import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// Sync (S): every change between the two folders listed first (new,
// changed, and with deleting on, what would be deleted), each with a tick,
// in one direction that S swaps. Deleting is off until asked for, then
// confirmed with its count; a folder that couldn't be listed turns it off.
Dialog {
    id: dialog

    readonly property int ui: Math.round(theme.textSize * 1.17)
    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    readonly property var sync: backend.sync
    // SyncSession's phases and kinds.
    readonly property int comparing: 1
    readonly property int ready: 2
    readonly property int failed: 3
    readonly property bool canStart: dialog.sync.phase === dialog.ready && dialog.sync.sends + dialog.sync.deletions > 0
    // The window's confirmation, for deletions.
    property var confirm: null

    signal showDetails(string message, string detail)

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

    function submit() {
        if (!dialog.canStart)
            return
        const count = dialog.sync.deletions
        if (count === 0) {
            dialog.sync.start()
            dialog.close()
            return
        }
        const go = () => { dialog.sync.start(); dialog.close() }
        if (dialog.sync.trash)
            dialog.confirm.ask(qsTr("Move %Ln items to the trash?", "", count),
                               qsTr("They're only in %1. You can put them back later from the trash.").arg(dialog.sync.toName),
                               qsTr("Move to Trash"), go)
        else
            dialog.confirm.ask(qsTr("Delete %Ln items for good?", "", count),
                               qsTr("They're only in %1. %2 has no trash, so this can't be undone.").arg(dialog.sync.toName).arg(dialog.sync.toWhere),
                               qsTr("Delete"), go)
    }

    anchors.centerIn: Overlay.overlay
    Overlay.modal: Rectangle { color: Qt.rgba(0, 0, 0, theme.light ? 0.25 : 0.55) }
    modal: true
    focus: true
    padding: Math.round(ui * 1.6)
    topPadding: Math.round(ui * 1.1)
    // Fits a narrow tile; the list gives up its height first.
    width: Math.min(Math.round(ui * 42), (parent ? parent.width : 1280) - Math.round(ui * 2))
    height: Math.min(Math.round(ui * 44), (parent ? parent.height : 800) - Math.round(ui * 2))
    Material.roundedScale: theme.corner
    background: Rectangle {
        color: theme.background
        border.color: theme.colors.selection
        radius: theme.corner
    }
    header: Item {
        implicitHeight: title.implicitHeight
        LayoutMirroring.enabled: dialog.rightToLeft
        LayoutMirroring.childrenInherit: true
        Label {
            id: title
            objectName: "syncTitle"
            anchors.left: parent.left
            anchors.right: swap.left
            horizontalAlignment: Text.AlignLeft
            textFormat: Text.PlainText
            elide: Text.ElideMiddle
            text: qsTr("Sync %1 to %2").arg(dialog.sync.fromName).arg(dialog.sync.toName)
            padding: dialog.padding
            bottomPadding: 0
            rightPadding: Math.round(dialog.ui * 0.5)
            font.pixelSize: Math.round(dialog.ui * 1.43)
            font.weight: Font.DemiBold
            background: null
        }
        // The other way round: S, or here.
        Button {
            id: swap
            objectName: "swapButton"
            anchors.right: parent.right
            anchors.rightMargin: dialog.padding - Math.round(dialog.ui * 0.6)
            anchors.verticalCenter: title.verticalCenter
            anchors.verticalCenterOffset: Math.round(dialog.padding / 2)
            text: qsTr("Swap")
            flat: true
            focusPolicy: Qt.NoFocus
            Material.roundedScale: theme.corner
            onClicked: dialog.sync.swap()
        }
    }
    onAboutToShow: list.forceActiveFocus()
    onClosed: dialog.sync.close()

    contentItem: ColumnLayout {
        spacing: Math.round(dialog.ui * 0.5)
        LayoutMirroring.enabled: dialog.rightToLeft
        LayoutMirroring.childrenInherit: true
        // Enter starts it from anywhere in the dialog.
        Keys.onReturnPressed: dialog.submit()
        Keys.onEnterPressed: dialog.submit()

        Flow {
            Layout.fillWidth: true
            Layout.leftMargin: -Math.round(dialog.ui * 0.5)
            CheckBox {
                objectName: "deleteExtras"
                text: qsTr("Delete what's only in %1").arg(dialog.sync.toName)
                checked: dialog.sync.deleteExtras
                // A folder that couldn't be listed leaves deleting off.
                enabled: dialog.sync.mayDelete || dialog.sync.phase !== dialog.ready
                onToggled: dialog.sync.deleteExtras = checked
            }
            CheckBox {
                objectName: "checksums"
                visible: dialog.sync.checksumsAvailable
                text: qsTr("Compare contents by checksum")
                checked: dialog.sync.checksums
                onToggled: dialog.sync.checksums = checked
            }
        }
        Field {
            id: ignoreField
            objectName: "ignoreField"
            Layout.fillWidth: true
            Layout.preferredWidth: 1
            label: qsTr("Leave alone")
            text: dialog.sync.ignore
            // Listed again once the rules are typed, not at each key.
            onEditingFinished: dialog.sync.ignore = text
            Keys.onEscapePressed: { text = dialog.sync.ignore; list.forceActiveFocus() }
            Keys.onReturnPressed: list.forceActiveFocus()
            Keys.onEnterPressed: list.forceActiveFocus()
            Keys.onTabPressed: list.forceActiveFocus()
        }

        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: Math.round(dialog.ui * 2.2) * 2

            ListView {
                id: list
                objectName: "syncList"
                anchors.fill: parent
                clip: true
                focus: true
                boundsBehavior: Flickable.StopAtBounds
                highlightMoveDuration: 0
                model: dialog.sync
                opacity: dialog.sync.phase === dialog.comparing ? 0.5 : 1
                visible: dialog.sync.phase !== dialog.failed && count > 0
                ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
                // A new comparison starts at the top.
                Connections {
                    target: dialog.sync
                    // Once the list has its new rows.
                    function onModelReset() { Qt.callLater(() => list.currentIndex = list.count > 0 ? 0 : -1) }
                }
                section.property: "kind"
                section.delegate: Label {
                    required property string section
                    width: ListView.view.width
                    height: Math.round(dialog.ui * 2)
                    verticalAlignment: Text.AlignBottom
                    bottomPadding: Math.round(dialog.ui * 0.3)
                    horizontalAlignment: Text.AlignLeft
                    text: [qsTr("New"), qsTr("Changed"), qsTr("Delete"), qsTr("Can't sync")][Number(section)]
                    font.pixelSize: Math.round(dialog.ui * 0.78)
                    font.weight: Font.DemiBold
                    font.capitalization: Font.AllUppercase
                    font.letterSpacing: 0.9
                    color: theme.quiet(0.55, theme.background)
                }
                Keys.onPressed: (event) => {
                    const move = (step) => { list.currentIndex = Math.max(0, Math.min(list.count - 1, list.currentIndex + step)) }
                    if (event.key === Qt.Key_J || event.key === Qt.Key_Down)
                        move(1)
                    else if (event.key === Qt.Key_K || event.key === Qt.Key_Up)
                        move(-1)
                    else if (event.key === Qt.Key_PageDown)
                        move(Math.max(1, Math.floor(list.height / (dialog.ui * 2.2))))
                    else if (event.key === Qt.Key_PageUp)
                        move(-Math.max(1, Math.floor(list.height / (dialog.ui * 2.2))))
                    else if (event.key === Qt.Key_A && (event.modifiers & Qt.ControlModifier))
                        dialog.sync.tickAll(dialog.sync.sends + dialog.sync.deletions === 0)
                    else if (event.key === Qt.Key_Space || event.key === Qt.Key_X)
                        dialog.sync.toggle(list.currentIndex)
                    else if (event.key === Qt.Key_S)
                        dialog.sync.swap()
                    else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
                        dialog.submit()
                    else
                        return
                    event.accepted = true
                }
                delegate: Item {
                    id: entry
                    required property int index
                    required property int kind
                    required property string path
                    required property real size
                    required property string detail
                    required property bool ticked
                    required property bool tickable
                    required property bool folder
                    readonly property bool current: ListView.isCurrentItem && list.activeFocus
                    readonly property color surface: entry.current ? theme.selection : theme.background
                    width: ListView.view.width
                    height: Math.round(dialog.ui * 2.2)
                    // A tick box with what it would do, as the row reads.
                    Accessible.role: entry.tickable ? Accessible.CheckBox : Accessible.ListItem
                    Accessible.name: [entry.path, entry.detail !== "" ? entry.detail : entry.size >= 0 ? dialog.bytes(entry.size) : ""]
                                     .filter((part) => part !== "").join(", ")
                    Accessible.checkable: entry.tickable
                    Accessible.checked: entry.ticked
                    Accessible.selected: ListView.isCurrentItem
                    Accessible.onToggleAction: dialog.sync.toggle(entry.index)
                    Accessible.onPressAction: dialog.sync.toggle(entry.index)

                    Rectangle {
                        anchors.fill: parent
                        radius: theme.corner
                        color: theme.selection
                        visible: entry.current
                    }
                    MouseArea {
                        anchors.fill: parent
                        onClicked: {
                            list.currentIndex = entry.index
                            list.forceActiveFocus()
                            dialog.sync.toggle(entry.index)
                        }
                    }
                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: Math.round(dialog.ui * 0.2)
                        anchors.rightMargin: 10
                        spacing: Math.round(dialog.ui * 0.4)
                        // A quiet tick: a column of accent boxes would
                        // shout, and the accent is for the keyboard.
                        Rectangle {
                            objectName: "syncTick"
                            Layout.leftMargin: Math.round(dialog.ui * 0.3)
                            Layout.preferredWidth: Math.round(dialog.ui * 1.05)
                            Layout.preferredHeight: Layout.preferredWidth
                            radius: Math.max(2, Math.round(theme.corner / 3))
                            color: entry.surface
                            border.width: 1
                            border.color: theme.quiet(0.5, entry.surface, 3)
                            opacity: entry.tickable ? 1 : 0
                            LineIcon {
                                anchors.fill: parent
                                anchors.margins: 1
                                name: "check"
                                color: theme.foreground
                                visible: entry.ticked
                            }
                        }
                        LineIcon {
                            Layout.preferredWidth: Math.round(dialog.ui * 1.15)
                            Layout.preferredHeight: Layout.preferredWidth
                            name: entry.folder ? "folder" : "file"
                            color: entry.current ? theme.accent : theme.quiet(0.55, entry.surface, 3)
                        }
                        Label {
                            objectName: "syncPath"
                            Layout.fillWidth: true
                            Layout.preferredWidth: 1
                            horizontalAlignment: Text.AlignLeft
                            textFormat: Text.PlainText
                            text: (dialog.rightToLeft ? "\u200F" : "\u200E") + entry.path
                            elide: Text.ElideMiddle
                            color: entry.ticked ? theme.foreground : theme.quiet(0.6, entry.surface)
                        }
                        Label {
                            objectName: "syncDetail"
                            Layout.maximumWidth: Math.round(list.width * 0.45)
                            horizontalAlignment: Text.AlignRight
                            elide: Text.ElideRight
                            text: entry.detail !== "" ? entry.detail : entry.size >= 0 ? dialog.bytes(entry.size) : ""
                            font.pixelSize: Math.round(dialog.ui * 0.9)
                            font.features: { "tnum": 1 }
                            color: theme.quiet(0.55, entry.surface)
                        }
                    }
                }
            }

            // What the list shows when it has nothing, or not yet.
            ColumnLayout {
                anchors.centerIn: parent
                width: parent.width
                spacing: Math.round(dialog.ui * 0.5)
                visible: !list.visible
                Label {
                    objectName: "syncMessage"
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.Wrap
                    text: dialog.sync.phase === dialog.failed ? dialog.sync.error
                        : dialog.sync.phase === dialog.comparing ? qsTr("Comparing… %Ln items so far", "", dialog.sync.found)
                        : qsTr("Both folders already match.")
                    color: dialog.sync.phase === dialog.failed ? theme.legible(theme.colors.red, theme.background)
                                                               : theme.quiet(0.6, theme.background)
                }
                RowLayout {
                    Layout.alignment: Qt.AlignHCenter
                    visible: dialog.sync.phase === dialog.failed
                    Button {
                        text: qsTr("Show details")
                        flat: true
                        visible: dialog.sync.errorDetail !== ""
                        Material.roundedScale: theme.corner
                        onClicked: dialog.showDetails(dialog.sync.error, dialog.sync.errorDetail)
                    }
                    Button {
                        objectName: "syncRetry"
                        text: qsTr("Try again")
                        flat: true
                        Material.roundedScale: theme.corner
                        onClicked: dialog.sync.retry()
                    }
                }
            }
        }

        // A folder that couldn't be listed: the sync goes on, deleting nothing.
        RowLayout {
            Layout.fillWidth: true
            visible: dialog.sync.warning !== ""
            Label {
                objectName: "syncWarning"
                Layout.fillWidth: true
                Layout.preferredWidth: 1
                horizontalAlignment: Text.AlignLeft
                wrapMode: Text.Wrap
                text: dialog.sync.warning
                font.pixelSize: Math.round(dialog.ui * 0.86)
                color: theme.legible(theme.colors.red, theme.background)
            }
            Button {
                text: qsTr("Show details")
                flat: true
                Material.roundedScale: theme.corner
                onClicked: dialog.showDetails(dialog.sync.warning, dialog.sync.warningDetail)
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            Label {
                objectName: "syncSummary"
                Layout.fillWidth: true
                Layout.preferredWidth: 1
                horizontalAlignment: Text.AlignLeft
                elide: Text.ElideRight
                font.pixelSize: Math.round(dialog.ui * 0.86)
                color: theme.quiet(0.6, theme.background)
                text: {
                    if (dialog.sync.phase !== dialog.ready)
                        return ""
                    const parts = []
                    if (dialog.sync.sends > 0)
                        parts.push(qsTr("Sends %Ln items.", "", dialog.sync.sends))
                    if (dialog.sync.deletions > 0)
                        parts.push(dialog.sync.trash ? qsTr("Moves %Ln items to the trash.", "", dialog.sync.deletions)
                                                     : qsTr("Deletes %Ln items.", "", dialog.sync.deletions))
                    if (dialog.sync.extras > 0 && !dialog.sync.deleteExtras)
                        parts.push(qsTr("Keeps %Ln items only in %1.", "", dialog.sync.extras).arg(dialog.sync.toName))
                    if (parts.length === 0 && list.count > 0)
                        parts.push(qsTr("Nothing is ticked."))
                    return parts.join(" ")
                }
            }
            Button {
                text: qsTr("Cancel")
                flat: true
                Material.roundedScale: theme.corner
                onClicked: dialog.reject()
            }
            PrimaryButton {
                objectName: "syncButton"
                text: qsTr("Sync")
                enabled: dialog.canStart
                onClicked: dialog.submit()
            }
        }
    }
}
