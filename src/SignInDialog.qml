import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// What a server asks while it signs in, one question at a time: whether to
// trust a new host key, or a password, passphrase or code. It answers the
// Prompter and forgets what was typed.
Dialog {
    id: dialog

    readonly property int ui: Math.round(theme.textSize * 1.17)
    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    readonly property var question: backend.prompter.current
    readonly property bool hostKey: dialog.question.kind === "hostKey"
    property int answering: -1

    function answer(accepted) {
        if (dialog.answering < 0)
            return
        const values = []
        for (let i = 0; i < fields.count; ++i)
            values.push(fields.itemAt(i).text)
        const id = dialog.answering
        dialog.answering = -1
        for (let i = 0; i < fields.count; ++i)
            fields.itemAt(i).text = ""
        backend.prompter.answer(id, accepted, values, remember.checked)
    }

    // A new question opens it; none left closes it.
    Connections {
        target: backend.prompter
        function onCurrentChanged() {
            const q = backend.prompter.current
            if (q.id === undefined) {
                dialog.answering = -1
                dialog.close()
                return
            }
            dialog.answering = q.id
            dialog.title = q.title
            remember.checked = true
            if (dialog.visible)
                dialog.focusFirst()
            else
                dialog.open()
        }
    }

    function focusFirst() {
        if (fields.count > 0)
            fields.itemAt(0).forceActiveFocus()
        else
            trustButton.forceActiveFocus()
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
    onAboutToShow: dialog.focusFirst()
    // Answered while it was still opening: close() then didn't take.
    onOpened: if (backend.prompter.current.id === undefined) dialog.close()
    // Asked again while it was still closing (a password right after a
    // certificate was trusted): open() then didn't take.
    onClosed: if (backend.prompter.current.id !== undefined) dialog.open()
    // Escape, or closing it, declines.
    onRejected: dialog.answer(false)

    ColumnLayout {
        spacing: Math.round(dialog.ui * 1.1)
        LayoutMirroring.enabled: dialog.rightToLeft
        LayoutMirroring.childrenInherit: true

        Label {
            Layout.fillWidth: true
            // Wide enough for a SHA-256 fingerprint on one line.
            Layout.preferredWidth: Math.round(dialog.ui * (dialog.hostKey ? 30 : 24))
            visible: text !== ""
            textFormat: Text.PlainText
            text: dialog.question.message ?? ""
            wrapMode: Text.Wrap
            horizontalAlignment: Text.AlignLeft
            color: theme.quiet(0.75, theme.background)
        }

        // The key's type and SHA-256 fingerprint, as ssh-keygen -l shows it.
        Rectangle {
            Layout.fillWidth: true
            visible: dialog.hostKey
            implicitHeight: fingerprint.implicitHeight + Math.round(dialog.ui * 1.2)
            radius: theme.corner
            color: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.05)
            Label {
                id: fingerprint
                objectName: "fingerprint"
                anchors.fill: parent
                anchors.margins: Math.round(dialog.ui * 0.6)
                verticalAlignment: Text.AlignVCenter
                horizontalAlignment: Text.AlignLeft
                textFormat: Text.PlainText
                // The key type above its fingerprint, so the hash never breaks.
                text: (dialog.question.fingerprint ?? "").replace(" ", "\n")
                wrapMode: Text.WrapAnywhere
                font.family: "monospace"
                font.pixelSize: Math.round(dialog.ui * 0.9)
            }
        }

        Repeater {
            id: fields
            model: dialog.hostKey ? [] : (dialog.question.fields ?? [])
            delegate: Field {
                required property var modelData
                required property int index
                objectName: "signInField" + index
                Layout.fillWidth: true
                Layout.preferredWidth: Math.round(dialog.ui * 24)
                label: modelData.label
                echoMode: modelData.hidden ? TextInput.Password : TextInput.Normal
                inputMethodHints: modelData.hidden ? Qt.ImhSensitiveData | Qt.ImhNoPredictiveText : Qt.ImhNoPredictiveText
                onAccepted: {
                    if (index + 1 < fields.count)
                        fields.itemAt(index + 1).forceActiveFocus()
                    else
                        dialog.answer(true)
                }
            }
        }

        CheckBox {
            id: remember
            objectName: "remember"
            Layout.leftMargin: -Math.round(dialog.ui * 0.5)
            visible: !dialog.hostKey && dialog.question.remember === true
            text: qsTr("Remember in my keyring")
            Keys.onReturnPressed: dialog.answer(true)
            Keys.onEnterPressed: dialog.answer(true)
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
                id: trustButton
                objectName: "signInButton"
                text: dialog.hostKey ? qsTr("Trust and Connect") : (dialog.question.action || qsTr("Sign In"))
                onClicked: dialog.answer(true)
                Keys.onReturnPressed: dialog.answer(true)
                Keys.onEnterPressed: dialog.answer(true)
            }
        }
    }
}
