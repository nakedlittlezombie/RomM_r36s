#!/bin/bash
# Cross-compiles RomMDownloader for aarch64 (dArkOS / R36S) and assembles
# the app folder + launcher script, mirroring the ThemeGallery reference layout.
set -e
cd "$(dirname "$0")/.."

SYSROOT=sysroot
OUT=package/RomMDownloader
SR=src/main.cpp

rm -rf "$OUT"
mkdir -p "$OUT/lib" "$OUT/fonts" "$OUT/cache" "$OUT/logos"

SYSROOT_ABS="$PWD/$SYSROOT"

clang++ --target=aarch64-linux-gnu --sysroot="$SYSROOT" -fuse-ld=lld \
    -std=c++17 -O2 -Wall -Wno-unused-variable -Wno-unused-but-set-variable \
    -I sysroot/usr/include -I sysroot/usr/include/SDL2 \
    "$SR" \
    -o "$OUT/RomMDownloader" \
    -L sysroot/usr/lib/aarch64-linux-gnu -L sysroot/lib/aarch64-linux-gnu \
    sysroot/usr/lib/aarch64-linux-gnu/libSDL2-2.0.so.0 \
    $(find sysroot -name 'libSDL2_image-2.0.so.0*' | head -1) \
    $(find sysroot -name 'libSDL2_ttf-2.0.so.0*' | head -1) \
    sysroot/usr/lib/aarch64-linux-gnu/libcurl.so.4 \
    -Wl,-rpath,'$ORIGIN/lib' \
    sysroot/lib/aarch64-linux-gnu/libc.so.6 \
    sysroot/lib/aarch64-linux-gnu/libpthread.so.0 \
    sysroot/lib/aarch64-linux-gnu/libdl.so.2 \
    sysroot/lib/aarch64-linux-gnu/libm.so.6 \
    sysroot/lib/aarch64-linux-gnu/libz.so.1

llvm-strip "$OUT/RomMDownloader"

# platform logo graphics (converted from reference code/logos/*.svg by
# tools/make-logos.sh; regenerate with: rsvg-convert -w 256 -h 256 each svg)
if compgen -G "assets/logos/*.png" > /dev/null; then
    cp assets/logos/*.png "$OUT/logos/"
else
    echo "WARNING: assets/logos/*.png missing - platform tiles will use initials"
fi

# app metadata + art (PortMaster-style: gameinfo.xml, cover.png,
# screenshot.png, thumb.png) - copied into the app folder so they land
# in the zip before it is archived
for f in gameinfo.xml cover.png screenshot.png thumb.png; do
    if [ -f "assets/$f" ]; then
        cp "assets/$f" "$OUT/"
    else
        echo "WARNING: assets/$f missing - app metadata/art incomplete"
    fi
done

# fonts from the reference app
cp "reference code/ThemeGallery/fonts/Exo2-Regular.ttf" \
   "reference code/ThemeGallery/fonts/Exo2-SemiBold.ttf" \
   "reference code/ThemeGallery/fonts/OFL.txt" "$OUT/fonts/"

# bundle every runtime shared library we fetched into lib/ (ThemeGallery style)
for d in sysroot/usr/lib/aarch64-linux-gnu sysroot/lib/aarch64-linux-gnu; do
    find "$d" -maxdepth 1 -type f \( -name '*.so.*' -o -name '*.so' \) \
         ! -name 'libSDL2_test*' ! -name 'libSDL2main*' ! -name '*.a' \
         -exec cp -L {} "$OUT/lib/" \;
done
# dedupe: keep only versioned sonames
(cd "$OUT/lib" && for f in *.so; do [ -e "${f%%.*}.so." ] || true; done)

# launcher script (self-healing: restores exec bits, logs every run so a
# failed launch on the handheld can be diagnosed from RomMDownloader.log)
cat > package/RomMDownloader.sh <<'EOF'
#!/bin/bash
# RomMDownloader launcher for dArkOS / R36S
DIR="$(cd "$(dirname "$0")" && pwd)"
APP="$DIR/RomMDownloader"
LOG="$APP/RomMDownloader.log"
chmod +x "$APP/RomMDownloader" 2>/dev/null
chmod +x "$0" 2>/dev/null
export LD_LIBRARY_PATH="$APP/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
# The R36S gamepad needs the device's controller database for SDL to map it;
# without it, buttons like Start/Select may not be recognised at all.
for db in /opt/inttools/gamecontrollerdb.txt /opt/system/Tools/PortMaster/gamecontrollerdb.txt; do
    [ -f "$db" ] && export SDL_GAMECONTROLLERCONFIG_FILE="$db" && break
done
export ROMM_DEBUG=1   # log joystick enumeration + raw button/key events to the log
cd "$APP" || { echo "$(date): cd $APP failed" >> "$LOG" 2>&1; exit 1; }
{
  echo "=== $(date '+%Y-%m-%d %H:%M:%S') launch ==="
  # integrity diagnostics: a truncated download shows up here
  sz=$(wc -c < "$APP/RomMDownloader" 2>/dev/null || echo missing)
  magic=$(head -c 4 "$APP/RomMDownloader" 2>/dev/null | od -An -tx1 | tr -d ' \n')
  echo "binary size=$sz magic=$magic (expect 7f454c46)"
  ./RomMDownloader "$@"
  rc=$?   # capture BEFORE anything else can clobber $?
  echo "=== $(date '+%Y-%m-%d %H:%M:%S') exit code $rc ==="
} >> "$LOG" 2>&1
EOF
chmod +x package/RomMDownloader.sh "$OUT/RomMDownloader"

# distributable zip (launcher + app folder), PortMaster-ish
(cd package && rm -f RomMDownloader.zip && zip -qr9 RomMDownloader.zip RomMDownloader.sh RomMDownloader)

echo
echo "built:"
file "$OUT/RomMDownloader" | sed 's/^/  /'
du -sh "$OUT" package/RomMDownloader.zip 2>/dev/null | sed 's/^/  /'
