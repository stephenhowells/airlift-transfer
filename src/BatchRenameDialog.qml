import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// Renames several items at once (F2 with more than one selected): find and
// replace, text before and after, a number, and the case, with every name
// before and after listed as the rules are typed. A name two items would
// share, or one already in the folder, blocks the rename until it is fixed.
Dialog {
    id: dialog

    readonly property int ui: Math.round(theme.textSize * 1.17)
    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    property int side: 0
    property var names: []
    property int letterCase: 0
    // Each {from, to, changed, problem}, from backend.planRenames.
    property var rows: []
    readonly property int changes: dialog.rows.filter((row) => row.changed).length
    readonly property int problems: dialog.rows.filter((row) => row.problem !== "").length
    readonly property bool ready: dialog.changes > 0 && dialog.problems === 0

    function ask(side, names) {
        dialog.side = side
        dialog.names = names
        dialog.letterCase = 0
        for (const field of [findField, replaceField, prefixField, suffixField, numberField])
            field.text = ""
        dialog.title = qsTr("Rename %Ln items", "", names.length)
        dialog.refresh()
        dialog.open()
    }

    function rules() {
        const rules = { find: findField.text, replace: replaceField.text, letterCase: dialog.letterCase,
                        prefix: prefixField.text, suffix: suffixField.text }
        if (numberField.text !== "")
            rules.numberFrom = parseInt(numberField.text)
        return rules
    }

    function refresh() {
        dialog.rows = backend.planRenames(dialog.side, dialog.names, dialog.rules())
    }

    function submit() {
        if (!dialog.ready)
            return
        backend.batchRename(dialog.side, dialog.names, dialog.rules())
        dialog.close()
    }

    anchors.centerIn: Overlay.overlay
    Overlay.modal: Rectangle { color: Qt.rgba(0, 0, 0, theme.light ? 0.25 : 0.55) }
    modal: true
    focus: true
    padding: Math.round(ui * 1.6)
    topPadding: Math.round(ui * 1.1)
    // Fits a narrow tile; the list of names gives up its height first.
    width: Math.min(Math.round(ui * 38), (parent ? parent.width : 1280) - Math.round(ui * 2))
    height: Math.min(implicitHeight, (parent ? parent.height : 800) - Math.round(ui * 2))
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
    onAboutToShow: findField.forceActiveFocus()

    contentItem: ColumnLayout {
        spacing: Math.round(dialog.ui * 0.7)
        LayoutMirroring.enabled: dialog.rightToLeft
        LayoutMirroring.childrenInherit: true

        component RuleField: Field {
            Layout.fillWidth: true
            Layout.preferredWidth: 1
            onTextEdited: dialog.refresh()
            Keys.onReturnPressed: dialog.submit()
            Keys.onEnterPressed: dialog.submit()
        }

        RowLayout {
            spacing: Math.round(dialog.ui * 0.7)
            RuleField { id: findField; objectName: "findField"; label: qsTr("Find") }
            RuleField { id: replaceField; objectName: "replaceField"; label: qsTr("Replace with") }
        }
        RowLayout {
            spacing: Math.round(dialog.ui * 0.7)
            RuleField { id: prefixField; objectName: "prefixField"; label: qsTr("Add before") }
            RuleField { id: suffixField; objectName: "suffixField"; label: qsTr("Add after") }
            RuleField {
                id: numberField
                objectName: "numberField"
                Layout.preferredWidth: 0.7
                label: qsTr("Number from")
                validator: IntValidator { bottom: 0; top: 999999 }
                inputMethodHints: Qt.ImhDigitsOnly
            }
        }

        Flow {
            Layout.fillWidth: true
            Repeater {
                model: [qsTr("Keep case"), qsTr("lowercase"), qsTr("UPPERCASE"), qsTr("Title Case")]
                delegate: RadioButton {
                    required property string modelData
                    required property int index
                    objectName: "case" + index
                    text: modelData
                    checked: dialog.letterCase === index
                    onToggled: if (checked) { dialog.letterCase = index; dialog.refresh() }
                    Keys.onReturnPressed: dialog.submit()
                    Keys.onEnterPressed: dialog.submit()
                }
            }
        }

        // Every name, before and after; one that can't be used says why.
        ListView {
            id: list
            objectName: "renameList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: Math.round(dialog.ui * 2.2) * 2
            implicitHeight: Math.round(dialog.ui * 2.2) * Math.min(6, Math.max(2, dialog.rows.length))
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            model: dialog.rows
            ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
            delegate: Item {
                id: entry
                required property var modelData
                width: ListView.view.width
                height: Math.round(dialog.ui * (entry.modelData.problem !== "" ? 3.3 : 2.2))
                readonly property bool trouble: entry.modelData.problem !== ""

                RowLayout {
                    id: names
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.rightMargin: Math.round(dialog.ui * 0.9)
                    y: Math.round(dialog.ui * 0.5)
                    spacing: Math.round(dialog.ui * 0.6)
                    Label {
                        Layout.fillWidth: true
                        Layout.preferredWidth: 1
                        horizontalAlignment: Text.AlignLeft
                        textFormat: Text.PlainText
                        text: (dialog.rightToLeft ? "\u200F" : "\u200E") + entry.modelData.from
                        elide: Text.ElideMiddle
                        color: theme.quiet(0.6, theme.background)
                    }
                    Label {
                        text: dialog.rightToLeft ? "←" : "→"
                        color: theme.quiet(0.5, theme.background)
                    }
                    Label {
                        objectName: "renameTo"
                        Layout.fillWidth: true
                        Layout.preferredWidth: 1
                        horizontalAlignment: Text.AlignLeft
                        textFormat: Text.PlainText
                        text: (dialog.rightToLeft ? "\u200F" : "\u200E") + entry.modelData.to
                        elide: Text.ElideMiddle
                        color: entry.trouble ? theme.legible(theme.colors.red, theme.background)
                             : entry.modelData.changed ? theme.foreground : theme.quiet(0.6, theme.background)
                    }
                }
                Label {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: names.bottom
                    visible: entry.trouble
                    horizontalAlignment: Text.AlignLeft
                    elide: Text.ElideRight
                    text: entry.modelData.problem
                    font.pixelSize: Math.round(dialog.ui * 0.86)
                    color: theme.legible(theme.colors.red, theme.background)
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            Label {
                objectName: "renameSummary"
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignLeft
                elide: Text.ElideRight
                font.pixelSize: Math.round(dialog.ui * 0.86)
                color: dialog.problems > 0 ? theme.legible(theme.colors.red, theme.background) : theme.quiet(0.6, theme.background)
                text: dialog.problems > 0 ? qsTr("%Ln names can't be used.", "", dialog.problems)
                    : dialog.changes === 0 ? qsTr("Type how the names should change.")
                    : qsTr("%Ln names change.", "", dialog.changes)
            }
            Button {
                text: qsTr("Cancel")
                flat: true
                Material.roundedScale: theme.corner
                onClicked: dialog.reject()
            }
            PrimaryButton {
                objectName: "renameButton"
                text: qsTr("Rename")
                enabled: dialog.ready
                onClicked: dialog.submit()
            }
        }
    }
}
