#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build a fresh NX2Linux installation. Never merge with an existing disk."""
import argparse, ctypes, fcntl, json, os, platform, shutil, sys, tempfile
import subprocess as sp
from pathlib import Path
from bootstrap import get, host, sdk, verify, ARM, KEYHASH
from fetch import digest, packages

HERE=Path(__file__).resolve().parent
LANGS='en_US de_DE fr_FR es_ES it_IT pt_BR nl_NL pl_PL'.split()
GIB=1<<30
SRC='NX2Linux-0.5.1-source.tar.gz'
LKL='642b93a78e92460fa95bb9fab0c9ed9565f3173d'
STEP='Preflight'

def step(msg):
    global STEP
    STEP=msg
    print(msg,flush=True)

def check(ok,why):
    if not ok:
        raise ValueError(why)

def target(dest):
    folder=dest/'switch'
    check(dest.is_dir(),'Choose an existing output directory or mounted SD card.')
    check(not folder.is_symlink(),'The switch directory cannot be a symbolic link.')
    if folder.exists():
        check(folder.is_dir() and not any(p.name.casefold()=='nx2linux' for p in folder.iterdir()),
              'NX2Linux already exists. Your disk is safe. Choose an empty destination.')
    check(shutil.disk_usage(dest).free>=9*GIB,'At least 9 GiB free required at destination.')
    return folder

def publish(tree,dest):
    folder=target(dest)
    folder.mkdir(exist_ok=True)
    files=sorted(p for p in tree.rglob('*') if p.is_file())
    sums={p.relative_to(tree):digest(p) for p in files}
    stage=Path(tempfile.mkdtemp(prefix='.nx2-',dir=folder))
    try:
        for i,(name,sha) in enumerate(sums.items(),1):
            print(f'Copying and verifying {i}/{len(files)}  {name}',flush=True)
            out=stage/name
            out.parent.mkdir(exist_ok=True,parents=True)
            with (tree/name).open('rb') as src, out.open('xb') as dst:
                shutil.copyfileobj(src,dst,4<<20)
                dst.flush()
                os.fsync(dst.fileno())
                os.posix_fadvise(dst.fileno(),0,0,os.POSIX_FADV_DONTNEED)
            check(digest(out)==sha,f'Read-back failed for {name}. Check the destination.')
        final=folder/'NX2Linux'
        # Linux renameat2 with RENAME_NOREPLACE prevents an install race.
        libc=ctypes.CDLL(None,use_errno=True)
        if libc.renameat2(-100,os.fsencode(stage),-100,os.fsencode(final),1):
            code=ctypes.get_errno()
            raise OSError(code,os.strerror(code),str(final))
        stage=None
        return final
    finally:
        if stage is not None:
            shutil.rmtree(stage)

def cmd(*args):
    with LOG.open('a') as log:
        print('\n',STEP,*args[:2],file=log,flush=True)
        with sp.Popen(args,stdout=log,stderr=sp.STDOUT) as res:
            while res.poll() is None:
                try:
                    res.wait(timeout=25)
                except sp.TimeoutExpired:
                    print(f"  Still working on {args[1] if args[0]=='bash' else args[0]} ...",flush=True)
    if res.returncode:
        raise ValueError(f'{args[0]} failed ({res.returncode}). See {LOG}\n'+
                         '\n'.join(LOG.read_text(errors='replace').splitlines()[-12:]))

def read_plan():
    plan=json.loads((HERE/'current.json').read_text())
    lock=[line.split() for line in (HERE/'current.lock').read_text().splitlines()]
    check(len(plan)==len(lock)==650 and sorted(plan)==[r[0] for r in lock],'Incomplete package set.')
    for n,v,a in lock:
        version,arch,repo,sha,name,sig=plan[n]
        check((version,arch)==(v,a) and a in ('aarch64','any') and repo in ('core','extra','alarm')
              and name==f'{n}-{v}-{a}.pkg.tar.xz' and '/' not in name and len(sha)==64 and sig,
              f'Inconsistent manifest for {n}')
    check(plan['archlinuxarm-keyring'][3]==KEYHASH,'Unexpected ARM bootstrap keyring.')
    return plan

def build(opt,cache,work):
    step('[1/8] Checking NX2Linux source and package selection')
    check(digest(HERE/SRC)=='fb1ef0c3c869822a1452fd930144c143648fd11850220c16773ad058ceb1217e','Source hash mismatch.')
    cmd('tar','-xzf',HERE/SRC,'-C',work)
    root=work/'NX2Linux-0.5.1'
    os.chdir(root)
    plan=read_plan()
    check(set(plan)=={l.split()[0] for l in (root/'deps/rootfs-packages.lock').read_text().splitlines()
                       if l and not l.startswith('#')},'Package names differ from the approved release.')
    for file in ('make-disk.sh','metadata','build-mesa-softpipe.sh'):
        shutil.copy2(HERE/file,root/'tools'/file)
    step('[2/8] Verifying all 650 Arch Linux ARM downloads from Aachen')
    guest=cache/'guest'
    packages(plan,guest)
    key=guest/plan['archlinuxarm-keyring'][4]
    keydir=root/'toolchain/alarm/keyring-root'
    keydir.mkdir(parents=True)
    cmd('bsdtar','-xf',key,'-C',keydir,'usr')
    with tempfile.TemporaryDirectory() as home:
        verify(home,keydir/'usr/share/pacman/keyrings/archlinuxarm.gpg',[key],{ARM})
    step('[3/8] Checking signed build tools and the pinned SDK')
    host(root,cache,not opt.nro)
    if not opt.nro:
        sdk(root,cache)
        cmd(sys.executable,'-m','venv',work/'venv')
        cmd(work/'venv/bin/python','-m','pip','--isolated','install','--disable-pip-version-check',
            '--only-binary=:all:','--require-hashes','-r',HERE/'requirements.txt')
        os.environ['PATH']=str(work/'venv/bin')+':'+os.environ['PATH']
    step('[4/8] Verifying package signatures and dependencies, installing the guest')
    cmd('bash',HERE/'guest.sh',guest,opt.language)
    r=root/'rootfs'
    db=r/'var/lib/pacman/local'
    actual={p.name for p in db.iterdir() if p.is_dir()}
    check(actual=={n+'-'+row[0] for n,row in plan.items()},'Installed package versions differ from the lock.')
    check(not (r/'etc/pacman.d/gnupg/trustdb.gpg').exists() and not (r/'etc/machine-id').exists(),
          'Unexpected identity in fresh filesystem.')
    if not opt.nro:
        step('[5/8] Building the patched Linux kernel and Mesa softpipe (this takes several minutes)')
        linux=get(cache,'https://codeload.github.com/lkl/linux/tar.gz/'+LKL,
                  'e58bd05e5f5956fa03a4a3a77385813c7b6e009678a767224f4538128aa21ddc')
        src=root/'toolchain/src/lkl'
        src.mkdir(parents=True)
        cmd('tar','xf',linux,'-C',src,'--strip-components=1')
        cmd('bash','tools/build-lkl.sh')
        (root/'cache/src').mkdir(parents=True)
        for link,sha in [
            ('https://archive.mesa3d.org/mesa-26.3.1.tar.xz','4e4e438eac7b840a9383988cbb7c08dad8041da544b9319fc26d319fa7348961'),
            ('https://gitlab.freedesktop.org/wayland/wayland-protocols/-/releases/1.49/downloads/wayland-protocols-1.49.tar.xz','ec4c8f74942d6dff7ace8b4ce4764f0ef9ff618a935d974ea77edee2ad240b14')]:
            shutil.copyfile(get(cache,link,sha),root/'cache/src'/link.split('/')[-1])
        cmd('bash','tools/build-mesa-softpipe.sh')
        step('[6/8] Compiling and validating the release NRO')
        mesa,=root.glob('cache/mesa-*/install/usr/lib/nx2linux/mesa')
        cmd('bash',HERE/'console.sh',mesa)
        nro=root/'build-console/NX2Linux.nro'
    else:
        step('[5–6/8] Checking your original NX2Linux 0.5.1 NRO')
        nro=opt.nro
        check(digest(nro)=='83393d068e439f4550dbcbf5b0d1846515c1b69e885b4544c47569720042f045','Unrecognized 0.5.1 NRO.')
    step('[7/8] Generating eight locales and checking the 8 GiB ext4 disk')
    out=work/'output'
    out.mkdir()
    shutil.copyfile(nro,out/'NX2Linux.nro')
    cmd('bash','tools/make-disk.sh',out/'disk','8')
    check(sorted(p.name for p in (out/'disk').iterdir())==[f'root.{i:03}' for i in range(8)]
          and all(p.stat().st_size==GIB for p in (out/'disk').iterdir()),'Incomplete disk segments.')
    check((r/'etc/locale.conf').read_text().strip()==f'LANG={opt.language}.UTF-8','Wrong language.')
    check('ColorScheme=BreezeDark' in (r/'etc/xdg/kdeglobals').read_text(),'Breeze Dark missing.')
    for lang in LANGS:
        check((r/f'usr/lib/locale/{lang}.utf8/LC_CTYPE').is_file(),f'Missing locale {lang}')
    for file in ['LICENSE','THIRD_PARTY_NOTICES.md','current.lock']:
        shutil.copyfile(HERE/file,out/file)
    (out/'SHA256SUMS').write_text(''.join(f'{digest(f)}  {f.relative_to(out)}\n'
        for f in sorted(out.rglob('*')) if f.is_file()))
    step('[8/8] Verifying destination and reading back every file')
    return publish(out,opt.destination)

def main():
    global LOG
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument('destination',nargs='?',type=Path,default=Path.cwd())
    ap.add_argument('--language',choices=LANGS,default='en_US')
    ap.add_argument('--nro',type=Path,help='Reuse your exact original 0.5.1 release NRO')
    ap.add_argument('--cache',type=Path,default=Path.home()/'.cache/nx2linux-051-local')
    opt=ap.parse_args()
    check(platform.system()=='Linux' and platform.machine()=='x86_64' and os.getuid()!=0,
          'Run as a regular user on x86-64 Arch Linux.')
    os.environ.update(LC_ALL='C.UTF-8',LANG='C.UTF-8',JOBS=str(min(12,os.cpu_count() or 2)))
    for key in ('DEVKITPRO','DEVKITA64','PYTHONPATH','PYTHONHOME','VIRTUAL_ENV'):
        os.environ.pop(key,None)
    opt.destination=opt.destination.resolve()
    target(opt.destination)
    if opt.nro:
        opt.nro=opt.nro.resolve(strict=True)
    needed='bash curl tar bsdtar pacman pacman-key gpg gpgconf bwrap systemd-sysusers unshare mke2fs debugfs e2fsck split trust'
    if not opt.nro:
        needed+=' cmake make ninja git gcc g++ pkg-config patch bison flex wayland-scanner'
    missing=[t for t in needed.split() if not shutil.which(t)]
    check(not missing,'Missing host tools: '+', '.join(missing)+'. See README.md.')
    cache=opt.cache.resolve()
    check(not any(c in str(cache) for c in " \n\t'\":$"),'Choose a simple local --cache path without spaces.')
    cache.mkdir(parents=True,mode=0o700,exist_ok=True)
    check(cache.stat().st_uid==os.getuid() and not cache.stat().st_mode & 0o022,'Use a private cache directory.')
    needed=(23 if opt.nro else 34)+(9 if cache.stat().st_dev==opt.destination.stat().st_dev else 0)
    check(shutil.disk_usage(cache).free>=needed*GIB,f'Free {needed} GiB on the build filesystem.')
    LOG=cache/'build.log'
    with (cache/'lock').open('a') as lock:
        fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
        LOG.write_text('')
        cmd('unshare','-r','true')
        print('Build log:',LOG,flush=True)
        with tempfile.TemporaryDirectory(dir=cache,prefix='build-') as tmp:
            try:
                result=build(opt,cache,Path(tmp))
            finally:
                os.chdir(HERE)
    print(f'Installation verified at {result}. Safely eject the card before removing it.')

if __name__=='__main__':
    try:
        main()
    except KeyboardInterrupt:
        sys.exit('Cancelled. Run again to reuse checked downloads.')
    except Exception as exc:
        sys.exit(f'Installation failed during {STEP}. {exc}')
