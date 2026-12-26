# wayland-electron-scroll-fix

Native Wayland touchpad scroll speed fix for **Electron** and **Chromium** applications on Linux (GNOME / Mutter / Wayland) — preserving **silky smooth kinetic momentum**, **mouse wheel speed**, **pinch-to-zoom**, **GPU/DMA-BUF**, and **Flatpak** support, with automatic detection of newly installed apps.

## Why This Exists

On Linux Wayland desktops (especially GNOME), Chromium/Electron apps often scroll **6×–10× faster** than native GTK/Qt apps on laptop touchpads. Existing workarounds fall short in three real-world cases:

1. **Electron apps that wipe CLI flags:** Apps using `@sentry/electron` (such as **Notion**) call `app.commandLine.appendSwitch("enable-features", ...)` at startup, silently overwriting `--enable-features=WaylandUnscaledTouchpadScrolling` passed on the command line.
2. **Older Chromium/Electron builds (`< Chromium 156`):** Many Electron apps do not yet include `WaylandUnscaledTouchpadScrolling`. Falling back to XWayland (`--ozone-platform=x11`) slows scrolling down, but loses Wayland's smooth kinetic inertia (`wl_pointer.axis_stop`).
3. **Static Wayland client linkage:** Chromium/Electron statically links `third_party/wayland`, so `LD_PRELOAD` shims on `libwayland-client.so.0` do not intercept Chromium's Wayland events.

## How It Works

- **`wayland-scroll-proxy` (~1 MB RAM, 0% idle CPU, zero external dependencies):**
  A lightweight `poll()`-based C Wayland wire-protocol proxy listening on `$XDG_RUNTIME_DIR/wayland-chromium-scroll`.
  - Scales **only** `wl_pointer.axis` deltas whose `axis_source` is `WL_POINTER_AXIS_SOURCE_FINGER` or `CONTINUOUS`, using sub-pixel remainder accumulation (`24.8` fixed-point) for stutter-free slow scrolling.
  - Preserves `wl_pointer.axis_stop` (smooth kinetic momentum), `WL_POINTER_AXIS_SOURCE_WHEEL` (external mouse wheels), pinch-to-zoom gestures, clipboard, and `SCM_RIGHTS` file descriptors (SHM / DMA-BUF).
  - Filters `wp_security_context_manager_v1` so **Flatpak** apps bind-mount the proxy socket directly inside their sandbox.
  - Supports **live speed tuning via `SIGHUP`** without restarting open apps.
- **`chromium-touchpad-autofix` + `systemd --user` `inotify` watcher:**
  Automatically watches APT/deb, Flatpak (system & user), Snap, and `~/.local/share/applications` directories.
  - Pure Chromium browsers supporting `WaylandUnscaledTouchpadScrolling` (Chrome 156+, Brave, etc.) receive the native Wayland feature flag.
  - Electron apps (Notion, VS Code, Discord, Obsidian, Slack, etc.) and older Chromium apps are automatically launched via `chromium-scroll-launch` on native Wayland through `wayland-scroll-proxy`.
  - Uses XDG user overrides (`~/.local/share/applications/`) — requires **no root privileges**, survives package upgrades, and automatically cleans up stale overrides when apps are uninstalled.

## Requirements

- Linux with Wayland (tested on Ubuntu 26.04 LTS / GNOME 50.1)
- `gcc`, `make`, `python3`, `systemd --user`

## Installation

```bash
git clone https://github.com/eselikburak/wayland-electron-scroll-fix.git
cd wayland-electron-scroll-fix
./install.sh
```

After installation, **fully quit** (`Ctrl+Q`, or `flatpak kill <app-id>` for tray apps like Notion) and reopen your Electron apps.

## Usage

```bash
# View detected Chromium/Electron apps and active fix mode
chromium-touchpad-autofix status

# Tune touchpad scroll speed LIVE (no app restart needed!)
chromium-touchpad-autofix set-speed 0.12   # slower
chromium-touchpad-autofix set-speed 0.15   # default (~Chrome scroll_scaling_factor=1.5)
chromium-touchpad-autofix set-speed 0.20   # faster

# Manually re-scan installed apps
chromium-touchpad-autofix sync -v

# Revert all managed desktop overrides
chromium-touchpad-autofix restore
```

Configuration file: `~/.config/chromium-touchpad-autofix.conf`

## Uninstall

```bash
./uninstall.sh
```

## License

[MIT](LICENSE)
