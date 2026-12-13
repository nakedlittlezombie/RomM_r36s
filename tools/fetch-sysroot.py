import sys, gzip, re, subprocess, os, glob
idx = gzip.open('debs/Packages.gz', 'rt', errors='replace').read()
pkgs = idx.strip().split('\n\n')
def find(name):
    for p in pkgs:
        m = dict(re.findall(r'^(Package|Version|Filename):\s*(.*)$', p, re.M))
        if m.get('Package') == name and m.get('Architecture','arm64') == 'arm64':
            return m
    raise SystemExit(f"not found: {name}")
work = 'build/tmp_ar'; os.makedirs(work, exist_ok=True)
want = ["libc6-dev","linux-libc-dev","libstdc++-10-dev","libgcc-10-dev",
        "libgcc-s1","libstdc++6","libc6",
        "libcurl4-openssl-dev","libsdl2-dev","libsdl2-2.0-0","zlib1g-dev",
        "libcurl4","libnghttp2-14","libidn2-0","libpsl5","libssh2-1","libbrotli1",
        "libsdl2-image-2.0-0","libsdl2-ttf-2.0-0","libsdl2-image-dev","libsdl2-ttf-dev","libsdl2-dev","libfreetype6","libpng16-16","libjpeg62-turbo",
        "libtiff5","libwebp6","libwebpmux3","libwebpdemux2","libharfbuzz0b","libbz2-1.0","libexpat1",
        "libjbig0","liblzma5","libzstd1","libunistring2","zlib1g",
        "librtmp1","libgnutls30","libgmp10","libnettle8","libhogweed6","libgcrypt20","libgpg-error0","libp11-kit0","libtasn1-6","libkrb5-3","libgssapi-krb5-2","libk5crypto3","libkrb5support0","libkeyutils1","libcom-err2","libsasl2-2","libldap-2.4-2"]
for w in want:
    m = find(w)
    deb = os.path.join('debs', os.path.basename(m['Filename']))
    if not os.path.exists(deb):
        print("fetching", deb, flush=True)
        subprocess.run(["curl","-sfL","-o",deb,"https://deb.debian.org/debian/"+m['Filename']], check=True)
    for f in glob.glob(work+'/*'): os.remove(f)
    subprocess.run(["ar","x",os.path.abspath(deb)], cwd=work, check=True)
    data = glob.glob(work+'/data.tar.*')[0]
    subprocess.run(["tar","xf",data,"-C","sysroot",
                    "--exclude","usr/share","--exclude","etc"], check=True)
    print("ok", w, flush=True)
