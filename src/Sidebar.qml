import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// Places: the folders pinned here, Home and Downloads to start with. The
// place the keyboard's pane shows is marked, at the reduced strength of a
// pane without the keyboard, as Paper's sidebar marks its source.
Rectangle {
    id: bar

    property string currentPath
    readonly property alias optionsButton: options
    signal placeChosen(string path)
    // `at`: the row, when the keyboard asked; otherwise at the pointer.
    signal placeMenuRequested(string path, var at)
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
        anchors.topMargin: bar.ui * 1.6
        anchors.bottomMargin: statusRow.height
        anchors.leftMargin: 10
        anchors.rightMargin: 10
        model: backend.places
        boundsBehavior: Flickable.StopAtBounds
        interactive: false
        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

        header: Label {
            width: ListView.view.width
            height: Math.round(implicitHeight + bar.ui * 0.95)
            leftPadding: 10
            verticalAlignment: Text.AlignVCenter
            horizontalAlignment: Text.AlignLeft
            text: qsTr("Places")
            font.pixelSize: Math.round(bar.ui * 0.78)
            font.weight: Font.DemiBold
            // Tracking pulls a joined script's letters apart.
            font.letterSpacing: /[֐-ࣿיִ-ﻼ]/.test(text) ? 0 : 0.9
            font.capitalization: Font.AllUppercase
            color: theme.quiet(0.5, bar.color)
        }

        delegate: Item {
            id: row
            required property var modelData
            required property int index
            readonly property bool current: row.modelData.path === bar.currentPath
            readonly property color surface: row.current ? Qt.rgba(bar.selection.r, bar.selection.g, bar.selection.b, 0.55) : bar.color

            width: ListView.view.width
            height: Math.round(label.implicitHeight + bar.ui * 0.95)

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
                anchors.right: parent.right
                anchors.leftMargin: Math.round(10 + bar.ui * 1.15 + bar.ui * 0.65)
                anchors.rightMargin: 10
                anchors.verticalCenter: parent.verticalCenter
                horizontalAlignment: Text.AlignLeft
                textFormat: Text.PlainText
                text: row.modelData.name
                elide: Text.ElideMiddle
                color: row.current ? bar.fg : theme.quiet(0.8, row.surface)
            }

            HoverHandler { id: hover }
            TapHandler {
                acceptedButtons: Qt.LeftButton | Qt.RightButton
                onTapped: (point, button) => {
                    if (button === Qt.LeftButton)
                        bar.placeChosen(row.modelData.path)
                    else
                        bar.placeMenuRequested(row.modelData.path, null)
                }
            }
        }
    }

    WheelScroll { flickable: list }

    // The one menu, at the foot of the column.
    RowLayout {
        id: statusRow
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.leftMargin: 8
        anchors.rightMargin: 8
        height: Math.round(bar.ui * 3)
        spacing: 4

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
