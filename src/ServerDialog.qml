import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// The new-server form (N), and the same form to change one: SFTP, Amazon S3
// (or a service like it) or Cloudflare R2, each with its own fields. For
// SFTP only the address is needed: a host from ~/.ssh/config brings its own
// user, port and keys. A password, secret key or session token typed here
// goes to the keyring, never to a file.
Dialog {
    id: dialog

    readonly property int ui: Math.round(theme.textSize * 1.17)
    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    // Empty for a new server.
    property string serverId
    // 0 SFTP, 1 S3, 2 R2, as the server is kept.
    property int protocol: 0
    property int signIn: 0
    property string jurisdiction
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
        dialog.load({ id: "", protocol: 0, name: "", folder: "", host: "", port: "", user: "", signIn: 0, keyFile: "", path: "",
                      accessKey: "", region: "", endpoint: "", bucket: "", pathStyle: false, account: "", jurisdiction: "",
                      publicUrl: "" })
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
        dialog.protocol = form.protocol
        accessKey.text = form.accessKey
        secret.text = ""
        sessionToken.text = ""
        region.text = form.region
        endpoint.text = form.endpoint
        bucket.text = form.bucket
        pathStyle.checked = form.pathStyle
        account.text = form.account
        dialog.jurisdiction = form.jurisdiction
        publicUrl.text = form.publicUrl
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
        if (!saveButton.enabled)
            return
        const answer = backend.saveServer({
            id: dialog.serverId, protocol: dialog.protocol, name: name.text, folder: folder.text, host: host.text,
            port: port.text, user: user.text, signIn: dialog.signIn, keyFile: keyFile.text, password: password.text,
            path: path.text, accessKey: accessKey.text, secret: secret.text, token: sessionToken.text, region: region.text,
            endpoint: endpoint.text, bucket: bucket.text, pathStyle: pathStyle.checked, account: account.text,
            jurisdiction: dialog.jurisdiction, publicUrl: publicUrl.text
        })
        if (answer.problem) {
            dialog.error = answer.problem
            return
        }
        const added = dialog.serverId === ""
        dialog.forget()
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
    function forget() {
        password.text = ""
        secret.text = ""
        sessionToken.text = ""
    }
    function focusFirst() {
        (dialog.protocol === 0 ? host : dialog.protocol === 1 ? accessKey : account).forceActiveFocus()
    }
    onProtocolChanged: { dialog.error = ""; if (dialog.visible) dialog.focusFirst() }
    onAboutToShow: dialog.focusFirst()
    // Nothing typed stays behind, a secret least of all.
    onClosed: dialog.forget()

    ColumnLayout {
        spacing: Math.round(dialog.ui * 0.9)
        LayoutMirroring.enabled: dialog.rightToLeft
        LayoutMirroring.childrenInherit: true

        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: -Math.round(dialog.ui * 0.4)
            spacing: 0
            Repeater {
                model: [qsTr("SFTP"), qsTr("Amazon S3 or compatible"), qsTr("Cloudflare R2")]
                delegate: RadioButton {
                    required property string modelData
                    required property int index
                    objectName: "protocol" + index
                    text: modelData
                    checked: dialog.protocol === index
                    onToggled: if (checked) dialog.protocol = index
                    Keys.onReturnPressed: dialog.submit()
                    Keys.onEnterPressed: dialog.submit()
                }
            }
        }

        Field {
            id: host
            visible: dialog.protocol === 0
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
            visible: dialog.protocol === 0 && dialog.matches.length > 0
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
            visible: dialog.protocol === 0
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
            visible: dialog.protocol === 0
            horizontalAlignment: Text.AlignLeft
            text: qsTr("Sign in with")
            color: theme.quiet(0.55, theme.background)
        }
        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: -Math.round(dialog.ui * 0.6)
            visible: dialog.protocol === 0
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
            visible: dialog.protocol === 0 && dialog.signIn === 1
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
            visible: dialog.protocol === 0 && dialog.signIn === 2
            label: dialog.serverId === "" ? qsTr("Password, kept in your keyring") : qsTr("New password, or empty to keep the saved one")
            echoMode: TextInput.Password
            inputMethodHints: Qt.ImhSensitiveData | Qt.ImhNoPredictiveText
            onAccepted: dialog.submit()
        }

        // R2: the account, from the dashboard, or its S3 API address pasted
        // whole, which says the jurisdiction (and maybe the bucket) too.
        Field {
            id: account
            objectName: "serverAccount"
            Layout.fillWidth: true
            Layout.preferredWidth: Math.round(dialog.ui * 26)
            visible: dialog.protocol === 2
            label: qsTr("Account ID, or the S3 API address")
            inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
            onAccepted: dialog.submit()
            onTextEdited: dialog.error = ""
        }
        Label {
            Layout.topMargin: Math.round(dialog.ui * 0.2)
            visible: dialog.protocol === 2
            horizontalAlignment: Text.AlignLeft
            text: qsTr("Jurisdiction")
            color: theme.quiet(0.55, theme.background)
        }
        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: -Math.round(dialog.ui * 0.6)
            visible: dialog.protocol === 2
            spacing: 0
            Repeater {
                model: [["", qsTr("Default")], ["eu", qsTr("EU")], ["us", qsTr("US")], ["fedramp", qsTr("FedRAMP")]]
                delegate: RadioButton {
                    required property var modelData
                    objectName: "jurisdiction-" + (modelData[0] || "default")
                    text: modelData[1]
                    checked: dialog.jurisdiction === modelData[0]
                    onToggled: if (checked) dialog.jurisdiction = modelData[0]
                    Keys.onReturnPressed: dialog.submit()
                    Keys.onEnterPressed: dialog.submit()
                }
            }
        }

        Field {
            id: accessKey
            objectName: "serverAccessKey"
            Layout.fillWidth: true
            Layout.preferredWidth: Math.round(dialog.ui * 26)
            visible: dialog.protocol !== 0
            label: qsTr("Access key ID")
            inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
            onAccepted: dialog.submit()
            onTextEdited: dialog.error = ""
        }
        Field {
            id: secret
            objectName: "serverSecret"
            Layout.fillWidth: true
            visible: dialog.protocol !== 0
            label: dialog.serverId === "" ? qsTr("Secret access key, kept in your keyring")
                                          : qsTr("New secret access key, or empty to keep the saved one")
            echoMode: TextInput.Password
            inputMethodHints: Qt.ImhSensitiveData | Qt.ImhNoPredictiveText
            onAccepted: dialog.submit()
        }
        Field {
            id: sessionToken
            objectName: "serverToken"
            Layout.fillWidth: true
            visible: dialog.protocol === 1
            label: qsTr("Session token, if the key has one")
            echoMode: TextInput.Password
            inputMethodHints: Qt.ImhSensitiveData | Qt.ImhNoPredictiveText
            onAccepted: dialog.submit()
        }
        RowLayout {
            Layout.fillWidth: true
            visible: dialog.protocol === 1
            spacing: Math.round(dialog.ui * 0.8)
            Field {
                id: endpoint
                objectName: "serverEndpoint"
                Layout.fillWidth: true
                label: qsTr("Service address")
                placeholderText: activeFocus ? qsTr("Empty for Amazon S3") : ""
                inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText | Qt.ImhUrlCharactersOnly
                onAccepted: dialog.submit()
            }
            Field {
                id: region
                objectName: "serverRegion"
                Layout.preferredWidth: Math.round(dialog.ui * 9)
                label: qsTr("Region")
                placeholderText: activeFocus ? "us-east-1" : ""
                inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
                onAccepted: dialog.submit()
            }
        }
        Field {
            id: bucket
            objectName: "serverBucket"
            Layout.fillWidth: true
            visible: dialog.protocol !== 0
            label: qsTr("Bucket")
            placeholderText: activeFocus ? qsTr("Empty to list every bucket the key can see") : ""
            inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
            onAccepted: dialog.submit()
        }
        CheckBox {
            id: pathStyle
            objectName: "serverPathStyle"
            Layout.topMargin: -Math.round(dialog.ui * 0.5)
            visible: dialog.protocol === 1 && endpoint.text.trim() !== ""
            text: qsTr("Bucket in the path (MinIO and most local services)")
        }
        Field {
            id: publicUrl
            objectName: "serverPublicUrl"
            Layout.fillWidth: true
            visible: dialog.protocol === 2
            label: qsTr("Public address, for Copy Link")
            placeholderText: activeFocus ? qsTr("Empty for links that expire") : ""
            inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText | Qt.ImhUrlCharactersOnly
            onAccepted: dialog.submit()
        }

        Field {
            id: name
            objectName: "serverName"
            Layout.fillWidth: true
            Layout.topMargin: Math.round(dialog.ui * 0.3)
            label: qsTr("Name in the sidebar")
            placeholderText: dialog.protocol === 0 ? host.text.trim()
                           : bucket.text.trim() !== "" ? bucket.text.trim()
                           : dialog.protocol === 2 ? "R2" : qsTr("Amazon S3")
            onAccepted: dialog.submit()
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: Math.round(dialog.ui * 0.8)
            Field {
                id: path
                objectName: "serverPath"
                Layout.fillWidth: true
                visible: dialog.protocol === 0
                label: qsTr("Start in")
                placeholderText: activeFocus ? qsTr("Your home folder there") : ""
                inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
                onAccepted: dialog.submit()
            }
            Field {
                id: folder
                objectName: "serverFolder"
                Layout.fillWidth: !path.visible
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
                id: saveButton
                objectName: "serverSave"
                text: dialog.serverId === "" ? qsTr("Add Server") : qsTr("Save")
                enabled: dialog.protocol === 0 ? host.text.trim() !== ""
                       : accessKey.text.trim() !== "" && (dialog.protocol === 1 || account.text.trim() !== "")
                onClicked: dialog.submit()
            }
        }
    }
}
