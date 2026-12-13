import gzip, re, subprocess, os, sys, shutil
IDX='debs/Packages.gz'
idx=gzip.open(IDX,'rt',errors='replace').read()
pkgs={}
for p in idx.strip().split('\n\n'):
    m=dict(re.findall(r'^(Package|Version|Filename|Architecture|Depends):\s*(.*)$',p,re.M))
    arch=m.get('Architecture','arm64')
    if arch in ('arm64','all'):
        pkgs[m['Package']]=m
# soname -> package name guesses
def find_pkg(soname):
    # direct: package whose name matches
    for n in pkgs:
        if n.startswith('lib') and (soname.startswith('lib'+n) or n==soname.split('.')[0]):
            pass
    # better: scan control? use naming convention: libfoo.so.N -> libfooN or libfoo
    base=soname.split('.so')[0]           # liblz4
    digits=soname.split('.so.')[1].split('.')[0] if '.so.' in soname else ''
    for cand in (base+digits, base, 'lib'+base[3:]+digits):
        if cand in pkgs: return cand
    # fuzzy
    for n in pkgs:
        if n.replace('-','')==base.replace('-','')+digits or n==base: return n
    return None
missing=sys.argv[1:] if len(sys.argv)>1 else []
for _ in range(12):
    if not missing: break
    todo=[]
    for s in missing:
        p=find_pkg(s)
        if not p:
            print("cannot map", s); continue
        todo.append((s,p))
    fetched=False
    for s,p in todo:
        m=pkgs[p]
        deb=os.path.join('debs',os.path.basename(m['Filename']))
        if not os.path.exists(deb):
            subprocess.run(["curl","-sfL","-o",deb,"https://deb.debian.org/debian/"+m['Filename']],check=True)
            fetched=True
        work='build/tmp_ar'
        os.makedirs(work,exist_ok=True)
        subprocess.run(["ar","x",deb,"--output",work],check=True)
        data=[f for f in os.listdir(work) if f.startswith("data.tar")]
        subprocess.run(["tar","xf",work+"/"+data[0],"-C","sysroot","--exclude","usr/share","--exclude","etc"],check=True)
        os.remove(work+"/"+data[0])
        for f in ("control.tar.xz","control.tar.gz","control.tar.zst","debian-binary"):
            fp=os.path.join(work,f)
            if os.path.exists(fp): os.remove(fp)
        print("installed", p, "for", s)
    if not fetched and not todo: break
    # re-run the app to find next missing lib
    env=dict(os.environ, SDL_TEST_SHOT="build/shot_iter.png:3", SDL_VIDEODRIVER="dummy",
             ROMM_BASE1=os.path.abspath("build/romstest"), ROMM_BASE2=os.path.abspath("build/romstest2"))
    r=subprocess.run(["qemu-aarch64","-L","sysroot","package/RomMDownloader/RomMDownloader"],
                     capture_output=True,text=True,timeout=180,env=env)
    err=r.stderr+r.stdout
    m=re.search(r'error while loading shared libraries: (\S+?):',err)
    if m:
        print("still missing:",m.group(1)); missing=[m.group(1)]
    else:
        print("APP RAN CLEAN"); print(err[-400:]); break
