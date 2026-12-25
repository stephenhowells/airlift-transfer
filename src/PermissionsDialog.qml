import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// Who may read, change and open an item, as nine boxes and the octal
// number chmod takes; either one sets the other. The special bits (setuid,
// setgid, sticky) are kept as they were.
Dialog {
    id: dialog

    readonly property int ui: Math.round(theme.textSize * 1.17)
    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    property int side: 0
    property string name
    property bool folder: false
    property int mode: 0
    property int special: 0
    property bool busy: false
    property string error
    // The request this dialog waits on.
    property int request: -1

    function ask(side, name, mode, folder) {
        dialog.side = side
        dialog.name = name
        dialog.folder = folder
        dialog.mode = mode & 0o777
        dialog.special = mode & 0o7000
        dialog.busy = false
        dialog.error = ""
        dialog.title = qsTr("Permissions of %1").arg(backend.visibleName(name))
        octal.text = dialog.mode.toString(8).padStart(3, "0")
        dialog.open()
    }

    function setBit(bit, on) {
        dialog.mode = on ? dialog.mode | bit : dialog.mode & ~bit
        octal.text = dialog.mode.toString(8).padStart(3, "0")
        dialog.error = ""
    }

    function submit() {
        if (dialog.busy)
            return
        if (!/^[0-7]{3}$/.test(octal.text)) {
            dialog.error = qsTr("Type three digits from 0 to 7, such as 644.")
            return
        }
        dialog.busy = true
        dialog.request = backend.setPermissions(dialog.side, dialog.name, dialog.special | parseInt(octal.text, 8))
    }

    function answered(request, error) {
        if (request !== dialog.request)
            return
        dialog.busy = false
        if (error !== "")
            dialog.error = error
        else
            dialog.close()
    }

    anchors.centerIn: Overlay.overlay
    Overlay.modal: Rectangle { color: Qt.rgba(0, 0, 0, theme.light ? 0.25 : 0.55) }
    modal: true
    focus: true
    padding: Math.round(ui * 1.6)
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
    onAboutToShow: octal.forceActiveFocus()

    ColumnLayout {
        spacing: Math.round(dialog.ui * 1.0)
        LayoutMirroring.enabled: dialog.rightToLeft
        LayoutMirroring.childrenInherit: true

        GridLayout {
            columns: 4
            columnSpacing: Math.round(dialog.ui * 0.4)
            rowSpacing: 0

            Item { Layout.preferredWidth: Math.round(dialog.ui * 6) }
            Repeater {
                model: [qsTr("Read"), qsTr("Change"), dialog.folder ? qsTr("Open") : qsTr("Run")]
                delegate: Label {
                    required property string modelData
                    Layout.preferredWidth: Math.round(dialog.ui * 4.6)
                    horizontalAlignment: Text.AlignHCenter
                    text: modelData
                    color: theme.quiet(0.55, theme.background)
                }
            }

            Repeater {
                model: 9
                delegate: Item {
                    id: cell
                    required property int index
                    readonly property int who: Math.floor(cell.index / 3)
                    readonly property int what: cell.index % 3
                    readonly property int bit: (4 >> cell.what) << (3 * (2 - cell.who))
                    Layout.row: cell.who + 1
                    Layout.column: cell.what + 1
                    Layout.alignment: Qt.AlignHCenter
                    implicitWidth: box.implicitWidth
                    implicitHeight: box.implicitHeight
                    CheckBox {
                        id: box
                        objectName: "permission" + cell.index
                        checked: (dialog.mode & cell.bit) !== 0
                        onToggled: dialog.setBit(cell.bit, checked)
                        Accessible.name: [qsTr("Owner"), qsTr("Group"), qsTr("Everyone")][cell.who] + " "
                                         + [qsTr("Read"), qsTr("Change"), dialog.folder ? qsTr("Open") : qsTr("Run")][cell.what]
                        Keys.onReturnPressed: dialog.submit()
                        Keys.onEnterPressed: dialog.submit()
                    }
                }
            }
            Repeater {
                model: [qsTr("Owner"), qsTr("Group"), qsTr("Everyone")]
                delegate: Label {
                    required property string modelData
                    required property int index
                    Layout.row: index + 1
                    Layout.column: 0
                    horizontalAlignment: Text.AlignLeft
                    text: modelData
                }
            }
        }

        Field {
            id: octal
            objectName: "octalField"
            Layout.fillWidth: true
            label: qsTr("As a number")
            inputMethodHints: Qt.ImhDigitsOnly
            validator: RegularExpressionValidator { regularExpression: /[0-7]{0,3}/ }
            enabled: !dialog.busy
            font.features: { "tnum": 1 }
            onTextEdited: {
                dialog.error = ""
                if (/^[0-7]{3}$/.test(text))
                    dialog.mode = parseInt(text, 8)
            }
            onAccepted: dialog.submit()
        }

        Label {
            Layout.fillWidth: true
            Layout.preferredWidth: Math.round(dialog.ui * 20)
            visible: dialog.error !== ""
            textFormat: Text.PlainText
            text: dialog.error
            wrapMode: Text.Wrap
            horizontalAlignment: Text.AlignLeft
            color: theme.legible(theme.colors.red, theme.background)
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            Item { Layout.fillWidth: true }
            Button {
                text: qsTr("Cancel")
                flat: true
                Material.roundedScale: theme.corner
                onClicked: dialog.reject()
            }
            PrimaryButton {
                objectName: "permissionsButton"
                text: qsTr("Change")
                enabled: !dialog.busy
                onClicked: dialog.submit()
            }
        }
    }
}
