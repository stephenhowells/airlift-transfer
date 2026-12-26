import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// A look at a file without opening it (Space): a picture, or the start of
// a text, read from a bounded part of the file. J and K move to the next
// file and show it; Space or Escape closes.
Popup {
    id: preview

    readonly property int ui: Math.round(theme.textSize * 1.17)
    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    property int side: 0
    property int request: -1
    // The answer shown, from backend.previewReady; null while it is read.
    property var shown: null
    property string name
    property string size
    signal stepRequested(int delta)
    signal showDetails(string message, string detail)

    function show(side, name, size) {
        preview.side = side
        preview.name = backend.visibleName(name)
        preview.size = size
        preview.shown = null
        slow.restart()
        preview.request = backend.preview(side, name)
        if (!preview.visible)
            preview.open()
    }

    function answered(request, details) {
        if (request !== preview.request)
            return
        slow.stop()
        preview.shown = details
        text.contentY = 0
    }

    anchors.centerIn: Overlay.overlay
    Overlay.modal: Rectangle { color: Qt.rgba(0, 0, 0, theme.light ? 0.25 : 0.55) }
    modal: true
    focus: true
    padding: Math.round(ui * 1.6)
    topPadding: Math.round(ui * 1.3)
    width: Math.min(Math.round(ui * 56), (parent ? parent.width : 1280) - Math.round(ui * 2))
    height: (parent ? parent.height : 800) - Math.round(ui * 2)
    background: Rectangle {
        color: theme.background
        border.color: theme.colors.selection
        radius: theme.corner
    }
    onOpened: body.forceActiveFocus()
    onClosed: {
        slow.stop()
        backend.endPreview()
        preview.request = -1
    }

    // "Reading…" only once a read takes long enough to notice.
    Timer { id: slow; interval: 300 }

    contentItem: Item {
        id: body
        focus: true
        LayoutMirroring.enabled: preview.rightToLeft
        LayoutMirroring.childrenInherit: true
        Keys.onPressed: (event) => {
            if (event.key === Qt.Key_Space || event.key === Qt.Key_Escape) {
                preview.close()
            } else if (event.key === Qt.Key_J || event.key === Qt.Key_Down) {
                preview.stepRequested(1)
            } else if (event.key === Qt.Key_K || event.key === Qt.Key_Up) {
                preview.stepRequested(-1)
            } else if (event.key === Qt.Key_PageDown) {
                text.contentY = Math.max(0, Math.min(text.contentHeight - text.height, text.contentY + text.height * 0.85))
            } else if (event.key === Qt.Key_PageUp) {
                text.contentY = Math.max(0, text.contentY - text.height * 0.85)
            } else {
                return
            }
            event.accepted = true
        }

        ColumnLayout {
            id: heading
            anchors.left: parent.left
            anchors.right: parent.right
            spacing: 2
            Label {
                objectName: "previewName"
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignLeft
                textFormat: Text.PlainText
                text: (preview.rightToLeft ? "\u200F" : "\u200E") + preview.name
                elide: Text.ElideMiddle
                font.pixelSize: Math.round(preview.ui * 1.3)
                font.weight: Font.DemiBold
            }
            Label {
                objectName: "previewDetail"
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignLeft
                elide: Text.ElideRight
                font.pixelSize: Math.round(preview.ui * 0.86)
                color: theme.quiet(0.6, theme.background)
                text: {
                    const parts = []
                    if (preview.shown && preview.shown.type)
                        parts.push(preview.shown.type)
                    if (preview.size !== "")
                        parts.push(preview.size)
                    if (preview.shown && preview.shown.kind === "image")
                        parts.push(qsTr("%1 × %2").arg(preview.shown.width).arg(preview.shown.height))
                    if (preview.shown && preview.shown.cut)
                        parts.push(qsTr("The first 128 KB"))
                    return parts.join("  ·  ")
                }
            }
        }

        Item {
            id: stage
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: heading.bottom
            anchors.bottom: parent.bottom
            anchors.topMargin: Math.round(preview.ui * 1.1)
            readonly property string kind: preview.shown ? preview.shown.kind : ""

            // A picture at its own size, or smaller to fit, its corners
            // rounded like everything else.
            // Sized and placed in whole pixels, so the corners drawn over it
            // sit exactly on its edges.
            Image {
                id: picture
                objectName: "previewImage"
                readonly property real fit: implicitWidth > 0 && implicitHeight > 0
                                            ? Math.min(1, stage.width / implicitWidth, stage.height / implicitHeight) : 0
                visible: stage.kind === "image"
                x: Math.round((stage.width - width) / 2)
                y: Math.round((stage.height - height) / 2)
                width: Math.round(implicitWidth * fit)
                height: Math.round(implicitHeight * fit)
                source: stage.kind === "image" ? preview.shown.source : ""
                cache: false
                smooth: true
                RoundedCorners {
                    anchors.fill: parent
                    radius: theme.corner
                    color: theme.background
                }
            }

            Flickable {
                id: text
                visible: stage.kind === "text"
                anchors.fill: parent
                clip: true
                contentWidth: width
                contentHeight: textBody.implicitHeight
                boundsBehavior: Flickable.StopAtBounds
                ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
                TextEdit {
                    id: textBody
                    objectName: "previewText"
                    width: text.width - Math.round(preview.ui)
                    readOnly: true
                    selectByMouse: true
                    activeFocusOnPress: false
                    textFormat: TextEdit.PlainText
                    wrapMode: TextEdit.Wrap
                    horizontalAlignment: TextEdit.AlignLeft
                    text: stage.kind === "text" ? preview.shown.text : ""
                    font.family: "monospace"
                    font.pixelSize: Math.round(preview.ui * 0.9)
                    color: theme.foreground
                    selectionColor: theme.colors.selection
                    selectedTextColor: theme.foreground
                }
            }
            WheelScroll { flickable: text; notch: preview.ui * 3 }

            ColumnLayout {
                anchors.centerIn: parent
                width: Math.min(parent.width, preview.ui * 24)
                spacing: Math.round(preview.ui * 0.6)
                visible: stage.kind === "none" || stage.kind === "failed" || (stage.kind === "" && !slow.running)
                Label {
                    objectName: "previewMessage"
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    color: theme.quiet(stage.kind === "failed" ? 0.75 : 0.6, theme.background)
                    text: preview.shown ? preview.shown.message : qsTr("Reading…")
                }
                Label {
                    Layout.alignment: Qt.AlignHCenter
                    visible: stage.kind === "failed" && preview.shown.detail !== ""
                    text: qsTr("Show details")
                    font.pixelSize: Math.round(preview.ui * 0.86)
                    font.underline: true
                    color: detailsHover.hovered ? theme.foreground : theme.quiet(0.6, theme.background)
                    HoverHandler { id: detailsHover; cursorShape: Qt.PointingHandCursor }
                    TapHandler { onTapped: preview.showDetails(preview.shown.message, preview.shown.detail) }
                }
            }
        }
    }
}
