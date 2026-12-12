#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Maintainer tool. Prepare a whole candidate lock outside the installer."""
import argparse, base64, json, re, subprocess, tarfile
from pathlib import Path
from fetch import download, digest
from bootstrap import KEYHASH

HERE=Path(__file__).resolve().parent
REPOS=('core','extra','alarm')

def snapshot(folder):
    folder.mkdir()
    result={}
    for repo in REPOS:
        path=folder/(repo+'.db')
        download(path,repo+'/'+path.name,limit=64<<20)
        result[repo]=digest(path)
    return result

def resolve(out):
    db=out/'database'
    db.mkdir()
    (db/'local').mkdir()
    before=snapshot(db/'sync')
    with tarfile.open(HERE/'NX2Linux-0.5.1-source.tar.gz') as src:
        lock=src.extractfile('NX2Linux-0.5.1/deps/rootfs-packages.lock').read().decode()
        conf=src.extractfile('NX2Linux-0.5.1/rootfs-build/pacman-alarm.conf').read()
    (out/'pacman.conf').write_bytes(conf)
    old={n:v for n,v,a in (line.split() for line in lock.splitlines() if line and not line.startswith('#'))}
    rows=subprocess.check_output(['pacman','--config',out/'pacman.conf','--dbpath',db,'--noconfirm',
        '-Sp','--print-format','%r %n %v %a %h',*sorted(old)],text=True)
    expect={n:(r,v,a,h) for r,n,v,a,h in (row.split() for row in rows.splitlines())}
    if set(expect)!=set(old):
        raise ValueError('Dependency set changed. Review added and removed packages before testing.')
    plan={}
    for repo in REPOS:
        with tarfile.open(db/'sync'/(repo+'.db'),'r|*') as tar:
            for entry in tar:
                if not entry.isfile() or not entry.name.endswith('/desc'):
                    continue
                fields=dict(block.split('\n',1) for block in tar.extractfile(entry).read().decode().strip().split('\n\n') if '\n' in block)
                n=fields['%NAME%']
                if n not in expect or expect[n][0]!=repo:
                    continue
                v,a,h,f,s=[fields['%'+x+'%'] for x in ('VERSION','ARCH','SHA256SUM','FILENAME','PGPSIG')]
                if (n in plan or expect[n]!=(repo,v,a,h) or a not in ('any','aarch64') or
                    not re.fullmatch('[a-f0-9]{64}',h) or not re.fullmatch('[a-zA-Z0-9._+@:-]+',f)
                    or f!=f'{n}-{v}-{a}.pkg.tar.xz' or not base64.b64decode(s,validate=True)):
                    raise ValueError(f'Unexpected metadata for {n}')
                plan[n]=[v,a,repo,h,f,s]
    if set(plan)!=set(old) or plan['archlinuxarm-keyring'][3]!=KEYHASH:
        raise ValueError('Incomplete set or changed bootstrap keyring. Stop for review.')
    if before!=snapshot(out/'recheck'):
        raise ValueError('Mirror changed while resolving. Retry the complete operation.')
    (out/'current.json').write_text(json.dumps(plan))
    (out/'current.lock').write_text(''.join(f'{n} {v} {a}\n' for n,(v,a,*_) in sorted(plan.items())))
    (out/'delta.tsv').write_text(''.join(f'{n}\t{old[n]}\t{v}\n' for n,(v,*_) in sorted(plan.items()) if v!=old[n]))
    (out/'db.sha256').write_text(''.join(f'{h}  db/{r}.db\n' for r,h in sorted(before.items())))
    print(f'{len(plan)} packages resolved. Verify signatures and test the complete candidate before use.')

if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('new_directory',type=Path)
    folder=parser.parse_args().new_directory.resolve()
    folder.mkdir(mode=0o700)
    resolve(folder)
