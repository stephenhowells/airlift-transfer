import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// What there is to know about one item (I): its kind, size, dates,
// permissions and owner. Escape or Close puts it away.
Dialog {
    id: dialog

    readonly property int ui: Math.round(theme.textSize * 1.17)
    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    property var details: ({})
    property bool canChangePermissions: false
    signal showDetails(string message, string detail)
    signal changePermissions()

    function show(details) {
        if (details.error) {
            dialog.showDetails(details.error, details.detail ?? "")
            return
        }
        dialog.details = details
        dialog.title = details.name
        dialog.open()
    }

    // rwxr-xr-x, then the octal, as ls and chmod write them.
    function permissions(mode) {
        let text = ""
        for (let shift = 6; shift >= 0; shift -= 3) {
            text += (mode >> shift) & 4 ? "r" : "-"
            text += (mode >> shift) & 2 ? "w" : "-"
            text += (mode >> shift) & 1 ? "x" : "-"
        }
        return text + "  (" + (mode & 0o7777).toString(8).padStart(3, "0") + ")"
    }

    readonly property var rows: {
        void translator.language
        const d = dialog.details
        if (d.name === undefined)
            return []
        const rows = [{ label: qsTr("Kind"), value: d.kind }]
        if (!d.folder)
            rows.push({ label: qsTr("Size"), value: qsTr("%Ln bytes", "", d.size) })
        rows.push({ label: qsTr("Modified"), value: new Date(d.modified).toLocaleString(Qt.locale(), Locale.LongFormat) })
        if (d.linkTarget !== "")
            rows.push({ label: qsTr("Link to"), value: d.linkTarget })
        rows.push({ label: qsTr("Permissions"), value: dialog.permissions(d.mode) })
        rows.push({ label: qsTr("Owner"), value: d.owner + " · " + d.group })
        rows.push({ label: qsTr("Where"), value: d.path })
        return rows
    }

    anchors.centerIn: Overlay.overlay
    Overlay.modal: Rectangle { color: Qt.rgba(0, 0, 0, theme.light ? 0.25 : 0.55) }
    modal: true
    focus: true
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
        textFormat: Text.PlainText
        elide: Label.ElideMiddle
        padding: dialog.padding
        bottomPadding: 0
        font.pixelSize: Math.round(dialog.ui * 1.43)
        font.weight: Font.DemiBold
        background: null
    }
    onAboutToShow: closeButton.forceActiveFocus()

    ColumnLayout {
        anchors.left: parent.left
        anchors.right: parent.right
        spacing: Math.round(dialog.ui * 1.2)
        LayoutMirroring.enabled: dialog.rightToLeft
        LayoutMirroring.childrenInherit: true

        GridLayout {
            Layout.fillWidth: true
            columns: 2
            rowSpacing: Math.round(dialog.ui * 0.45)
            columnSpacing: Math.round(dialog.ui * 1.2)
            Repeater {
                model: dialog.rows
                delegate: Label {
                    required property var modelData
                    required property int index
                    Layout.row: index
                    Layout.column: 0
                    Layout.alignment: Qt.AlignTop
                    horizontalAlignment: Text.AlignLeft
                    text: modelData.label
                    color: theme.quiet(0.55, theme.background)
                }
            }
            Repeater {
                model: dialog.rows
                delegate: Label {
                    required property var modelData
                    required property int index
                    Layout.row: index
                    Layout.column: 1
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignLeft
                    textFormat: Text.PlainText
                    wrapMode: Text.WrapAnywhere
                    text: modelData.value
                    font.features: { "tnum": 1 }
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            Item { Layout.fillWidth: true }
            Button {
                objectName: "infoPermissions"
                visible: dialog.canChangePermissions
                text: qsTr("Permissions…")
                flat: true
                Material.roundedScale: theme.corner
                onClicked: dialog.changePermissions()
            }
            Button {
                id: closeButton
                text: qsTr("Close")
                flat: true
                Material.roundedScale: theme.corner
                onClicked: dialog.close()
                Keys.onReturnPressed: dialog.close()
                Keys.onEnterPressed: dialog.close()
                // P opens Permissions…, where the item allows it.
                Keys.onPressed: (event) => {
                    if (event.key === Qt.Key_P && event.modifiers === Qt.NoModifier && dialog.canChangePermissions) {
                        event.accepted = true
                        dialog.changePermissions()
                    }
                }
            }
        }
    }
}
