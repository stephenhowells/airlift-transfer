import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// The new-server form (N), and the same form to change one. Only the
// address is needed: a host from ~/.ssh/config brings its own user, port
// and keys. A password typed here goes to the keyring, never to a file.
Dialog {
    id: dialog

    readonly property int ui: Math.round(theme.textSize * 1.17)
    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    // Empty for a new server.
    property string serverId
    property int signIn: 0
    property string error
    // Hosts from ~/.ssh/config, read when the form opens.
    property var hosts: []
    readonly property var matches: {
        const typed = host.text.trim().toLowerCase()
        if (!host.activeFocus || dialog.hosts.indexOf(host.text.trim()) >= 0)
            return []
        return dialog.hosts.filter((alias) => alias.toLowerCase().indexOf(typed) >= 0).slice(0, 5)
    }
    property int match: -1
    signal saved(string id, bool added)

    function create() {
        dialog.load({ id: "", name: "", folder: "", host: "", port: "", user: "", signIn: 0, keyFile: "", path: "" })
    }

    function edit(id) {
        dialog.load(backend.serverForm(id))
    }

    function load(form) {
        dialog.serverId = form.id
        dialog.title = form.id === "" ? qsTr("New Server") : qsTr("Edit Server")
        name.text = form.name
        folder.text = form.folder
        host.text = form.host
        port.text = form.port
        user.text = form.user
        dialog.signIn = form.signIn
        keyFile.text = form.keyFile
        password.text = ""
        path.text = form.path
        dialog.error = ""
        dialog.match = -1
        dialog.hosts = backend.sshHosts()
        dialog.open()
    }

    function chooseHost(alias) {
        host.text = alias
        dialog.match = -1
    }

    function submit() {
        const answer = backend.saveServer({
            id: dialog.serverId, name: name.text, folder: folder.text, host: host.text, port: port.text,
            user: user.text, signIn: dialog.signIn, keyFile: keyFile.text, password: password.text, path: path.text
        })
        if (answer.problem) {
            dialog.error = answer.problem
            return
        }
        const added = dialog.serverId === ""
        password.text = ""
        dialog.close()
        dialog.saved(answer.id, added)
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
        elide: Label.ElideRight
        padding: dialog.padding
        bottomPadding: 0
        font.pixelSize: Math.round(dialog.ui * 1.43)
        font.weight: Font.DemiBold
        background: null
    }
    onAboutToShow: host.forceActiveFocus()
    // Nothing typed stays behind, a password least of all.
    onClosed: password.text = ""

    ColumnLayout {
        spacing: Math.round(dialog.ui * 0.9)
        LayoutMirroring.enabled: dialog.rightToLeft
        LayoutMirroring.childrenInherit: true

        Field {
            id: host
            objectName: "serverHost"
            Layout.fillWidth: true
            Layout.preferredWidth: Math.round(dialog.ui * 26)
            label: qsTr("Address, or a host from your SSH config")
            inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText | Qt.ImhUrlCharactersOnly
            onAccepted: dialog.match >= 0 ? dialog.chooseHost(dialog.matches[dialog.match]) : dialog.submit()
            onTextEdited: { dialog.error = ""; dialog.match = -1 }
            Keys.onDownPressed: dialog.match = Math.min(dialog.match + 1, dialog.matches.length - 1)
            Keys.onUpPressed: dialog.match = Math.max(dialog.match - 1, -1)
        }

        // Hosts from ~/.ssh/config that match what is typed.
        Column {
            Layout.fillWidth: true
            Layout.topMargin: -Math.round(dialog.ui * 0.5)
            visible: dialog.matches.length > 0
            Repeater {
                model: dialog.matches
                delegate: Item {
                    id: suggestion
                    required property string modelData
                    required property int index
                    width: parent.width
                    height: Math.round(dialog.ui * 2)
                    RowHighlight {
                        anchors.fill: parent
                        on: suggestion.index === dialog.match || pick.hovered
                    }
                    LineIcon {
                        id: hostIcon
                        anchors.left: parent.left
                        anchors.leftMargin: Math.round(dialog.ui * 0.6)
                        anchors.verticalCenter: parent.verticalCenter
                        width: Math.round(dialog.ui * 1.05)
                        height: width
                        name: "server"
                        color: theme.quiet(0.55, theme.background, 3)
                    }
                    Label {
                        anchors.left: hostIcon.right
                        anchors.leftMargin: Math.round(dialog.ui * 0.6)
                        anchors.verticalCenter: parent.verticalCenter
                        textFormat: Text.PlainText
                        text: suggestion.modelData
                    }
                    HoverHandler { id: pick; cursorShape: Qt.PointingHandCursor }
                    TapHandler { onTapped: dialog.chooseHost(suggestion.modelData) }
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: Math.round(dialog.ui * 0.8)
            Field {
                id: user
                objectName: "serverUser"
                Layout.fillWidth: true
                label: qsTr("User")
                inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
                onAccepted: dialog.submit()
            }
            Field {
                id: port
                objectName: "serverPort"
                Layout.preferredWidth: Math.round(dialog.ui * 6)
                label: qsTr("Port")
                inputMethodHints: Qt.ImhDigitsOnly
                validator: IntValidator { bottom: 1; top: 65535 }
                onAccepted: dialog.submit()
            }
        }

        Label {
            Layout.topMargin: Math.round(dialog.ui * 0.2)
            horizontalAlignment: Text.AlignLeft
            text: qsTr("Sign in with")
            color: theme.quiet(0.55, theme.background)
        }
        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: -Math.round(dialog.ui * 0.6)
            spacing: 0
            Repeater {
                model: [qsTr("SSH agent or keys"), qsTr("Key file"), qsTr("Password")]
                delegate: RadioButton {
                    required property string modelData
                    required property int index
                    objectName: "signIn" + index
                    text: modelData
                    checked: dialog.signIn === index
                    onToggled: if (checked) dialog.signIn = index
                    Keys.onReturnPressed: dialog.submit()
                    Keys.onEnterPressed: dialog.submit()
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            visible: dialog.signIn === 1
            spacing: Math.round(dialog.ui * 0.8)
            Field {
                id: keyFile
                objectName: "serverKeyFile"
                Layout.fillWidth: true
                label: qsTr("Key file")
                inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
                onAccepted: dialog.submit()
            }
            Button {
                text: qsTr("Choose…")
                flat: true
                Material.roundedScale: theme.corner
                onClicked: backend.chooseKeyFile()
            }
            Connections {
                target: backend
                function onKeyFileChosen(path) { if (dialog.visible) keyFile.text = path }
            }
        }

        Field {
            id: password
            objectName: "serverPassword"
            Layout.fillWidth: true
            visible: dialog.signIn === 2
            label: dialog.serverId === "" ? qsTr("Password, kept in your keyring") : qsTr("New password, or empty to keep the saved one")
            echoMode: TextInput.Password
            inputMethodHints: Qt.ImhSensitiveData | Qt.ImhNoPredictiveText
            onAccepted: dialog.submit()
        }

        Field {
            id: name
            objectName: "serverName"
            Layout.fillWidth: true
            Layout.topMargin: Math.round(dialog.ui * 0.3)
            label: qsTr("Name in the sidebar")
            placeholderText: host.text.trim()
            onAccepted: dialog.submit()
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: Math.round(dialog.ui * 0.8)
            Field {
                id: path
                objectName: "serverPath"
                Layout.fillWidth: true
                label: qsTr("Start in")
                placeholderText: activeFocus ? qsTr("Your home folder there") : ""
                inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
                onAccepted: dialog.submit()
            }
            Field {
                id: folder
                objectName: "serverFolder"
                Layout.preferredWidth: Math.round(dialog.ui * 10)
                label: qsTr("Sidebar folder")
                onAccepted: dialog.submit()
            }
        }

        Label {
            Layout.fillWidth: true
            visible: dialog.error !== ""
            textFormat: Text.PlainText
            text: dialog.error
            wrapMode: Text.Wrap
            horizontalAlignment: Text.AlignLeft
            color: theme.legible(theme.colors.red, theme.background)
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: Math.round(dialog.ui * 0.3)
            spacing: 8
            Item { Layout.fillWidth: true }
            Button {
                text: qsTr("Cancel")
                flat: true
                Material.roundedScale: theme.corner
                onClicked: dialog.reject()
            }
            PrimaryButton {
                objectName: "serverSave"
                text: dialog.serverId === "" ? qsTr("Add Server") : qsTr("Save")
                enabled: host.text.trim() !== ""
                onClicked: dialog.submit()
            }
        }
    }
}
