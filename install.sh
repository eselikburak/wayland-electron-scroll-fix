#!/usr/bin/env bash
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN_DIR="$HOME/.local/bin"
CONFIG_DIR="$HOME/.config"
SYSTEMD_USER_DIR="$HOME/.config/systemd/user"
SHARE_DIR="$HOME/.local/share/chromium-touchpad-autofix"

if ! command -v gcc >/dev/null 2>&1; then
  echo "Error: gcc is required to build wayland-scroll-proxy." >&2
  echo "Install it on Ubuntu/Debian with: sudo apt install gcc" >&2
  exit 1
fi

if ! command -v python3 >/dev/null 2>&1; then
  echo "Error: python3 is required." >&2
  exit 1
fi

echo "==> Building wayland-scroll-proxy..."
make -C "$REPO_DIR"

echo "==> Installing binaries and config..."
mkdir -p "$BIN_DIR" "$CONFIG_DIR" "$SYSTEMD_USER_DIR" "$SHARE_DIR"
install -m 0755 "$REPO_DIR/wayland-scroll-proxy" "$BIN_DIR/wayland-scroll-proxy"
install -m 0755 "$REPO_DIR/bin/chromium-scroll-launch" "$BIN_DIR/chromium-scroll-launch"
install -m 0755 "$REPO_DIR/bin/chromium-touchpad-autofix" "$BIN_DIR/chromium-touchpad-autofix"
install -m 0644 "$REPO_DIR/src/wayland-scroll-proxy.c" "$SHARE_DIR/wayland-scroll-proxy.c"

if [[ ! -f "$CONFIG_DIR/chromium-touchpad-autofix.conf" ]]; then
  install -m 0644 "$REPO_DIR/config/chromium-touchpad-autofix.conf" "$CONFIG_DIR/chromium-touchpad-autofix.conf"
else
  echo "    Keeping existing $CONFIG_DIR/chromium-touchpad-autofix.conf"
fi

echo "==> Installing and enabling systemd user units..."
install -m 0644 "$REPO_DIR/systemd/wayland-scroll-proxy.service" "$SYSTEMD_USER_DIR/"
install -m 0644 "$REPO_DIR/systemd/chromium-touchpad-autofix.service" "$SYSTEMD_USER_DIR/"
install -m 0644 "$REPO_DIR/systemd/chromium-touchpad-autofix.path" "$SYSTEMD_USER_DIR/"

systemctl --user daemon-reload
systemctl --user enable --now wayland-scroll-proxy.service
systemctl --user enable --now chromium-touchpad-autofix.path
systemctl --user enable chromium-touchpad-autofix.service

echo "==> Syncing installed Chromium/Electron apps..."
"$BIN_DIR/chromium-touchpad-autofix" sync --verbose
echo
"$BIN_DIR/chromium-touchpad-autofix" status

echo
echo "Done! Fully quit (Ctrl+Q / flatpak kill) and reopen your Electron apps to apply."
echo "Adjust scroll speed live anytime with: chromium-touchpad-autofix set-speed 0.15"
