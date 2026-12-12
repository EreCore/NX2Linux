# SPDX-License-Identifier: GPL-2.0-or-later
import concurrent.futures as futures
import base64, hashlib, http.client, os, threading, time, urllib.parse
from pathlib import Path

MIRROR = 'de3.mirror.archlinuxarm.org'
local = threading.local()

def digest(path):
    with open(path, 'rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()

def download(path, url, expected=None, limit=200_000_000):
    if expected and path.is_file() and digest(path)==expected:
        return
    tmp=path.with_suffix(path.suffix+'.part')
    for attempt in range(3):
        try:
            if not getattr(local,'connection',None):
                local.connection=http.client.HTTPSConnection(MIRROR,timeout=45)
            conn=local.connection
            conn.request('GET',urllib.parse.quote('/aarch64/'+url,safe='/+@'))
            with conn.getresponse() as resp:
                if resp.status!=200:
                    raise OSError(f'HTTP {resp.status} for {url}')
                with tmp.open('wb') as out:
                    while block:=resp.read(256*1024):
                        out.write(block)
                        if out.tell()>limit:
                            raise ValueError(f'Excessive size for {url}')
            if expected and digest(tmp)!=expected:
                raise ValueError(f'SHA-256 mismatch for {url}')
            tmp.replace(path)
            return
        except (http.client.HTTPException,OSError) as exc:
            local.connection=None
            if attempt==2 or 'HTTP 404' in str(exc):
                raise
            time.sleep(1+attempt)
        finally:
            tmp.unlink(missing_ok=True)

def packages(plan,cache):
    cache.mkdir(parents=True,exist_ok=True)
    def get(row):
        version,arch,repo,sha,name,sig=row
        download(cache/name, repo+'/'+name,sha)
        (cache/(name+'.sig')).write_bytes(base64.b64decode(sig,validate=True))
    with futures.ThreadPoolExecutor(5) as pool:
        jobs={pool.submit(get,row):key for key,row in plan.items()}
        errors=[]
        for i,job in enumerate(futures.as_completed(jobs),1):
            if job.exception():
                errors.append(f'{jobs[job]}: {job.exception()}')
            if i%25==0 or i==len(plan):
                print(f'Checked {i}/{len(plan)} downloads, {len(errors)} errors',flush=True)
        if errors:
            raise ValueError('Package retrieval failed. Retry or obtain a newer tested manifest.\n'+'\n'.join(errors))
