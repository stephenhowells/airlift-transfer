import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// Asked once when the destination already has an item of that name, with
// both files' size and date: Replace, Keep both, Newer only or Skip, and
// Apply to all for the rest of the batch. Nothing is ever written over
// unasked. Escape skips it.
Dialog {
    id: dialog

    readonly property int ui: Math.round(theme.textSize * 1.17)
    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    readonly property var question: backend.transfers.question
    // ConflictChoice in transfer.h.
    readonly property int replace: 1
    readonly property int skip: 2
    readonly property int keepBoth: 3
    readonly property int newerOnly: 4
    property bool answered: false
    // How a size is written, from the strip.
    property var bytes: (size) => String(size)

    function answer(choice) {
        if (dialog.answered)
            return
        dialog.answered = true
        backend.transfers.answer(choice, applyAll.checked)
    }
    function when(ms) {
        void translator.language
        return new Date(ms).toLocaleString(Qt.locale(), Locale.ShortFormat)
    }

    Connections {
        target: backend.transfers
        function onQuestionChanged() {
            const q = backend.transfers.question
            if (q.name === undefined) {
                dialog.close()
                return
            }
            dialog.answered = false
            dialog.title = qsTr("%1 is already in %2").arg(q.name).arg(q.where)
            applyAll.checked = false
            if (!dialog.visible)
                dialog.open()
            else
                dialog.focusFirst()
        }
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
    function focusFirst() { (dialog.question.oldFolder ? keepBothButton : replaceButton).forceActiveFocus() }
    onAboutToShow: dialog.focusFirst()
    // The next question can come while this one fades out, when open()
    // doesn't take: it opens again once closed.
    onClosed: if (backend.transfers.question.name !== undefined && !dialog.answered) dialog.open()
    onRejected: dialog.answer(dialog.skip)

    ColumnLayout {
        spacing: Math.round(dialog.ui * 1.1)
        LayoutMirroring.enabled: dialog.rightToLeft
        LayoutMirroring.childrenInherit: true

        // Both files side by side, the one already there first.
        GridLayout {
            Layout.preferredWidth: Math.round(dialog.ui * 26)
            columns: 3
            columnSpacing: Math.round(dialog.ui * 1.2)
            rowSpacing: Math.round(dialog.ui * 0.35)
            Label { text: ""; Layout.preferredWidth: Math.round(dialog.ui * 6) }
            Label {
                text: qsTr("Size")
                color: theme.quiet(0.55, theme.background)
                Layout.preferredWidth: Math.round(dialog.ui * 6)
                horizontalAlignment: Text.AlignLeft
            }
            Label { text: qsTr("Modified"); color: theme.quiet(0.55, theme.background); horizontalAlignment: Text.AlignLeft }
            Label { text: qsTr("Already there"); horizontalAlignment: Text.AlignLeft }
            Label {
                objectName: "oldSize"
                text: dialog.question.oldFolder ? qsTr("Folder") : dialog.bytes(dialog.question.oldSize ?? 0)
                font.features: { "tnum": 1 }
                horizontalAlignment: Text.AlignLeft
            }
            Label { text: dialog.when(dialog.question.oldModified ?? 0); font.features: { "tnum": 1 }; horizontalAlignment: Text.AlignLeft }
            Label { text: qsTr("Being sent"); horizontalAlignment: Text.AlignLeft }
            Label {
                objectName: "newSize"
                text: dialog.bytes(dialog.question.newSize ?? 0)
                font.features: { "tnum": 1 }
                horizontalAlignment: Text.AlignLeft
            }
            Label {
                text: dialog.when(dialog.question.newModified ?? 0)
                font.features: { "tnum": 1 }
                horizontalAlignment: Text.AlignLeft
                // The newer of the two is said in words, not colour.
                font.weight: (dialog.question.newModified ?? 0) > (dialog.question.oldModified ?? 0) ? Font.DemiBold : Font.Normal
            }
        }

        CheckBox {
            id: applyAll
            objectName: "applyAll"
            Layout.leftMargin: -Math.round(dialog.ui * 0.5)
            visible: (dialog.question.others ?? 0) > 0
            text: qsTr("Do the same for the other %Ln items", "", dialog.question.others ?? 0)
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 4
            Button {
                objectName: "conflictSkip"
                text: qsTr("Skip")
                flat: true
                Material.roundedScale: theme.corner
                onClicked: dialog.answer(dialog.skip)
                Keys.onReturnPressed: clicked()
            }
            Item { Layout.fillWidth: true }
            Button {
                objectName: "conflictNewer"
                text: qsTr("Newer Only")
                flat: true
                Material.roundedScale: theme.corner
                onClicked: dialog.answer(dialog.newerOnly)
                Keys.onReturnPressed: clicked()
            }
            Button {
                id: keepBothButton
                objectName: "conflictKeepBoth"
                text: qsTr("Keep Both")
                flat: true
                Material.roundedScale: theme.corner
                onClicked: dialog.answer(dialog.keepBoth)
                Keys.onReturnPressed: clicked()
            }
            PrimaryButton {
                id: replaceButton
                objectName: "conflictReplace"
                text: qsTr("Replace")
                enabled: !(dialog.question.oldFolder ?? false)
                onClicked: dialog.answer(dialog.replace)
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
            }
        }
    }
}
