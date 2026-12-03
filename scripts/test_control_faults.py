#!/usr/bin/env python3
"""Fault tests: Redis deadlines/versioning, control responsiveness, TLS stop."""
import argparse
import concurrent.futures
import contextlib
import json
import os
from pathlib import Path
import shutil
import signal
import secrets
import socket
import ssl
import struct
import subprocess
import tempfile
import threading
import time
import zlib
from test_middleware import free_port, http


def wait_for(action, timeout=5):
    deadline = time.monotonic()+timeout
    while time.monotonic()<deadline:
        try:
            value = action()
            if value: return value
        except (OSError,ValueError): pass
        time.sleep(.02)
    raise AssertionError('condition timed out')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--server',type=Path,required=True)
    p.add_argument('--probe',type=Path,required=True)
    p.add_argument('--host',default=os.environ.get('CLDT_CONTROL_TEST_HOST','127.0.0.1'))
    args = p.parse_args()
    host = args.host
    server_bin, probe = str(args.server.resolve()), str(args.probe.resolve())
    # A mock trickles data below the per-recv timeout. Absolute deadline must win.
    with socket.socket() as listener:
        listener.bind((host,0)); listener.listen()
        port = listener.getsockname()[1]
        def mock():
            with listener.accept()[0] as peer:
                peer.recv(4096)
                for byte in b'+PONG\r\n':
                    try: peer.sendall(bytes([byte]))
                    except OSError: break
                    time.sleep(.06)
            with listener.accept()[0] as peer:
                peer.recv(4096); peer.sendall(b'+PONG\r\n')
        thread = threading.Thread(target=mock,daemon=True); thread.start()
        subprocess.run([probe,str(port),'timeout',host],check=True,timeout=3)
        thread.join(2)
    print('PASS Redis absolute deadline, stream invalidation and explicit reconnect',flush=True)

    with tempfile.TemporaryDirectory(prefix='cldt-control-faults-') as tmp:
        work = Path(tmp)
        cert,key = work/'cert.pem',work/'key.pem'
        subprocess.run(['openssl','req','-x509','-newkey','rsa:2048','-nodes','-days','1',
            '-subj','/CN=localhost','-keyout',str(key),'-out',str(cert)],check=True,capture_output=True)
        for mode in ('partial-record','slow-reader','slow-upload'):
            stopped = threading.Event()
            with socket.socket() as backend:
                backend.bind((host,0)); backend.listen()
                backend.settimeout(4)
                backend_port = backend.getsockname()[1]
                tls_port = free_port(host)
                def backend_peer():
                    try:
                        with backend.accept()[0] as peer:
                            peer.settimeout(3)
                            if mode == 'slow-reader':
                                try: peer.sendall(b'x'*(16*1024*1024))
                                except OSError: pass
                            stopped.wait(4)
                    except OSError: pass
                worker = threading.Thread(target=backend_peer,daemon=True); worker.start()
                process = subprocess.Popen([probe,'tls',str(tls_port),str(backend_port),str(cert),str(key),host],
                    stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
                client = None; sender = None
                try:
                    # Logger writes are line buffered/flushed; wait for explicit readiness.
                    for _ in range(10):
                        line = process.stdout.readline()
                        if line.strip() == 'READY': break
                    else: raise AssertionError('TLS helper not ready')
                    ctx = ssl.create_default_context(cafile=str(cert))
                    client = ctx.wrap_socket(socket.create_connection((host,tls_port),2),server_hostname='localhost')
                    if mode == 'partial-record':
                        fd = client.detach(); client = socket.socket(fileno=fd)
                        client.sendall(b'\x17\x03\x03\x00\x80\x00')
                    elif mode == 'slow-upload':
                        client.settimeout(3)
                        def upload():
                            try: client.sendall(b'y'*(16*1024*1024))
                            except OSError: pass
                        sender = threading.Thread(target=upload,daemon=True); sender.start()
                    stdout,stderr = process.communicate(timeout=5)
                    assert process.returncode == 0,(mode,stdout,stderr)
                finally:
                    stopped.set()
                    if client: client.close()
                    if sender: sender.join(4)
                    if process.poll() is None: process.kill(); process.wait()
                    worker.join(4)
            print('PASS TLS stop with '+mode,flush=True)

        redis_server = shutil.which('redis-server') or str(Path.home()/'redis-bin/redis-server')
        redis_cli = shutil.which('redis-cli') or str(Path.home()/'redis-bin/redis-cli')
        if not Path(redis_server).is_file() or not Path(redis_cli).is_file():
            print('SKIP real Redis tests: binaries unavailable',flush=True); return
        redis_port = free_port(host)
        redis_sock = work/'redis.sock'
        redis_password = secrets.token_hex(24)
        redis = subprocess.Popen([redis_server,'--bind',host,'--port',str(redis_port),
            '--requirepass',redis_password,'--save','','--appendonly','no','--dir',str(work),'--unixsocket',str(redis_sock)],
            stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
        service = None
        def redis_cmd(*cmd):
            return subprocess.check_output([redis_cli,'-s',str(redis_sock),'--raw',*map(str,cmd)],
                env=dict(os.environ,REDISCLI_AUTH=redis_password),text=True,timeout=2).strip()
        try:
            wait_for(lambda: redis_sock.exists() and redis.poll() is None)
            # Unix socket addresses our private process; never touches a shared DB.
            assert redis_cmd('PING') == 'PONG'
            subprocess.run([probe,str(redis_port),'version',host,redis_password],check=True,timeout=3)
            print('PASS Redis rejects delayed running/cancelling snapshots after terminal revision',flush=True)
            data,status = free_port(host),free_port(host)
            root = work/'root'; root.mkdir()
            config = work/'config'
            config.write_text(f'bind_ip={host}\nport={data}\nroot_dir={root}\nio_threads=2\n'
                f'status_bind_ip={host}\nstatus_port={status}\nredis_host={host}\n'
                f'redis_port={redis_port}\nredis_db=0\nredis_io_timeout_ms=300\ncluster_lease_sec=3\n'
                f'redis_password={redis_password}\n'
                'node_id=local\nauth_token=secret\nrequire_auth=1\ntask_api_token=admin\nlog_transfers=0\n')
            service = subprocess.Popen([server_bin,str(config)],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
            wait_for(lambda: service.poll() is None and http(host,status)[0] == 200)
            def api(path):
                return http(host,status,f'GET {path} HTTP/1.1\r\nAuthorization: Bearer admin\r\n\r\n'.encode())
            # A remote owner accepts cancellation but never returns a response.
            with socket.socket() as upstream:
                upstream.bind((host,0)); upstream.listen(); upstream.settimeout(4)
                accepted = threading.Event()
                release = threading.Event()
                def stalled_owner():
                    try:
                        with upstream.accept()[0] as peer:
                            peer.recv(4096); accepted.set(); release.wait(3)
                    except OSError: pass
                remote_id = 'b'*32+'-1'
                redis_cmd('SET','cldt:node:remote',json.dumps(dict(id='remote',data_ip=host,
                    data_port=data,status_ip=host,status_port=upstream.getsockname()[1]),separators=(',',':')))
                redis_cmd('SET','cldt:task:'+remote_id,'{"owner_node":"remote"}')
                wait_for(lambda: any(json.loads(api('/owner?path=probe-'+str(i))[1]).get('node_id') == 'remote'
                    for i in range(16)))
                remote_worker = threading.Thread(target=stalled_owner,daemon=True); remote_worker.start()
                try:
                    with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
                        future = pool.submit(http,host,status,
                            f'POST /tasks/{remote_id}/cancel HTTP/1.1\r\nAuthorization: Bearer admin\r\nContent-Length: 0\r\n\r\n'.encode())
                        assert accepted.wait(2)
                        for _ in range(8):
                            start = time.monotonic()
                            assert http(host,status)[0] == 200
                            assert time.monotonic()-start < .25
                        assert future.result(timeout=2)[0] == 503
                finally:
                    release.set(); remote_worker.join(4)
                    redis_cmd('DEL','cldt:node:remote','cldt:task:'+remote_id)
                # Let membership drop the artificial owner before upload tests.
                wait_for(lambda: all(json.loads(api('/owner?path=probe-'+str(i))[1]).get('node_id') == 'local'
                    for i in range(16)))
            print('PASS stalled cross-node cancel does not block health reactor',flush=True)
            # Expire the first Redis call while health stays responsive on reactor.
            os.kill(redis.pid,signal.SIGSTOP)
            try:
                with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
                    futures = [pool.submit(api,'/tasks/'+'a'*32+'-999') for _ in range(4)]
                    time.sleep(.05)
                    latency = []
                    for _ in range(8):
                        start = time.monotonic()
                        assert http(host,status,b'GET /health HTTP/1.1\r\n\r\n')[0] == 200
                        latency.append(time.monotonic()-start)
                    assert max(latency)<.25,latency
                    for future in futures: future.result(timeout=3)
                print('PASS Redis outage does not block health reactor',flush=True)
                # Accumulate async snapshots while Redis is stopped, then stop.
                for i in range(24):
                    with socket.create_connection((host,data),2) as peer:
                        peer.settimeout(2)
                        extra = b'secret\0'+f'file-{i}'.encode()
                        raw = struct.pack('<IBBHIQQQI',0x434c4454,2,1,0,len(extra),0,0,0,0)
                        peer.sendall(raw[:36]+struct.pack('<I',zlib.crc32(raw+extra))+extra)
                        assert peer.recv(40)[5] == 2
                start = time.monotonic(); service.terminate(); service.wait(4)
                assert time.monotonic()-start<3.5
                assert service.returncode == 0
                print('PASS shutdown bounds backlog loss rather than draining every Redis timeout',flush=True)
            finally:
                os.kill(redis.pid,signal.SIGCONT)
        finally:
            if service and service.poll() is None: service.kill(); service.wait()
            if redis.poll() is None:
                os.kill(redis.pid,signal.SIGCONT); redis.terminate(); redis.wait(5)


if __name__ == '__main__': main()
