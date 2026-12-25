import QtQuick
import QtQuick.Window

// A small line icon, drawn rather than loaded, in the color it's given, the
// way Plain, Omawrite and Paper draw theirs. Paths are SVG path data on a
// 24-unit square. `filled` fills the shape too.
Item {
    id: icon

    property string name
    property color color: theme.foreground
    property bool filled: false

    width: 18
    height: 18

    readonly property var paths: ({
        "back": "M15 5 L8 12 L15 19",
        "forward": "M9 5 L16 12 L9 19",
        "chevron": "M8 10 L12 14 L16 10",
        "alert": "M19 12 A7 7 0 1 1 5 12 A7 7 0 1 1 19 12 Z M12 8.2 L12 12.6 M12 15.6 L12 15.8",
        "check": "M6 12.5 L10 16.5 L18 8",
        "search": "M16 10.5 A5.5 5.5 0 1 1 5 10.5 A5.5 5.5 0 1 1 16 10.5 Z M14.5 14.5 L19.5 19.5",
        "folder": "M3.5 7 Q3.5 5.5 5 5.5 L9.4 5.5 L11.4 7.5 L19 7.5 Q20.5 7.5 20.5 9 L20.5 17.5 Q20.5 19 19 19 L5 19 Q3.5 19 3.5 17.5 Z",
        "file": "M6.5 3.5 L14 3.5 L18.5 8 L18.5 20.5 L6.5 20.5 Z M14 3.5 L14 8 L18.5 8",
        // A link: the shape it leads to, with a small arrow inside.
        "folderLink": "M3.5 7 Q3.5 5.5 5 5.5 L9.4 5.5 L11.4 7.5 L19 7.5 Q20.5 7.5 20.5 9 L20.5 17.5 Q20.5 19 19 19 L5 19 Q3.5 19 3.5 17.5 Z M9.5 15.5 L13.5 11.5 M10.5 11.5 L13.5 11.5 L13.5 14.5",
        "fileLink": "M6.5 3.5 L14 3.5 L18.5 8 L18.5 20.5 L6.5 20.5 Z M14 3.5 L14 8 L18.5 8 M9.5 17.5 L13.5 13.5 M10.5 13.5 L13.5 13.5 L13.5 16.5",
        "home": "M4 11.5 L12 4.5 L20 11.5 M6.5 9.5 L6.5 19.5 L17.5 19.5 L17.5 9.5 M10 19.5 L10 14.5 L14 14.5 L14 19.5",
        "download": "M12 4 L12 15 M7.5 10.5 L12 15 L16.5 10.5 M5 19.5 L19 19.5",
        // A server: two units in a rack, each with its light.
        "server": "M5 4.5 L19 4.5 Q20.5 4.5 20.5 6 L20.5 9.5 Q20.5 11 19 11 L5 11 Q3.5 11 3.5 9.5 L3.5 6 Q3.5 4.5 5 4.5 Z M5 13 L19 13 Q20.5 13 20.5 14.5 L20.5 18 Q20.5 19.5 19 19.5 L5 19.5 Q3.5 19.5 3.5 18 L3.5 14.5 Q3.5 13 5 13 Z M7 7.75 L7.2 7.75 M7 16.25 L7.2 16.25",
        "plus": "M12 5.5 L12 18.5 M5.5 12 L18.5 12"
    })

    Canvas {
        id: canvas

        // Canvas rasterizes one surface pixel per logical pixel and gets
        // upscaled blurry on hidpi screens. Draw at the physical size and
        // scale the item back down so surface pixels match screen pixels.
        readonly property real dpr: Screen.devicePixelRatio
        width: icon.width * dpr
        height: icon.height * dpr
        transformOrigin: Item.TopLeft
        scale: 1 / dpr
        onDprChanged: requestPaint()

        onPaint: {
            const context = getContext("2d")
            context.setTransform(1, 0, 0, 1, 0, 0)
            context.clearRect(0, 0, width, height)
            context.setTransform(dpr * icon.width / 24, 0, 0, dpr * icon.height / 24, 0, 0)
            context.strokeStyle = icon.color
            context.fillStyle = icon.color
            context.lineWidth = 1.7
            context.lineCap = "round"
            context.lineJoin = "round"
            context.beginPath()
            context.path = icon.paths[icon.name] || ""
            if (icon.filled)
                context.fill()
            context.stroke()
        }

        Connections {
            target: icon
            function onColorChanged() { canvas.requestPaint() }
            function onNameChanged() { canvas.requestPaint() }
            function onFilledChanged() { canvas.requestPaint() }
            function onWidthChanged() { canvas.requestPaint() }
        }
    }
}
