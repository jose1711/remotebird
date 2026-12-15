#!/bin/sh
# Renders the README screenshots with the real drawing code on the host (fake data only).
# Needs: cc, ImageMagick, Python with numpy and Pillow, Xvnc (TigerVNC), xterm, xclock, xeyes, xsetroot,
# and miniz (tinfl) sources in $MINIZ for the VNC viewer.
set -e
here=$(cd "$(dirname "$0")" && pwd); root=$here/../..; out=$root/docs; tmp=$root/build/screenshots; mkdir -p "$tmp"
cc -std=gnu11 -O1 -w -I"$here/stub" -I"$root/main" "$here/screens.c" "$root/main/status_display.c" \
   "$root/main/term.c" "$root/main/fonts.c" -o "$tmp/screens"
(cd "$tmp" && ./screens)
for f in main warning peers ssh field; do magick "$tmp/$f.ppm" -scale 300% "$out/$f.png"; done
cc -std=gnu11 -O2 -w -fPIC -shared -I"$root/main" -I"$MINIZ" "$root/main/rfb.c" "$root/main/rfb_inflate.c" \
   "$root/main/fonts.c" "$MINIZ/miniz.c" -o "$tmp/librfb.so"
python3 "$here/vnc_shots.py" "$tmp/librfb.so" "$out"
