#!/usr/bin/env python3
"""Linux fault injection and recovery against the real middleware and SDK."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import tempfile
import time
import zlib
from test_middleware import free_port, http


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--server', type=Path, required=True)
    p.add_argument('--sdk-sample', type=Path, required=True)
    p.add_argument('--host', default='127.0.0.1')
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    passed = []
    with tempfile.TemporaryDirectory(prefix='cldt-recovery-') as tmp:
        work = Path(tmp)
        root = work/'data'
        root.mkdir()
        source, output = work/'source', work/'output'
        source.write_bytes(os.urandom(2*1024*1024))
        digest = hashlib.sha256(source.read_bytes()).digest()
        shim = work/'fault.so'
        subprocess.run(['cc','-shared','-fPIC','-Wall','-Wextra',
                        str(Path(__file__).with_name('fault_io.c')),'-ldl','-o',str(shim)],check=True)
        data, status = free_port(args.host), free_port(args.host)
        cfg = work/'config'
        cfg.write_text(f'bind_ip={args.host}\nport={data}\nroot_dir={root}\n'
            f'status_bind_ip={args.host}\nstatus_port={status}\nio_threads=2\n'
            'auth_token=test-token\nrequire_auth=1\nidle_timeout_sec=1\nlog_transfers=0\n')
        env = dict(os.environ, LD_PRELOAD=str(shim))
        client_env = os.environ.copy()
        client_env.pop('CLDT_TLS_CA',None)
        def wait_ready():
            for _ in range(200):
                assert server.poll() is None, 'server exited'
                try:
                    if http(args.host,status)[0] == 200: return
                except OSError: pass
                time.sleep(.02)
            raise AssertionError('startup timeout')
        def invoke(mode, remote):
            paths = [source,remote] if mode == 'upload' else [remote,output]
            return subprocess.run([str(args.sdk_sample.resolve()),args.host,str(data),
                'test-token',mode,*map(str,paths)],capture_output=True,timeout=10,env=client_env)
        def recovered():
            for _ in range(200):
                state = json.loads(http(args.host,status)[1])
                if not any(state[k] for k in ('active_connections','disk_pending_bytes','disk_pending_ops')): break
                time.sleep(.02)
            else: raise AssertionError('resources did not drain')
            result = invoke('upload','recovered.bin')
            assert result.returncode == 0, result.stderr
            result = invoke('download','recovered.bin')
            assert result.returncode == 0, result.stderr
            assert hashlib.sha256(output.read_bytes()).digest() == digest
        def start_upload(sock, name):
            extra = b'test-token\0'+name.encode()
            raw = struct.pack('<IBBHIQQQI',0x434c4454,2,1,0,len(extra),0,0,source.stat().st_size,0)
            sock.sendall(raw[:36]+struct.pack('<I',zlib.crc32(raw+extra))+extra+b'x'*4096)
            for _ in range(100):
                if list(root.glob('.cldt-stage-*/'+name)): return
                time.sleep(.01)
            raise AssertionError('upload not opened')
        with (work/'log').open('wb') as log:
            server = subprocess.Popen([str(args.server.resolve()),str(cfg)],env=env,stdout=log,stderr=log)
            try:
                wait_ready()
                for remote in ('disk-full.bin','sync-fail.bin','zero-write.bin'):
                    (root/remote).write_bytes(b'previous-version')
                    result = invoke('upload',remote)
                    assert result.returncode != 0 and b'status=2005' in result.stderr, result.stderr
                    assert (root/remote).read_bytes() == b'previous-version'
                    recovered()
                    passed.append(remote+' returns I/O error and recovers')
                for remote in ('interrupted.bin','short-write.bin'):
                    result = invoke('upload',remote)
                    assert result.returncode == 0, result.stderr
                    assert hashlib.sha256((root/remote).read_bytes()).digest() == digest
                    recovered()
                    passed.append(remote+' completes exact bytes despite interrupted/short pwrite')
                (root/'private.bin').write_bytes(b'old')
                (root/'private.bin').chmod(0o600)
                assert invoke('upload','private.bin').returncode == 0
                assert (root/'private.bin').stat().st_mode & 0o777 == 0o600
                passed.append('atomic replacement preserves restrictive file permissions')
                with socket.create_connection((args.host,data),2) as sock:
                    (root/'aborted.bin').write_bytes(b'previous-version')
                    start_upload(sock,'aborted.bin')
                    sock.setsockopt(socket.SOL_SOCKET,socket.SO_LINGER,struct.pack('ii',1,0))
                recovered()
                assert (root/'aborted.bin').read_bytes() == b'previous-version'
                assert invoke('upload','aborted.bin').returncode == 0
                passed.append('RST mid-upload releases pending writes and file lock')
                with socket.create_connection((args.host,data),2) as sock:
                    start_upload(sock,'slow.bin')
                    sock.settimeout(4)
                    while sock.recv(4096): pass
                    recovered()
                passed.append('stalled upload expires and server recovers with peer open')
                with socket.create_connection((args.host,data),2) as sock:
                    (root/'restart.bin').write_bytes(b'previous-version')
                    start_upload(sock,'restart.bin')
                    server.kill()
                    server.wait(5)
                server = subprocess.Popen([str(args.server.resolve()),str(cfg)],env=env,stdout=log,stderr=log)
                wait_ready()
                assert (root/'restart.bin').read_bytes() == b'previous-version'
                assert not list(root.glob('.cldt-stage-*/restart.bin')), 'orphan stage was not reclaimed'
                recovered()
                assert invoke('upload','restart.bin').returncode == 0
                passed.append('SIGKILL mid-upload then restart accepts complete replacement')
            finally:
                if server.poll() is None:
                    server.terminate()
                    try: server.wait(5)
                    except subprocess.TimeoutExpired: server.kill(); server.wait()
    result = dict(passed=len(passed),cases=passed,
        limits='injected ENOSPC/EIO; no real disk exhaustion or power-loss test; interrupted uploads preserve old published files')
    args.output.write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(result),flush=True)


if __name__ == '__main__': main()
