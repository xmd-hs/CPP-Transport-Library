#!/usr/bin/env python3
"""Interleave CLDT and authenticated rsync whole-file transfers with receiver fsync."""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import resource
import socket
import statistics
import subprocess
import tempfile
import time
from test_middleware import free_port, http


def cpu(pid):
    fields = Path(f'/proc/{pid}/stat').read_text().rsplit(')',1)[1].split()
    return (int(fields[11])+int(fields[12]))/os.sysconf('SC_CLK_TCK')


def children_cpu():
    r = resource.getrusage(resource.RUSAGE_CHILDREN)
    return r.ru_utime+r.ru_stime


def digest(path):
    with path.open('rb') as f: return hashlib.file_digest(f,'sha256').digest()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--server',type=Path,required=True)
    p.add_argument('--sdk-sample',type=Path,required=True)
    p.add_argument('--host',default='127.0.0.1')
    p.add_argument('--clients',type=int,default=8)
    p.add_argument('--size-mib',type=int,default=32)
    p.add_argument('--rounds',type=int,default=5)
    p.add_argument('--work-dir',type=Path,default=Path('/tmp'))
    p.add_argument('--output',type=Path,required=True)
    args = p.parse_args()
    assert min(args.clients,args.size_mib,args.rounds)>0
    records = []
    with tempfile.TemporaryDirectory(prefix='cldt-rsync-',dir=args.work_dir) as tmp:
        work = Path(tmp)
        storage = work/'storage'
        storage.mkdir()
        source = storage/'source'
        with source.open('wb') as f:
            for _ in range(args.size_mib): f.write(bytes(range(256))*4096)
            f.flush(); os.fsync(f.fileno())
        expected = digest(source)
        cldt_port, rsync_port, status_port = [free_port(args.host) for _ in range(3)]
        cldt_config = work/'cldt.conf'
        cldt_config.write_text(f'bind_ip={args.host}\nport={cldt_port}\nroot_dir={storage}\n'
            f'status_bind_ip={args.host}\nstatus_port={status_port}\nio_threads=4\n'
            f'auth_token=bench-secret\nrequire_auth=1\nmax_connections={args.clients+16}\nlog_transfers=0\n')
        secrets = work/'secrets'
        secrets.write_text('bench:bench-secret\n'); secrets.chmod(0o600)
        rsync_config = work/'rsync.conf'
        rsync_config.write_text(f'pid file = {work}/rsync.pid\nlock file = {work}/rsync.lock\n'
            f'log file = {work}/rsync.log\nport = {rsync_port}\naddress = {args.host}\n'
            'use chroot = no\nsocket options = TCP_NODELAY\nreverse lookup = no\nmax connections = 0\n'
            f'[data]\npath = {storage}\nread only = no\nauth users = bench\nsecrets file = {secrets}\n')
        env = os.environ.copy()
        env.pop('CLDT_TLS_CA',None)
        env['RSYNC_PASSWORD'] = 'bench-secret'
        servers = []
        with (work/'log').open('wb') as log:
            try:
                servers.append(subprocess.Popen([str(args.server.resolve()),str(cldt_config)],stdout=log,stderr=log))
                servers.append(subprocess.Popen(['rsync','--daemon','--no-detach','--config',str(rsync_config)],stdout=log,stderr=log))
                for port in (cldt_port,rsync_port):
                    for _ in range(200):
                        assert all(s.poll() is None for s in servers)
                        try:
                            with socket.create_connection((args.host,port),.1): break
                        except OSError: time.sleep(.02)
                    else: raise AssertionError('startup timeout')
                for trial in range(-1,args.rounds):
                    order = ('cldt','rsync') if trial%2 else ('rsync','cldt')
                    for kind in order:
                        for mode in ('upload','download'):
                            def transfer(i):
                                remote = f'upload-{kind}-{i}'
                                target = storage/remote if mode=='upload' else work/f'download-{kind}-{i}'
                                if kind=='cldt':
                                    paths = (source,remote) if mode=='upload' else ('source',target)
                                    cmd = [str(args.sdk_sample.resolve()),args.host,str(cldt_port),'bench-secret',mode,*map(str,paths)]
                                else:
                                    url = f'rsync://bench@{args.host}:{rsync_port}/data/'
                                    paths = (source,url+remote) if mode=='upload' else (url+'source',target)
                                    cmd = ['rsync','--whole-file','--ignore-times','--fsync',
                                           '--sockopts=TCP_NODELAY',*map(str,paths)]
                                r = subprocess.run(cmd,capture_output=True,timeout=120,env=env)
                                assert r.returncode==0, r.stderr
                                return target
                            before = children_cpu()
                            backend_before = cpu(servers[0].pid)
                            started = time.monotonic()
                            with concurrent.futures.ThreadPoolExecutor(max_workers=args.clients) as pool:
                                targets = list(pool.map(transfer,range(args.clients)))
                            elapsed = time.monotonic()-started
                            # CPU scopes differ; compare throughput only.
                            time.sleep(.02)
                            backend_cpu = cpu(servers[0].pid)-backend_before if kind=='cldt' else None
                            client_cpu = children_cpu()-before
                            for target in targets:
                                assert digest(target)==expected
                                target.unlink()
                            records.append(dict(trial=trial,warmup=trial<0,kind=kind,mode=mode,
                                seconds=elapsed,mib_per_second=args.clients*args.size_mib/elapsed,
                                client_cpu_seconds=client_cpu,backend_cpu_seconds=backend_cpu,sha256='PASS'))
                            print(json.dumps(records[-1]),flush=True)
            finally:
                for s in servers:
                    if s.poll() is None:
                        s.terminate()
                        try: s.wait(5)
                        except subprocess.TimeoutExpired: s.kill(); s.wait()
    summary = {}
    for kind in ('cldt','rsync'):
        for mode in ('upload','download'):
            rows = [r for r in records if not r['warmup'] and r['kind']==kind and r['mode']==mode]
            summary[kind+'_'+mode] = statistics.median(r['mib_per_second'] for r in rows)
    result = dict(summary_median_mib_s=summary,records=records,clients=args.clients,size_mib=args.size_mib,
        work_dir=str(args.work_dir),rsync_version=subprocess.check_output(['rsync','--version'],text=True).splitlines()[0],
        conditions='Plain TCP, authenticated, full files, no compression/delta, process startup included; '
        'both receivers fsync before success; warmup excluded; same source/filesystem, no cache drops; '
        'rsync includes its protocol/checksum overhead; no claim of equivalent security/features; '
        'CPU is not comparable: rsync worker CPU excluded, throughput only comparison')
    args.output.write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(result['summary_median_mib_s']),flush=True)


if __name__=='__main__': main()
