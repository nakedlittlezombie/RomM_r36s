#!/bin/bash
# Cross-compiles RomMDownloader for aarch64 (dArkOS / R36S) and assembles
# the app folder + launcher script, mirroring the ThemeGallery reference layout.
set -e
cd "$(dirname "$0")/.."

SYSROOT=sysroot
OUT=package/RomMDownloader
SR=src/main.cpp

rm -rf "$OUT"
mkdir -p "$OUT/lib" "$OUT/fonts" "$OUT/cache"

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

# launcher script
cat > package/RomMDownloader.sh <<'EOF'
#!/bin/bash
# RomMDownloader launcher for dArkOS / R36S
DIR="$(cd "$(dirname "$0")" && pwd)"
export LD_LIBRARY_PATH="$DIR/RomMDownloader/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
cd "$DIR/RomMDownloader" || exit 1
exec ./RomMDownloader "$@"
EOF
chmod +x package/RomMDownloader.sh "$OUT/RomMDownloader"

# distributable zip (launcher + app folder), PortMaster-ish
(cd package && rm -f RomMDownloader.zip && zip -qr9 RomMDownloader.zip RomMDownloader.sh RomMDownloader)

echo
echo "built:"
file "$OUT/RomMDownloader" | sed 's/^/  /'
du -sh "$OUT" package/RomMDownloader.zip 2>/dev/null | sed 's/^/  /'
