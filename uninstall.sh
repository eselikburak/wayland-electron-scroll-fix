#!/usr/bin/env bash
set -euo pipefail

BIN_DIR="$HOME/.local/bin"
CONFIG_DIR="$HOME/.config"
SYSTEMD_USER_DIR="$HOME/.config/systemd/user"
SHARE_DIR="$HOME/.local/share/chromium-touchpad-autofix"
CACHE_DIR="$HOME/.cache/chromium-touchpad-autofix"

echo "==> Reverting managed .desktop overrides..."
if [[ -x "$BIN_DIR/chromium-touchpad-autofix" ]]; then
  "$BIN_DIR/chromium-touchpad-autofix" restore || true
fi

echo "==> Disabling and removing systemd user units..."
systemctl --user disable --now \
  chromium-touchpad-autofix.path \
  chromium-touchpad-autofix.service \
  wayland-scroll-proxy.service 2>/dev/null || true

rm -f \
  "$SYSTEMD_USER_DIR/wayland-scroll-proxy.service" \
  "$SYSTEMD_USER_DIR/chromium-touchpad-autofix.service" \
  "$SYSTEMD_USER_DIR/chromium-touchpad-autofix.path"
systemctl --user daemon-reload || true

echo "==> Removing installed files..."
rm -f \
  "$BIN_DIR/wayland-scroll-proxy" \
  "$BIN_DIR/chromium-scroll-launch" \
  "$BIN_DIR/chromium-touchpad-autofix" \
  "$CONFIG_DIR/chromium-touchpad-autofix.conf"
rm -rf "$SHARE_DIR" "$CACHE_DIR"

echo "Uninstalled cleanly. Restart any open Electron apps to restore default behavior."
