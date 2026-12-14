// Половина экрана с набором стёкол. plugin: true — стекло рисует плагин (по описаниям),
// false — оболочка сама, как раньше (фон — копия обоев).
import QtQuick
import Quickshell
import Quickshell.Wayland
import "glass"

PanelWindow {
    id: win
    property bool plugin: true
    property string wallPath: ""
    readonly property string glassNs: plugin ? "quickshell-glass-test" : ""
    WlrLayershell.namespace: plugin ? "quickshell-glass-test" : "quickshell-ref"
    anchors { top: true; bottom: true; left: plugin; right: !plugin }
    implicitWidth: screen.width / 2
    exclusiveZone: 0
    color: "transparent"

    // Копия обоев под окном — фон для стекла оболочки (справа).
    Item {
        id: wall
        x: 0 // справа та же часть обоев, что слева: стекло можно сравнить попиксельно
        width: win.screen.width; height: win.screen.height
        Image { anchors.fill: parent; source: "file://" + win.wallPath; fillMode: Image.PreserveAspectCrop; sourceSize: Qt.size(width, height) }
    }
    ShaderEffectSource { sourceItem: wall; hideSource: true; visible: false; width: 1; height: 1 }

    // Панель запуска (параметры как в Launcher.qml)
    GlassSurface {
        compositor: win.plugin
        backdrop: wall
        x: 20; y: 20; width: 400; height: 170
        radius: 26; tint: 0.55; blur: 6; light: 1.5; saturation: 1.4
        tintColor: Qt.rgba(0.06, 0.06, 0.07, 1)
        borderColor: "#ffffff"; borderAlpha: 0.28; borderWidth: 0.6
        swell: false
        Text { x: 50; y: 22; text: "пак"; color: "white"; font.pixelSize: 18 }
    }
    // Острова панели (Island.qml): маленький (раскладка) и широкий
    Repeater {
        model: [{ x: 20, w: 60 }, { x: 100, w: 220 }]
        GlassSurface {
            required property var modelData
            compositor: win.plugin
            backdrop: wall
            x: modelData.x; y: 205; width: modelData.w; height: 34
            swell: false; radius: height / 2
            tint: 0.38; tintColor: "#1c1c1e"; shadow: 0.6
            Text { anchors.centerIn: parent; text: "RU"; color: "white"; font.pixelSize: 13 }
        }
    }
    // Карточка (GlassCard, режим radial, как на сайте docs/card)
    GlassCard {
        compositor: win.plugin
        backdrop: wall
        x: 20; y: 255; width: 220; height: 150
        Text { text: "Card"; color: "white"; font.pixelSize: 22 }
    }
    // Кнопки
    GlassButton { compositor: win.plugin; backdrop: wall; x: 260; y: 260; width: 120; height: 44; text: "Готово" }
    GlassButton { compositor: win.plugin; backdrop: wall; x: 260; y: 320; width: 50; height: 50; text: "+" }
    GlassButton { compositor: win.plugin; backdrop: wall; x: 320; y: 328; width: 80; height: 34; text: "OK" }
    // Остров, который тянется (как LiveIsland), с кнопкой внутри: порядок вложенных стёкол.
    GlassSurface {
        id: grow
        compositor: win.plugin
        backdrop: wall
        x: 20; y: 420; height: 40
        swell: false; radius: height / 2
        tint: 0.38; tintColor: "#1c1c1e"
        SequentialAnimation on width { loops: Animation.Infinite
            NumberAnimation { from: 120; to: 420; duration: 1500; easing.type: Easing.InOutQuad }
            NumberAnimation { from: 420; to: 120; duration: 1500; easing.type: Easing.InOutQuad } }
        Item {
            y: 5; width: 60; height: 30
            SequentialAnimation on x { loops: Animation.Infinite
                NumberAnimation { from: 6; to: 200; duration: 1500; easing.type: Easing.InOutQuad }
                NumberAnimation { from: 200; to: 6; duration: 1500; easing.type: Easing.InOutQuad } }
            Item { anchors.fill: parent
                GlassButton { compositor: win.plugin; backdrop: wall; anchors.fill: parent; text: "▶" } }
        }
    }
}
