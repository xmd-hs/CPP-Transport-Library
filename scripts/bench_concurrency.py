#!/usr/bin/env python3
"""Mixed SDK bulk downloads and stat latency against middleware (Linux)."""
import argparse
import concurrent.futures
import hashlib
import json
from pathlib import Path
import socket
import subprocess
import tempfile
import threading
import time
import urllib.request
import os
import sys


def percentile(values, fraction):
    return sorted(values)[min(len(values)-1, int((len(values)-1)*fraction))]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--server', type=Path, required=True)
    p.add_argument('--sdk-sample', type=Path, required=True)
    p.add_argument('--host', default='127.0.0.1')
    p.add_argument('--clients', type=int, default=32)
    p.add_argument('--size-mib', type=int, default=16)
    p.add_argument('--waves', type=int, default=3)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--label', default='bounded-reactor')
    p.add_argument('--mode', choices=('upload','download','mixed'), default='download')
    p.add_argument('--work-dir', type=Path, default=Path('/dev/shm'))
    p.add_argument('--tls', action='store_true')
    p.add_argument('--idle-seconds', type=float, default=1)
    p.add_argument('--duration-seconds', type=float, default=0)
    p.add_argument('--library', type=Path, help='Probe with a reused SDK instance instead of spawning processes')
    args = p.parse_args()
    assert min(args.clients, args.size_mib, args.waves) > 0
    with tempfile.TemporaryDirectory(prefix='cldt-concurrency-', dir=args.work_dir) as tmp:
        root = Path(tmp)
        source = root/'source'
        with source.open('wb') as f:
            for _ in range(args.size_mib): f.write(bytes(range(256))*4096)
        expected = hashlib.sha256(source.read_bytes()).digest()
        with socket.socket() as sock:
            sock.bind((args.host, 0)); port = sock.getsockname()[1]
        with socket.socket() as sock:
            sock.bind((args.host, 0)); status_port = sock.getsockname()[1]
        cfg = root/'config'
        cfg.write_text(f'bind_ip={args.host}\nport={port}\nroot_dir={root}\nio_threads=4\n'
            f'max_connections={args.clients+16}\nauth_token=bench\nrequire_auth=1\n'
            f'status_bind_ip={args.host}\nstatus_port={status_port}\nlog_transfers=0\n')
        latencies, probe_errors, samples = [], [], []
        stop = threading.Event()
        active = threading.Event()
        peaks = dict(backend_rss_kib=0, backend_fds=0, disk_pending_bytes=0, disk_pending_ops=0,
                     backend_threads=0)
        baseline = {}
        def resources(pid):
            fields = {}
            for line in Path(f'/proc/{pid}/status').read_text().splitlines():
                key, _, value = line.partition(':')
                if key in ('VmRSS','Threads'): fields[key] = int(value.split()[0])
            ticks = Path(f'/proc/{pid}/stat').read_text().rsplit(')',1)[1].split()
            return dict(backend_rss_kib=fields.get('VmRSS',0),backend_threads=fields.get('Threads',0),
                        backend_cpu_seconds=(int(ticks[11])+int(ticks[12]))/os.sysconf('SC_CLK_TCK'),
                        backend_fds=len(list(Path(f'/proc/{pid}/fd').iterdir())))
        gateway = None
        client_port = port
        environment = os.environ.copy()
        environment.pop('CLDT_TLS_CA', None)
        if args.tls:
            sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'transport/sdk/tests'))
            from security_regression import certs
            certs(root)
            with socket.socket() as sock:
                sock.bind((args.host,0)); client_port = sock.getsockname()[1]
            gateway_config = root/'stunnel.conf'
            gateway_config.write_text(f'foreground=yes\npid=\n[cldt]\naccept={args.host}:{client_port}\n'
                f'connect={args.host}:{port}\ncert={root}/server.pem\nkey={root}/server.key\nsslVersionMin=TLSv1.2\n')
            environment['CLDT_TLS_CA'] = str(root/'ca.pem')
            environment['CLDT_TLS_SERVER_NAME'] = 'localhost'
        def command(mode, *paths):
            return [str(args.sdk_sample.resolve()), args.host, str(client_port), 'bench', mode, *map(str, paths)]
        def probe():
            client = None
            try:
                if args.library:
                    sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'transport/sdk/tests'))
                    from security_regression import Client, load
                    client = Client(load(args.library.resolve()),client_port,
                        ca=root/'ca.pem' if args.tls else None, token=b'bench',host=args.host.encode())
                    client.options.connect_timeout_ms = client.options.io_timeout_ms = 10000
                    assert client.configure() == 0
                while not stop.is_set():
                    if not active.wait(.05): continue
                    start = time.monotonic()
                    try:
                        if client:
                            assert client.submit(remote=b'source') == 0
                            client.wait()
                        else:
                            r = subprocess.run(command('stat', 'source'), capture_output=True, timeout=10,env=environment)
                            assert r.returncode == 0, r.stderr.decode(errors='replace')
                        if active.is_set(): latencies.append((time.monotonic()-start)*1000)
                    except Exception as exc: probe_errors.append(str(exc))
                    stop.wait(.01)
            except Exception as exc: probe_errors.append('probe setup: '+str(exc))
            finally:
                if client: client.close()
        def monitor():
            while not stop.wait(.05):
                try:
                    snapshot = resources(server.pid)
                    with urllib.request.urlopen(f'http://{args.host}:{status_port}/status',timeout=2) as response:
                        status = json.loads(response.read())
                    snapshot.update(disk_pending_bytes=status['disk_pending_bytes'],disk_pending_ops=status['disk_pending_ops'])
                    assert snapshot['disk_pending_bytes'] <= 64*1024*1024 and snapshot['disk_pending_ops'] <= 1024
                    for key, value in snapshot.items(): peaks[key] = max(peaks.get(key,0),value)
                except Exception as exc: probe_errors.append('monitor: '+str(exc))
        with (root/'log').open('wb') as log:
            server = subprocess.Popen([str(args.server.resolve()), str(cfg)], stdout=log, stderr=log)
            thread = None
            monitor_thread = None
            try:
                for _ in range(100):
                    assert server.poll() is None
                    try:
                        with socket.create_connection((args.host, port), .1): break
                    except OSError: time.sleep(.03)
                if args.tls:
                    gateway = subprocess.Popen(['stunnel',str(gateway_config)],stdout=log,stderr=log)
                    for _ in range(100):
                        assert gateway.poll() is None
                        try:
                            with socket.create_connection((args.host,client_port),.1): break
                        except OSError: time.sleep(.03)
                thread = threading.Thread(target=probe)
                baseline = resources(server.pid)
                monitor_thread = threading.Thread(target=monitor)
                thread.start()
                monitor_thread.start()
                started_run = time.monotonic()
                wave = 0
                while wave < args.waves or time.monotonic()-started_run < args.duration_seconds:
                    def transfer(i):
                        target = root/f'out-{i}'
                        started = time.monotonic()
                        mode = ('upload' if i % 2 else 'download') if args.mode == 'mixed' else args.mode
                        paths = ('source',target) if mode == 'download' else (source, f'out-{i}')
                        result = subprocess.run(command(mode,*paths), capture_output=True, timeout=60,env=environment)
                        return target, result.returncode, time.monotonic()-started, result.stderr.decode(errors='replace')
                    start = time.monotonic()
                    active.set()
                    with concurrent.futures.ThreadPoolExecutor(max_workers=args.clients) as pool:
                        results = list(pool.map(transfer,range(args.clients)))
                    elapsed = time.monotonic()-start
                    active.clear()
                    for target, code, _, error in results:
                        assert code == 0, (wave, target, code, error, server.poll(),
                                           (root/'log').read_text(errors='replace')[-4000:])
                        with target.open('rb') as f: assert hashlib.file_digest(f,'sha256').digest() == expected
                        target.unlink()
                    samples.append(dict(wave=wave, seconds=elapsed,
                        mib_per_second=args.clients*args.size_mib/elapsed,
                        max_client_seconds=max(r[2] for r in results), resources=resources(server.pid)))
                    wave += 1
                with urllib.request.urlopen(f'http://{args.host}:{status_port}/status',timeout=3) as response:
                    status = json.loads(response.read())
                time.sleep(args.idle_seconds)
                final_resources = resources(server.pid)
                run_seconds = time.monotonic()-started_run
                with urllib.request.urlopen(f'http://{args.host}:{status_port}/status',timeout=3) as response:
                    final_status = json.loads(response.read())
            finally:
                stop.set()
                if thread: thread.join(12)
                if monitor_thread: monitor_thread.join(3)
                if gateway:
                    gateway.terminate()
                    try: gateway.wait(5)
                    except subprocess.TimeoutExpired: gateway.kill(); gateway.wait()
                server.terminate()
                try: server.wait(5)
                except subprocess.TimeoutExpired: server.kill(); server.wait()
        assert latencies and not probe_errors, probe_errors
        result = dict(label=args.label, mode=args.mode, clients=args.clients, size_mib=args.size_mib, waves=len(samples),
            sha256='PASS', stat_failures=len(probe_errors), stat_samples=len(latencies),
            stat_p50_ms=percentile(latencies,.5),stat_p95_ms=percentile(latencies,.95),
            stat_p99_ms=percentile(latencies,.99), records=samples,
            disk_capacity_rejections=status['disk_capacity_rejections'],
            tls=args.tls, work_dir=str(args.work_dir),disk_workers=os.environ.get('MUDUO_DISK_IO_WORKERS','2'),
            latency_scope='only probes completed during transfer waves; handshake included',
            probe_kind='reused SDK instance' if args.library else 'SDK process per request',
            run_seconds=run_seconds, transfer_seconds=sum(s['seconds'] for s in samples),
            sampled_peaks=peaks, backend_before=baseline, backend_after=final_resources,
            idle_seconds=args.idle_seconds, final_status=final_status,
            resource_scope='backend only; 50ms sampling may miss peaks; SDK processes/gateway/tmpfs page cache excluded',
            conditions='local test, SYNC, process startup included; no production capacity claim')
        args.output.write_text(json.dumps(result,indent=2)+'\n')
        print(json.dumps(result),flush=True)


if __name__ == '__main__': main()
