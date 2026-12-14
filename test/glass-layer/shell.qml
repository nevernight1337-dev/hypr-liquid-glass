// Тестовая оболочка для вложенного Hyprland: слои со стеклом по альфе.
// Запуск (внутри вложенного Hyprland это делает test/nested.lua):
//   qs -p test/glass-layer/shell.qml
import QtQuick
import Quickshell
import Quickshell.Wayland

ShellRoot {
    // 1. Панель на всю ширину, внутри — капсула и кружок, которые двигаются.
    PanelWindow {
        WlrLayershell.namespace: "quickshell-glass"
        anchors { top: true; left: true; right: true }
        implicitHeight: 110
        exclusiveZone: 0
        color: "transparent"

        // мягкая «тень» ниже порога 0.05 — стеклом быть не должна
        Rectangle { x: capsule.x - 6; y: capsule.y + 6; width: capsule.width + 12; height: capsule.height + 6; radius: height / 2; color: Qt.rgba(0, 0, 0, 0.03) }
        Rectangle {
            id: capsule
            y: 20; height: 56; radius: 28
            x: 40
            color: Qt.rgba(0.11, 0.11, 0.12, 0.35)
            SequentialAnimation on width { loops: Animation.Infinite
                NumberAnimation { from: 260; to: 620; duration: 2500; easing.type: Easing.InOutQuad }
                NumberAnimation { from: 620; to: 260; duration: 2500; easing.type: Easing.InOutQuad } }
        }
        Rectangle {
            width: 70; height: 70; radius: 35; y: 18
            color: Qt.rgba(0.11, 0.11, 0.12, 0.35)
            SequentialAnimation on x { loops: Animation.Infinite
                NumberAnimation { from: 760; to: 1150; duration: 3000; easing.type: Easing.InOutSine }
                NumberAnimation { from: 1150; to: 760; duration: 3000; easing.type: Easing.InOutSine } }
        }
    }

    // 2. Свои параметры в namespace.
    PanelWindow {
        WlrLayershell.namespace: "quickshell-glass bevel_max=30 refraction=60"
        anchors { bottom: true; left: true }
        margins { bottom: 40; left: 60 }
        implicitWidth: 420; implicitHeight: 160
        exclusiveZone: 0
        color: "transparent"
        Rectangle { anchors.fill: parent; anchors.margins: 10; radius: 28; color: Qt.rgba(0.11, 0.11, 0.12, 0.25)
            Text { anchors.centerIn: parent; text: "Стекло"; color: "white"; font.pixelSize: 28 } }
    }

    // 3. Чужой namespace: плагин его не трогает (обычное размытие или никакого).
    PanelWindow {
        WlrLayershell.namespace: "quickshell-other"
        anchors { bottom: true; right: true }
        margins { bottom: 40; right: 60 }
        implicitWidth: 420; implicitHeight: 160
        exclusiveZone: 0
        color: "transparent"
        Rectangle { anchors.fill: parent; anchors.margins: 10; radius: 40; color: Qt.rgba(1, 1, 1, 0.08) }
    }
}
