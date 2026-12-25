import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// What went wrong, in plain words, with the system's own message below it
// to copy for a bug report or a search.
Dialog {
    id: dialog

    readonly property int ui: Math.round(theme.textSize * 1.17)
    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    property string message
    property string detail

    function show(message, detail) {
        dialog.message = message
        dialog.detail = detail
        dialog.open()
    }

    anchors.centerIn: Overlay.overlay
    Overlay.modal: Rectangle { color: Qt.rgba(0, 0, 0, theme.light ? 0.25 : 0.55) }
    modal: true
    focus: true
    title: qsTr("Details")
    padding: Math.round(ui * 1.6)
    width: Math.min(Math.round(ui * 30), (parent ? parent.width : 800) - ui * 2)
    Material.roundedScale: theme.corner
    background: Rectangle {
        color: theme.background
        border.color: theme.colors.selection
        radius: theme.corner
    }
    header: Label {
        text: dialog.title
        elide: Label.ElideRight
        padding: dialog.padding
        bottomPadding: 0
        font.pixelSize: Math.round(dialog.ui * 1.43)
        font.weight: Font.DemiBold
        background: null
    }
    onOpened: closeButton.forceActiveFocus()

    ColumnLayout {
        anchors.left: parent.left
        anchors.right: parent.right
        spacing: Math.round(dialog.ui * 1.2)
        LayoutMirroring.enabled: dialog.rightToLeft
        LayoutMirroring.childrenInherit: true

        Label {
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignLeft
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            text: dialog.message
        }
        Label {
            objectName: "detailText"
            Layout.fillWidth: true
            visible: dialog.detail !== ""
            horizontalAlignment: Text.AlignLeft
            textFormat: Text.PlainText
            wrapMode: Text.WrapAnywhere
            text: dialog.detail
            font.pixelSize: Math.round(dialog.ui * 0.86)
            color: theme.quiet(0.62, theme.background)
        }
        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            Item { Layout.fillWidth: true }
            Button {
                text: qsTr("Copy")
                flat: true
                visible: dialog.detail !== ""
                Material.roundedScale: theme.corner
                onClicked: backend.copyText(dialog.message + "\n" + dialog.detail)
            }
            Button {
                id: closeButton
                text: qsTr("Close")
                flat: true
                Material.roundedScale: theme.corner
                onClicked: dialog.close()
                Keys.onReturnPressed: dialog.close()
                Keys.onEnterPressed: dialog.close()
            }
        }
    }
}
