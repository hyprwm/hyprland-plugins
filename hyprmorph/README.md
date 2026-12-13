# hyprmorph

Interactive 1:1 live window morphing plugin for Hyprland.

`hyprmorph` scales, translates, and rounds the active window directly on the GPU compositor pass (`positionAnimation` / `sizeAnimation` + `rounding` override) without sending `xdg_toplevel::configure` storms to the client, enabling fluid 120 Hz gesture-driven transitions into an empty Home workspace or an app-switcher card.

## Features

- **Zero-reconfigure 1:1 tracking:** Scales and follows finger/gesture movement with logarithmic rubber-band damping past progress `1.0` and smooth corner rounding.
- **Mid-flight interruptibility:** Re-grabbing a settling window preserves its canonical layout geometry and cancels stale settle callbacks cleanly.
- **Three release endings:**
  - `cancel` — spring back to original layout geometry.
  - `home` / `home-only` — shrink and fade out into Home, optionally invoking `home_dispatch` (`workspace empty`), then restore geometry silently off-screen.
  - `card [x y w h]` / `card-only [x y w h]` — morph into exact target card coordinates for seamless handoff to an external switcher shell, then restore cleanly.
- **Optional standalone touch-edge mode:** Set `plugin:hyprmorph:touch_edge = true` to drive bottom-edge gestures directly inside Hyprland with zero IPC overhead.

## Dispatchers & `hyprctl` Commands

Every action is exposed both as a `hyprctl hyprmorph` command (zero Lua quoting required) and as a keybind/Lua dispatcher:

| `hyprctl` command | Dispatcher | Arguments | Description |
|---|---|---|---|
| `hyprctl hyprmorph begin` | `hyprmorph:begin` | `[address:0x...]` | Capture active (or addressed) window geometry and start live morphing. |
| `hyprctl hyprmorph update` | `hyprmorph:update` | `<progress> [dx] [dy]` | Update live morph (`progress` in `0..1.5`, optional logical pixel offsets). |
| `hyprctl hyprmorph end` | `hyprmorph:end` | `<cancel\|home\|home-only\|card\|card-only> [x y w h]` | Animate to cancel, Home, or target card rectangle. |
| `hyprctl hyprmorph reset` | `hyprmorph:reset` | — | Immediately restore any morphed window to its layout geometry. |

## Config

```ini
plugin {
    hyprmorph {
        enable = true
        touch_edge = false
        edge_height = 34.0
        min_scale = 0.72
        home_scale = 0.35
        follow_x = 0.55
        follow_y = 0.35
        card_rounding = 24
        card_hold_ms = 0
        home_dispatch = hl.dsp.focus({ workspace = "empty" })
        card_dispatch =
    }
}
```

Custom animation nodes `hyprmorphSettle` (inherits `windowsMove`) and `hyprmorphHome` (inherits `windowsOut`) are registered in the animation tree and can be tuned with standard `animation = ...` rules.
