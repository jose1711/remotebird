#!/usr/bin/env bash
# Emergency browsing and VNC testing: a separate Xvnc (port 5900) with a small Firefox window.
# Usage: vnc-browser.sh [password] [width] [height]   (default: random 8-character password, 800 500)
set -euo pipefail
pass=${1:-$(od -An -N4 -tx1 /dev/urandom | tr -d ' \n')}; w=${2:-800}; h=${3:-500}
d=$(mktemp -d)
trap 'kill "${xvnc:-}" 2>/dev/null || true; rm -rf "$d"' EXIT
printf '%s' "$pass" | vncpasswd -f > "$d/p"
Xvnc :9 -geometry "${w}x${h}" -rfbport 5900 -rfbauth "$d/p" -SecurityTypes VncAuth -AlwaysShared 2>"$d/xvnc.log" &
xvnc=$!
sleep 2
kill -0 "$xvnc" 2>/dev/null || { cat "$d/xvnc.log" >&2; exit 1; }
echo "VNC: $(ip -4 route get 1.1.1.1 | sed -n "s/.*src \([0-9.]*\).*/\1/p"):5900  heslo: ${pass:0:8}"
mkdir "$d/prof"
DISPLAY=:9 xsetroot -solid grey 2>/dev/null || true
# Firefox must use the X11 display of Xvnc, not the Wayland desktop
env -u WAYLAND_DISPLAY DISPLAY=:9 GDK_BACKEND=x11 MOZ_ENABLE_WAYLAND=0 firefox --no-remote --profile "$d/prof" --width $((w-20)) --height $((h-20))
