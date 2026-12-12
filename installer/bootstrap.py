# SPDX-License-Identifier: GPL-2.0-or-later
"""Build tools for a private x86-64 Arch Linux build directory."""
from pathlib import Path
import json, os, subprocess as sp, tempfile, urllib.request
from fetch import digest

ARM = '68B3537F39A313B3E574D06777193F152BDBE6A6'
KEYHASH = '3cb36869edfe413672a6e932cc55d7f8386e1a9d3b38663cfb3bc6fe0d146e21'
OUNCE = 'DFEAE7FA965D1E6C0D41D4D75DB9FDBFA4A4DE29'
LAYERS = [
    'ea5d3216df1fb580c54c016ee13ff58eb965c0a0b0ef08afd8dfd5a1c03e95a8',
    'da5be4661c9ac4e389f9e5f939e58bff7d32bc60569fa7c14e849d5246881691',
]

def run(*a, **kw):
    return sp.run(a,check=True,**kw)

def get(cache,url,sha):
    path=cache/url.split('/')[-1]
    if path.is_file() and sha and digest(path)==sha:
        return path
    print('Fetching',path.name,flush=True)
    part=path.with_name(path.name+'.part')
    try:
        run('curl','-fsSL','--proto','=https','--retry','2','--max-time','600','-o',part,url)
        if sha and digest(part)!=sha:
            raise ValueError(f'SHA-256 mismatch for {path.name}')
        part.replace(path)
        return path
    finally:
        part.unlink(missing_ok=True)

def verify(home,keyfile,files,allowed,revoked=()):
    cmd=['gpg','--no-options','--batch','--homedir',home,'--no-auto-key-retrieve']
    run(*cmd,'--quiet','--import',keyfile)
    for file in files:
        result=run(*cmd,'--status-fd','1','--verify',str(file)+'.sig',file,
                   stdout=sp.PIPE,stderr=sp.PIPE,text=True).stdout
        sig=[l.split() for l in result.splitlines() if l.startswith('[GNUPG:] VALIDSIG ')]
        if (len(sig)!=1 or sig[0][-1] not in allowed or
            {sig[0][2],sig[0][-1]}.intersection(revoked) or
            any(x in result for x in ('EXPKEYSIG','EXPSIG','REVKEYSIG','BADSIG','ERRSIG'))):
            raise ValueError(f'Invalid or unauthorized signature on {file.name}')

def host(root,cache,full):
    out=root/'toolchain/host'
    out.mkdir(parents=True,exist_ok=True)
    files=[]
    for row in (root/'deps/host-toolchain.lock').read_text().splitlines():
        sha,name,pkg,_=row.split()
        if not full and pkg!='qemu-user-static':
            continue
        url=f'https://archive.archlinux.org/packages/{pkg[0]}/{pkg}/{name}'
        files.append(get(cache,url,sha))
        get(cache,url+'.sig',None)
    keys=Path('/usr/share/pacman/keyrings')
    with tempfile.TemporaryDirectory() as home:
        verify(home,keys/'archlinux.gpg',files,{
            '8E1992167465DB5FB045557CB02854ED753E0F1F',
            '034D823DA2055BEE6A6BF0BB25EA6900D9EA5EBC',
            '991F6E3F0765CF6295888586139B09DA5BF0D338'},
            (keys/'archlinux-revoked').read_text().split())
    for file in files:
        run('bsdtar','-xf',file,'-C',out,'usr')

def sdk(root,cache):
    # Only the two layers containing the SDK from devkitpro/devkita64,
    # manifest sha256:82575ea78651b530b2e232bb3799cfd1fe331514e053d5f724bb4b28191fb79d.
    for sha in LAYERS:
        file=cache/(sha+'.tgz')
        if not file.exists() or digest(file)!=sha:
            print('Fetching devkitPro SDK layer',sha[:12],flush=True)
            with urllib.request.urlopen('https://auth.docker.io/token?service=registry.docker.io&scope=repository:devkitpro/devkita64:pull',timeout=45) as r:
                token=json.load(r)['token']
            url='https://registry-1.docker.io/v2/devkitpro/devkita64/blobs/sha256:'+sha
            # curl drops the authorization header on cross-host redirects.
            tmp=file.with_suffix('.part')
            run('curl','-fsSL','--proto','=https','--retry','2','--max-time','900',
                '-H','@-','-o',tmp,url,input=('Authorization: Bearer '+token+'\n').encode())
            if digest(tmp)!=sha:
                raise ValueError('SDK layer hash mismatch')
            tmp.replace(file)
        run('bsdtar','-xf',file,'-C',root,'opt/devkitpro')
    key=get(cache,'https://pkg.ouncebrew.org/ounce.gpg','ada63e4b1d465b0e5768fcdab9042e760ef5c9d25e82c96df592ed2c37a753a3')
    link='https://github.com/ouncebrew/libounce/releases/download/20261127/libounce-20261127-1-any.pkg.tar.zst'
    file=get(cache,link,'5801b39badad7aa0444af3249dc43f84679c4ac61e9da9dcc9abffaad5b35d81')
    import base64
    Path(str(file)+'.sig').write_bytes(base64.b64decode('iHUEABYIAB0WIQTf6uf6ll0ebA1B1Ndduf2/pKTeKQUCawjyEgAKCRBduf2/pKTeKTG4AQC1m/rVQEB56T+glVTJb0CxJYsX9MBGTl2BfcHC5cUsxgD/QtiK16RQTicgMcg2elGMMzBr0vXSI0TklPTn46QD6Ac='))
    with tempfile.TemporaryDirectory() as home:
        verify(home,key,[file],{OUNCE})
    run('bsdtar','-xf',file,'-C',root,'opt/devkitpro/libounce')
