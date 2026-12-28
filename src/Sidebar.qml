import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// Places, the folders pinned here (Home and Downloads to start with), then
// servers, under Servers or a folder of their own. What the keyboard's pane
// shows is marked, at the reduced strength of a pane without the keyboard,
// as Paper's sidebar marks its source; a server that is connected has one
// quiet dot.
Rectangle {
    id: bar

    // What the keyboard's pane shows: "" and a path for this computer, or
    // a server's id.
    property string currentSource
    property string currentPath
    readonly property alias optionsButton: options
    signal placeChosen(string path)
    signal serverChosen(string id)
    // `at`: the row, when the keyboard asked; otherwise at the pointer.
    signal placeMenuRequested(string path, var at)
    signal serverMenuRequested(string id, var at)
    signal addServerRequested()
    signal optionsRequested()

    readonly property int ui: Math.round(theme.textSize * 1.17)
    readonly property color fg: theme.foreground
    readonly property color muted: theme.quiet(0.5, bar.color)
    readonly property color selection: theme.selection

    // A shade off the window, so the column reads as a margin, not a panel.
    color: Qt.tint(theme.background, Qt.rgba(fg.r, fg.g, fg.b, 0.03))
    clip: true

    ListView {
        id: list
        objectName: "placeList"
        anchors.fill: parent
        anchors.topMargin: Math.round(bar.ui * 0.6)
        anchors.bottomMargin: statusRow.height
        anchors.leftMargin: 10
        anchors.rightMargin: 10
        model: backend.sidebarItems
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

        section.property: "section"
        section.criteria: ViewSection.FullString
        section.delegate: Label {
            required property string section
            width: ListView.view.width
            height: Math.round(implicitHeight + bar.ui * 1.95)
            topPadding: Math.round(bar.ui * 1.0)
            leftPadding: 10
            rightPadding: 10
            verticalAlignment: Text.AlignVCenter
            horizontalAlignment: Text.AlignLeft
            textFormat: Text.PlainText
            elide: Text.ElideRight
            text: section
            font.pixelSize: Math.round(bar.ui * 0.78)
            font.weight: Font.DemiBold
            // Tracking pulls a joined script's letters apart.
            font.letterSpacing: /[֐-ࣿיִ-ﻼ]/.test(text) ? 0 : 0.9
            font.capitalization: Font.AllUppercase
            color: theme.quiet(0.5, bar.color)
        }

        delegate: Item {
            id: row
            required property var modelData
            required property int index
            readonly property bool server: row.modelData.kind === "server"
            readonly property bool current: row.server ? row.modelData.id === bar.currentSource
                                                       : bar.currentSource === "" && row.modelData.path === bar.currentPath
            readonly property color surface: row.current ? Qt.rgba(bar.selection.r, bar.selection.g, bar.selection.b, 0.55) : bar.color

            width: ListView.view.width
            height: Math.round(label.implicitHeight + bar.ui * 0.95)
            Accessible.role: Accessible.ListItem
            Accessible.name: row.server && row.modelData.connected === true ? qsTr("%1, connected").arg(row.modelData.name) : row.modelData.name
            Accessible.selected: row.current

            Rectangle {
                anchors.fill: parent
                radius: theme.corner
                // Clear is a clear copy of the selection's colour: "transparent" is
                // clear black, and a fade from it to a light grey passes through a dark one.
                color: row.current ? row.surface
                     : hover.hovered ? Qt.rgba(bar.fg.r, bar.fg.g, bar.fg.b, 0.05)
                     : Qt.rgba(bar.selection.r, bar.selection.g, bar.selection.b, 0)
                Behavior on color { ColorAnimation { duration: 90 } }
            }

            LineIcon {
                anchors.left: parent.left
                anchors.leftMargin: 10
                anchors.verticalCenter: label.verticalCenter
                width: Math.round(bar.ui * 1.15)
                height: width
                name: row.modelData.icon
                color: row.current ? theme.accent : theme.quiet(0.55, row.surface, 3)
            }

            Label {
                id: label
                anchors.left: parent.left
                anchors.right: dot.visible ? dot.left : parent.right
                anchors.leftMargin: Math.round(10 + bar.ui * 1.15 + bar.ui * 0.65)
                anchors.rightMargin: 10
                anchors.verticalCenter: parent.verticalCenter
                horizontalAlignment: Text.AlignLeft
                textFormat: Text.PlainText
                text: row.modelData.name
                elide: Text.ElideMiddle
                color: row.current ? bar.fg : theme.quiet(0.8, row.surface)
            }

            // Connected: one quiet dot, never the accent, which means focus.
            Rectangle {
                id: dot
                objectName: "connectedDot"
                visible: row.server && row.modelData.connected === true
                anchors.right: parent.right
                anchors.rightMargin: 12
                anchors.verticalCenter: parent.verticalCenter
                width: Math.round(bar.ui * 0.42)
                height: width
                radius: width / 2
                color: theme.quiet(0.55, row.surface, 3)
            }

            HoverHandler { id: hover }
            TapHandler {
                acceptedButtons: Qt.LeftButton | Qt.RightButton
                onTapped: (point, button) => {
                    if (button === Qt.LeftButton)
                        row.server ? bar.serverChosen(row.modelData.id) : bar.placeChosen(row.modelData.path)
                    else
                        row.server ? bar.serverMenuRequested(row.modelData.id, null) : bar.placeMenuRequested(row.modelData.path, null)
                }
            }
        }
    }

    WheelScroll { flickable: list }

    // + adds a server, ⋯ opens the menu, at the foot of the column.
    RowLayout {
        id: statusRow
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.leftMargin: 8
        anchors.rightMargin: 8
        height: Math.round(bar.ui * 3)
        spacing: 4

        ToolButton {
            objectName: "addServerButton"
            Material.foreground: bar.muted
            Material.roundedScale: theme.corner
            focusPolicy: Qt.NoFocus
            Accessible.name: qsTr("New Server")
            onClicked: bar.addServerRequested()
            contentItem: Item {
                implicitWidth: Math.round(bar.ui * 1.3)
                implicitHeight: implicitWidth
                LineIcon {
                    anchors.centerIn: parent
                    width: Math.round(bar.ui * 1.15)
                    height: width
                    name: "plus"
                    color: bar.muted
                }
            }
        }

        Item { Layout.fillWidth: true }

        ToolButton {
            id: options
            objectName: "optionsButton"
            text: "⋯"
            font.pixelSize: Math.round(bar.ui * 1.3)
            Material.foreground: bar.muted
            Material.roundedScale: theme.corner
            focusPolicy: Qt.NoFocus
            Accessible.name: qsTr("Menu")
            onClicked: bar.optionsRequested()
        }
    }

    // The line between the sidebar and the panes.
    Rectangle {
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        width: 1
        color: Qt.rgba(bar.fg.r, bar.fg.g, bar.fg.b, 0.07)
    }
}
