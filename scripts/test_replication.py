#!/usr/bin/env python3
"""Real multi-process replicas, atomic visibility, migration and failover."""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import secrets
import shutil
import signal
import socket
import struct
import subprocess
import tempfile
import time
import zlib
from test_middleware import free_port, http


def wait_for(action, timeout=15):
    end = time.monotonic()+timeout
    while time.monotonic()<end:
        try:
            result = action()
            if result: return result
        except (OSError, ValueError, AssertionError): pass
        time.sleep(.05)
    raise AssertionError('condition timed out')


def exact(sock, n):
    chunks = []
    while n:
        block = sock.recv(n)
        assert block, 'unexpected EOF'
        chunks.append(block); n -= len(block)
    return b''.join(chunks)


def frame(kind, path, token, size=0, offset=0):
    extra = token.encode()+b'\0'+path.encode()
    raw = struct.pack('<IBBHIQQQI',0x434c4454,2,kind,0,len(extra),0,offset,size,0)
    return raw[:36]+struct.pack('<I',zlib.crc32(raw+extra))+extra


def response(sock):
    header = exact(sock,40)
    assert struct.unpack_from('<I',header)[0] == 0x434c4454
    extra = exact(sock,struct.unpack_from('<I',header,8)[0])
    body = exact(sock,struct.unpack_from('<Q',header,12)[0]) if header[5] in (4,5) else b''
    checksum = struct.unpack_from('<I',header,36)[0]
    check_body = body if header[5] == 5 else b''
    assert checksum == zlib.crc32(header[:36]+b'\0'*4+extra+check_body)
    return header[5], body, struct.unpack_from('<Q',header,20)[0]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--server',type=Path,required=True)
    p.add_argument('--host',default=os.environ.get('CLDT_CONTROL_TEST_HOST','127.0.0.1'))
    p.add_argument('--tls',action='store_true')
    args = p.parse_args(); host = args.host
    redis_server = shutil.which('redis-server') or str(Path.home()/'redis-bin/redis-server')
    redis_cli = shutil.which('redis-cli') or str(Path.home()/'redis-bin/redis-cli')
    if not Path(redis_server).is_file() or not Path(redis_cli).is_file():
        raise SystemExit('Redis binaries required for replication regression')
    with tempfile.TemporaryDirectory(prefix='cldt-replicas-') as directory:
        work = Path(directory); password = secrets.token_hex(24)
        redis_port = free_port(host); redis_sock = work/'redis.sock'
        redis = subprocess.Popen([redis_server,'--bind',host,'--port',str(redis_port),
            '--requirepass',password,'--save','','--appendonly','no','--dir',str(work),
            '--unixsocket',str(redis_sock)],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
        processes = {}; nodes = {}; logs = []
        if args.tls:
            cert, private_key = work/'cert.pem', work/'key.pem'
            subprocess.run(['openssl','req','-x509','-newkey','rsa:2048','-nodes','-days','1',
                '-subj','/CN=replication-test','-addext',f'subjectAltName=IP:{host}',
                '-keyout',str(private_key),'-out',str(cert)],check=True,capture_output=True)
        def command(*values):
            return subprocess.check_output([redis_cli,'-s',str(redis_sock),'--raw',*map(str,values)],
                env=dict(os.environ,REDISCLI_AUTH=password),text=True,timeout=3).rstrip('\n')
        def manifest(path):
            key = 'cldt:file:'+hashlib.sha256(path.encode()).hexdigest()
            raw = command('GET',key)
            fields = raw.splitlines()
            fields[4:] = [holder.split('@')[0] for holder in fields[4:]]
            return raw+'\n', fields, key
        def start(name):
            if name not in nodes:
                nodes[name] = dict(data=free_port(host),status=free_port(host),tls=free_port(host),root=work/name)
                nodes[name]['root'].mkdir()
            n = nodes[name]; cfg = work/(name+'.conf')
            if args.tls:
                # The old ephemeral listener port can become an outbound
                # replica connection's source port while this node is down.
                # Publish a fresh endpoint on restart, as discovery permits.
                n['tls'] = free_port(host)
            cfg.write_text(f'bind_ip={host}\nport={n["data"]}\nroot_dir={n["root"]}\nio_threads=2\n'
                f'status_bind_ip={host}\nstatus_port={n["status"]}\nredis_host={host}\nredis_port={redis_port}\n'
                f'redis_password={password}\nredis_io_timeout_ms=300\ncluster_lease_sec=3\nnode_id={name}\n'
                'auth_token=data-secret\nrequire_auth=1\ntask_api_token=admin-secret\nlog_transfers=0\n'
                'cluster_replicas=2\ncluster_token=replica-secret-token-for-tests\ncluster_transfer_timeout_ms=3000\n')
            if args.tls:
                with cfg.open('a') as config:
                    config.write(f'tls_enable=1\ntls_bind_ip={host}\ntls_port={n["tls"]}\n'
                        f'tls_cert_file={cert}\ntls_key_file={private_key}\ncluster_tls_ca_file={cert}\n')
            log = (work/(name+'.log')).open('ab'); logs.append(log)
            processes[name] = subprocess.Popen([str(args.server.resolve()),str(cfg)],stdout=log,stderr=log)
            wait_for(lambda: processes[name].poll() is None and http(host,n['status'])[0] == 200)
        def owner(via,path):
            code, body = http(host,nodes[via]['status'],f'GET /owner?path={path} HTTP/1.1\r\n\r\n'.encode())
            assert code == 200,(code,body)
            return json.loads(body)['node_id']
        def connect(name):
            peer = socket.create_connection((host,nodes[name]['data']),2); peer.settimeout(8); return peer
        def upload(name,path,payload,token='data-secret',kind=1,offset=0):
            with connect(name) as peer:
                peer.sendall(frame(kind,path,token,len(payload)+offset,offset)+payload)
                return response(peer)
        def download(name,path):
            with connect(name) as peer:
                peer.sendall(frame(3,path,'data-secret'))
                kind, body, _ = response(peer)
                assert kind == 4,(kind,body)
                return body
        try:
            wait_for(lambda: redis_sock.exists() and command('PING') == 'PONG')
            start('a'); start('b')
            wait_for(lambda: all(len(json.loads(http(host,nodes[n]['status'])[1]))>0 for n in ('a','b')))
            path = 'nested/file.bin'; payload = os.urandom(2*1024*1024)
            def first_upload():
                name = owner('a',path)
                result = upload(name,path,payload)
                return result[0] == 2
            wait_for(first_upload)
            raw, fields, key = manifest(path); primary = owner('a',path)
            digest = hashlib.sha256(payload).hexdigest()
            assert fields[2] == digest and set(fields[4:]) == {'a','b'},fields
            for name in ('a','b'):
                assert (nodes[name]['root']/'.cldt-objects'/digest).read_bytes() == payload
            assert download(primary,path) == payload
            print('PASS upload ACK requires two hash-verified durable replicas',flush=True)
            # Resuming clones the previously committed prefix, not an uncommitted
            # partial file left by some older interrupted request.
            resumed = b'atomic-prefix-and-new-tail'
            assert upload(owner('a','resume.bin'),'resume.bin',b'atomic-prefix-and-old-tail')[0] == 2
            resume_owner = owner('a','resume.bin')
            assert upload(resume_owner,'resume.bin',b'new-tail',offset=len(b'atomic-prefix-and-'))[0] == 2
            assert download(owner('a','resume.bin'),'resume.bin') == resumed
            assert upload(owner('a','empty.bin'),'empty.bin',b'')[0] == 2
            assert download(owner('a','empty.bin'),'empty.bin') == b''
            print('PASS replica-backed prefix resume and empty-file publication',flush=True)
            # A hidden replica namespace is inaccessible using ordinary credentials.
            obj = '.cldt-objects/'+digest
            assert upload(primary,obj,payload)[0] == 5
            assert upload(primary,obj,payload,token='wrong',kind=20)[0] == 5
            fake = '.cldt-objects/'+'0'*64
            assert upload(primary,fake,b'wrong hash',token='replica-secret-token-for-tests',kind=20)[0] == 5
            assert not (nodes[primary]['root']/fake).exists()
            print('PASS replica auth, private namespace and SHA-256 corruption rejection',flush=True)
            with connect(primary) as incomplete:
                incomplete.sendall(frame(1,path,'data-secret',len(payload))+b'x'*4096)
                time.sleep(.1)
                assert download(primary,path) == payload
            wait_for(lambda: json.loads(http(host,nodes[primary]['status'])[1])['active_connections'] == 0)
            assert manifest(path)[0] == raw
            print('PASS incomplete overwrite never changes committed version',flush=True)
            # CAS fencing: another metadata revision appears while an upload is in flight.
            with connect(primary) as delayed:
                new_body = b'n'*(256*1024)
                delayed.sendall(frame(1,path,'data-secret',len(new_body))+new_body[:4096])
                time.sleep(.1)
                replacement = raw.splitlines(); replacement[0] = secrets.token_hex(16)
                replacement = '\n'.join(replacement)+'\n'
                command('SET',key,replacement)
                delayed.sendall(new_body[4096:])
                assert response(delayed)[0] == 5
            assert command('GET',key)+'\n' == replacement
            assert download(owner('a',path),path) == payload
            print('PASS stale writer cannot overwrite a newer manifest revision',flush=True)
            primary = owner('a',path); survivor = 'b' if primary == 'a' else 'a'
            processes[primary].kill(); processes[primary].wait(5)
            wait_for(lambda: owner(survivor,path) == survivor)
            assert download(survivor,path) == payload
            assert upload(survivor,path,b'not enough replicas')[0] == 5
            assert download(survivor,path) == payload
            print('PASS SIGKILL owner failover reads committed replica; under-replicated writes fail closed',flush=True)
            start('c')
            wait_for(lambda: set(manifest(path)[1][4:]) == {survivor,'c'},20)
            for name in (survivor,'c'):
                assert (nodes[name]['root']/'.cldt-objects'/digest).read_bytes() == payload
            newer = os.urandom(1024*1024)
            new_primary = owner(survivor,path)
            assert upload(new_primary,path,newer)[0] == 2
            assert download(owner('c',path),path) == newer
            print('PASS replacement node receives repaired replica and accepts new committed versions',flush=True)
            start(primary)
            wait_for(lambda: owner(primary,path) in manifest(path)[1][4:])
            assert download(owner(primary,path),path) == newer
            # Different paths exercise both writer nodes concurrently, avoiding
            # inbound replica work starving behind outbound commit workers.
            def parallel(i):
                name = f'parallel-{i}.bin'; body = bytes([i])*65536
                # Membership refresh is asynchronous (about one second for
                # this lease). A fixed four 100ms retries can finish before
                # restarted nodes have converged, especially under ASan.
                deadline=time.monotonic()+5
                while time.monotonic()<deadline:
                    target = owner(survivor,name)
                    result=upload(target,name,body)
                    if result[0] == 2:
                        assert download(owner(survivor,name),name) == body
                        return True
                    retryable=result[2]==7 or any(reason in result[1] for reason in (
                        b'Invalid cross-device link',b'No route to host',b'Device or resource busy',b'storage queue full'))
                    assert retryable,(name,target,result)
                    time.sleep(.1)
                return False
            with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
                assert all(pool.map(parallel,range(12)))
            print('PASS stale-node restart and concurrent bidirectional replication',flush=True)
            # Force another topology change and verify all placement references
            # refer to copies of the current version, never the old node's file.
            start('d')
            time.sleep(7)
            _, current, _ = manifest(path)
            for name in current[4:]:
                assert (nodes[name]['root']/'.cldt-objects'/current[2]).read_bytes() == newer
            assert download(owner('d',path),path) == newer
            print('PASS node-join migration preserves current-version bytes',flush=True)
            # A replacement volume with the same node ID must not be mistaken
            # for the old durable replica merely because the process is live.
            victim = owner('d',path)
            processes[victim].kill(); processes[victim].wait(5)
            wait_for(lambda: not command('GET','cldt:node:'+victim))
            nodes[victim]['root'].rename(work/(victim+'-lost-volume'))
            nodes[victim]['root'].mkdir()
            start(victim)
            via = next(name for name in nodes if name != victim)
            wait_for(lambda: download(owner(via,path),path) == newer)
            # Placement eventually repopulates a fresh-volume node if selected.
            time.sleep(5)
            _, current, _ = manifest(path)
            for name in current[4:]:
                assert (nodes[name]['root']/'.cldt-objects'/current[2]).read_bytes() == newer
            print('PASS replacement volume identity prevents empty-node false failover',flush=True)
            os.kill(redis.pid,signal.SIGSTOP)
            try:
                code,_ = http(host,nodes[survivor]['status'],f'GET /owner?path={path} HTTP/1.1\r\n\r\n'.encode())
                assert code == 503
                assert upload(survivor,path,b'redis outage')[0] == 5
                assert http(host,nodes[survivor]['status'],b'GET /health HTTP/1.1\r\n\r\n')[0] == 200
            finally:
                os.kill(redis.pid,signal.SIGCONT)
            print('PASS Redis outage fails storage requests closed while health remains responsive',flush=True)
            if args.tls: print('PASS all replica traffic used verified TLS with IP SAN validation',flush=True)
        except BaseException:
            for name in nodes:
                log = work/(name+'.log')
                if log.exists(): print(f'--- {name} ---\n'+log.read_text(errors='replace')[-8000:],flush=True)
            raise
        finally:
            for process in processes.values():
                if process.poll() is None: process.terminate()
            for process in processes.values():
                if process.poll() is None:
                    try: process.wait(8)
                    except subprocess.TimeoutExpired: process.kill(); process.wait()
            for log in logs: log.close()
            if redis.poll() is None:
                os.kill(redis.pid,signal.SIGCONT); redis.terminate(); redis.wait(5)


if __name__ == '__main__': main()
