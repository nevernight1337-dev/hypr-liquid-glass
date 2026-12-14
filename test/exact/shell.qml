// Сравнение: слева стекло рисует плагин, справа — оболочка (как раньше).
import QtQuick
import Quickshell
import Quickshell.Wayland

ShellRoot {
    id: shellRoot
    readonly property string wallPath: Quickshell.env("LIQUID_GLASS_WALL") || (Quickshell.env("HOME") + "/.local/share/hypr-wall/wallpaper.png")
    PanelWindow {
        WlrLayershell.layer: WlrLayer.Background
        WlrLayershell.namespace: "test-bg"
        anchors { top: true; bottom: true; left: true; right: true }
        exclusiveZone: -1
        color: "#1c1c1e"
        Image { anchors.fill: parent; source: "file://" + shellRoot.wallPath; fillMode: Image.PreserveAspectCrop; sourceSize: Qt.size(width, height) }
    }
    Half { plugin: true; wallPath: shellRoot.wallPath }
    Half { plugin: false; wallPath: shellRoot.wallPath }
}
