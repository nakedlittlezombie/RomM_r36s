#!/bin/bash
# Builds an aarch64 sysroot from Debian bullseye arm64 .debs (no root needed).
set -e
cd "$(dirname "$0")/.."
SYSROOT=sysroot
DEBS=debs
IDX=https://deb.debian.org/debian/dists/bullseye/main/binary-arm64/Packages.gz
mkdir -p "$DEBS" "$SYSROOT"
[ -f "$DEBS/Packages.gz" ] || curl -sfL -o "$DEBS/Packages.gz" "$IDX"
python3 - "$DEBS/Packages.gz" <<'PY'
import sys, gzip, re, subprocess, os
idx = gzip.open(sys.argv[1], 'rt', errors='replace').read()
pkgs = [p for p in idx.strip().split('\n\n')]
def find(name):
    for p in pkgs:
        m = dict(re.findall(r'^(Package|Version|Filename):\s*(.*)$', p, re.M))
        if m.get('Package') == name and m.get('Architecture','arm64') == 'arm64':
            return m
    raise SystemExit(f"not found: {name}")
want = ["libc6-dev","linux-libc-dev","libstdc++-10-dev","libgcc-10-dev",
        "libcurl4-openssl-dev","libsdl2-dev","libsdl2-2.0-0","zlib1g-dev",
        "libgcc-s1","libstdc++6","libc6",
        "libcurl4","libnghttp2-14","libidn2-0","libpsl5","libssh2-1","libbrotli1",
        "libsdl2-image-2.0-0","libsdl2-ttf-2.0-0","libsdl2-image-dev","libsdl2-ttf-dev","libsdl2-dev","libfreetype6","libpng16-16","libjpeg62-turbo",
        "libtiff5","libwebp6","libwebpmux3","libwebpdemux2","libharfbuzz0b","libbz2-1.0","libexpat1",
        "libjbig0","liblzma5","libzstd1","libunistring2","zlib1g",
        "librtmp1","libgnutls30","libgmp10","libnettle8","libhogweed6","libgcrypt20","libgpg-error0","libp11-kit0","libtasn1-6","libkrb5-3","libgssapi-krb5-2","libk5crypto3","libkrb5support0","libkeyutils1","libcom-err2","libsasl2-2","libldap-2.4-2"]
for w in want:
    m = find(w)
    fn = m['Filename']
    deb = os.path.join('debs', os.path.basename(fn))
    if not os.path.exists(deb):
        print("fetching", deb)
        subprocess.run(["curl","-sfL","-o",deb,"https://deb.debian.org/debian/"+fn], check=True)
    # extract needed parts only
    subprocess.run(["ar","x",deb,"--output","/tmp"], check=True)
    data = [f for f in os.listdir("/tmp") if f.startswith("data.tar")]
    subprocess.run(["tar","xf","/tmp/"+data[0],"-C","sysroot",
                    "--exclude","usr/share","--exclude","usr/lib/*/pkgconfig",
                    "--exclude","etc"], check=True)
    os.remove("/tmp/"+data[0]); os.remove("/tmp/control.tar.*" if os.path.exists("/tmp/control.tar.gz") else "/tmp/control.tar.zst" if os.path.exists("/tmp/control.tar.zst") else "/tmp/control.tar.gz")
    print("ok", w)
PY
echo "sysroot ready"
