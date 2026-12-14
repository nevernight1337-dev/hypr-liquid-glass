# hypr-liquid-glass

A Hyprland plugin that draws Apple-style **liquid glass** instead of the usual blur. It works under translucent windows and under shell layers (bars, islands, menus).

- **Lens edges and highlights.** The background bends like a lens at the edges, a light rim and highlights run along the contour, and colours split slightly at the edge.
- **Glass under shell layers.** Bars, islands and menus get glass in any shape: pills, circles, nested buttons. The shape comes either from exact per-element descriptions sent by the shell, or from the layer's own alpha.
- **Notification wave.** A wave runs across the screen and bends the windows *under* the shell, while the shell's glass stays on top.
- **Live and recordable.** Everything is drawn inside the compositor: no screenshots, the glass updates live, and it shows up in OBS and screen sharing.

It was written for [hypr-dots](https://github.com/nevernight1337-dev/hypr-dots), a Quickshell shell. Any other client can use the layer glass too. The shader is a port of [liquid-glass](https://github.com/bilalgursen/liquid-glass) (MIT).

> Russian documentation with all internals: [README.ru.md](README.ru.md).

## Requirements

- **Hyprland 0.57.x** with the Lua config (`hyprland.lua`).
- **Build tools.** Plugins must be built against the exact Hyprland version you run, with the same compiler (GCC 16 on Arch/Manjaro today).
- **Headers** come with the `hyprland` package. Also needed: `pixman`, `libdrm`, `hyprutils`, `hyprlang`, `aquamarine`, `lua`, GLESv2.

## Build

```sh
git clone https://github.com/nevernight1337-dev/hypr-liquid-glass ~/src/hypr-liquid-glass
cd ~/src/hypr-liquid-glass
make
```

This produces `liquid-glass.so`.

**Rebuild after every Hyprland update** (`make clean && make`). A build for a different Hyprland version refuses to load and shows a notification.

## Try it safely first

A crash in a plugin takes down the whole Hyprland session, with all your windows. Try it in a nested Hyprland first: it opens as a normal window, and only that window dies if something goes wrong.

```sh
./test/nested.sh
```

- `Super+Return` opens a terminal (ghostty), `Super+M` exits.
- You can tweak settings live from your normal terminal. `hyprctl instances` shows the instance number; your main session is usually `0`, so leave it alone.

  ```sh
  hyprctl --instance 1 eval 'hl.config({ plugin = { liquid_glass = { refraction = 60 } } })'
  ```

## Load it

**Once, until you log out:**

```sh
hyprctl plugin load ~/src/hypr-liquid-glass/liquid-glass.so
```

**Permanently**, in `~/.config/hypr/hyprland.lua`:

```lua
local glass_so = os.getenv("HOME") .. "/src/hypr-liquid-glass/liquid-glass.so"
local f = io.open(glass_so)
if f then f:close(); hl.plugin.load(glass_so) end

-- Plugin options only exist once the plugin is loaded
-- (Hyprland re-reads the config after loading it).
local function plugin_loaded(name)
    for _, p in ipairs(hl.get_loaded_plugins()) do
        if p.name == name then return true end
    end
    return false
end
if plugin_loaded("liquid-glass") then
    hl.config({ plugin = { liquid_glass = { refraction = 32, edge_clarity = 0.6 } } })
end
```

**If Hyprland crashes at login,** switch to a TTY (`Ctrl+Alt+F3`) or another session and comment out the `hl.plugin.load` line. No root needed.

**Updating a loaded plugin:** `hyprctl plugin unload` + `load` of the same path does *not* pick up a rebuilt `.so`. Log out and back in, or load a copy under a new file name.

## Glass under windows

Windows get the glass wherever Hyprland would blur them, so a window needs to be translucent (`active_opacity`, or the app's own transparency):

- **At 0.9 opacity** only the rim is visible.
- **From about 0.6–0.75** the effect is clearly visible.

Blur strength still comes from `decoration.blur` (`size`, `passes`).

## Glass under shell layers

1. **Give the glass layers a namespace** that matches `layer_namespace` (default `quickshell-glass.*`), and enable blur for them. Layer rules match the **whole** namespace string, so the trailing `.*` is required:

   ```lua
   hl.layer_rule({ name = "shell",       match = { namespace = "quickshell.*" },       blur = false, no_anim = true })
   hl.layer_rule({ name = "shell-glass", match = { namespace = "quickshell-glass.*" }, blur = true })
   ```

2. **Fill each glass element with a translucent tint** (alpha ≥ 0.1). The plugin uses alpha above `layer_threshold` (0.05) as the glass shape and draws the lens, rim, inner shadow and caustics itself. Keep shadows and glows below the threshold, or move them to another layer.

3. **Override parameters per layer** right in the namespace, without the `layer_` prefix. Example: `"quickshell-glass bevel_max=24 rim=0.8"`.

**Exact mode.** A shell can also describe every glass element precisely: the same shader uniforms, sent over a socket. Then the plugin's glass matches the shell's own glass pixel for pixel and changes in the same frame as the layer. The protocol (`liquidglass set/del/reset/ping`) is described in [README.ru.md](README.ru.md#стекло-под-слоями-оболочки). hypr-dots uses it via `GlassStyle.qml` / `GlassSurface.qml`.

## Notification wave

```sh
hyprctl eval 'hl.plugin.liquid_glass.wave({ x = 960, y = 60 })'
```

- **`x`, `y`** are in logical coordinates, the same as `hyprctl clients`. The wave runs on the monitor that contains the point.
- **What it bends.** It bends windows, the desktop and background/bottom layers. Layers with a `quickshell*` namespace on top/overlay are drawn over the bent frame untouched.
- **Duration** is about 1.5 s.
- **When it does not start:** on a monitor with a fullscreen window, or when `wave_enabled = false`.

## Options

Set them via `hl.config({ plugin = { liquid_glass = { … } } })`. Sizes are in logical pixels.

| Option | Default | What it does |
|---|---|---|
| `enabled` | `true` | glass instead of blur |
| `windows_only` | `true` | rectangular glass only under windows; other blurred layers keep plain blur |
| `refraction` | `32` | how strongly the background bends at the edge |
| `bevel` | `28` | width of the lens bevel |
| `edge_band` / `bend_curve` | `0.35` / `1.6` | share of the bevel that bends, and how steeply |
| `magnify` | `0` | lens magnification in the middle (0.02–0.05 is already visible) |
| `dispersion` | `0.12` | colour split at the edge |
| `clarity` / `edge_clarity` | `0` / `0.6` | 0 = blurred like normal, 1 = clear glass (middle / edge) |
| `rim` / `rim_width` | `0.55` / `1` | rim brightness and width |
| `fresnel`, `inner`, `reflection`, `reflection_base`, `caustic` | `0.02`, `0.1`, `0.15`, `0.02`, `0.08` | sheen, inner shadow, top highlight, flat highlight, warm bottom light |
| `saturation` | `1` | saturation of the background under the glass |
| `light_angle` / `light_mix` | `-135` / `0` | light direction; 0 = "studio" light, 1 = use `light_angle` |
| `wave_enabled` | `true` | allow `hl.plugin.liquid_glass.wave` |
| `layer_glass` | `true` | glass under layers matching `layer_namespace` |
| `layer_namespace` | `quickshell-glass.*` | regex for those layers (full match) |
| `layer_*` | see [README.ru.md](README.ru.md#параметры) | the same knobs for layer glass: `refraction 44`, `bevel 50.4`, `bevel_max 40`, `blur 0.35`, `blur_edge 2.2`, `frost 0`, `threshold 0.05`, `reach 48`… |
| `flip_y` | `false` | flip the y axis if highlights end up at the bottom |

## Limitations

- **Per-window blur.** Blur is computed under each window separately, like Hyprland's own `acrylic`. That costs more GPU than one shared blurred frame. Lower `decoration.blur.passes` if it lags.
- **Internal Hyprland functions.** The plugin hooks internal functions by their mangled names. If a Hyprland update renames one, the plugin stays off and shows a notification until it is updated.
- **Not handled yet:** rotated monitors (for the wave), external OES textures under layers, and `clip` of parent items in exact mode.
- **Untested:** HDR / colour management.

## Debugging

- `LIQUID_GLASS_DEBUG=1` logs blur calls and wave frames to stderr.
- `LIQUID_GLASS_TRACE=1` logs exact-mode descriptions and layer commits.
- `test/glass-layer/shell.qml` is a demo shell for alpha-based layer glass:

  ```sh
  LIQUID_GLASS_SHELL=$PWD/test/glass-layer/shell.qml ./test/nested.sh
  ```

- `test/exact/` compares plugin glass with the shell's glass side by side. It needs `ln -s ~/.config/quickshell/glass test/exact/glass` first.

## License

MIT, see [LICENSE](LICENSE). The glass and wave shaders are ported from MIT-licensed code; see [THIRD-PARTY.md](THIRD-PARTY.md) and [LICENSE-liquid-glass](LICENSE-liquid-glass).
