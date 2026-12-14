-- Конфиг вложенного Hyprland для пробы плагина (запуск: ./test/nested.sh).
-- Вложенный Hyprland — обычное окно внутри текущей сессии: если плагин упадёт,
-- закроется только это окно.
hl.monitor({ output = "", mode = "preferred", position = "0x0", scale = 1 })
hl.config({
    general = { gaps_in = 20, gaps_out = 60, border_size = 2 },
    decoration = {
        rounding = 14, rounding_power = 2,
        active_opacity = 0.6, inactive_opacity = 0.6,
        blur = { enabled = true, size = 3, passes = 3 },
    },
    animations = { enabled = false },
    misc = { force_default_wallpaper = 2, disable_splash_rendering = true },
})

hl.plugin.load(os.getenv("LIQUID_GLASS_SO") or (os.getenv("HOME") .. "/src/hypr-liquid-glass/liquid-glass.so"))

local function plugin_loaded(name)
    for _, p in ipairs(hl.get_loaded_plugins()) do
        if p.name == name then return true end
    end
    return false
end
if plugin_loaded("liquid-glass") then
    hl.config({ plugin = { liquid_glass = { refraction = 32, layer_glass = os.getenv("LIQUID_GLASS_LAYER_GLASS") ~= "0" } } })
end

-- Слои тестовой оболочки: стекло по альфе только у ^quickshell-glass.
-- namespace в layer rules сравнивается регуляркой со всей строкой.
hl.layer_rule({ match = { namespace = "quickshell.*" }, blur = false, no_anim = true })
hl.layer_rule({ match = { namespace = "quickshell-glass.*" }, blur = true })

hl.on("hyprland.start", function()
    hl.exec_cmd("ghostty")
    if os.getenv("LIQUID_GLASS_SHELL") then
        hl.exec_cmd("qs -p " .. os.getenv("LIQUID_GLASS_SHELL"))
    end
end)
hl.bind("SUPER + Return", hl.dsp.exec_cmd("ghostty"))
hl.bind("SUPER + Q", hl.dsp.window.close())
hl.bind("SUPER + M", hl.dsp.exit())
