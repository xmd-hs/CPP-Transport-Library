#!/usr/bin/env python3
"""Exercise middleware policy, HTTP bounds, metrics, and SDK data transfers."""
import argparse
import contextlib
import hashlib
import json
import os
from pathlib import Path
import socket
import subprocess
import struct
import zlib
import tempfile
import time


def free_port(host):
    with socket.socket() as sock:
        sock.bind((host, 0))
        return sock.getsockname()[1]


def http(host, port, request=b'GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n'):
    with socket.create_connection((host, port), 2) as sock:
        sock.settimeout(3)
        sock.sendall(request)
        response = b''
        while True:
            block = sock.recv(8192)
            if not block: break
            response += block
        head, body = response.split(b'\r\n\r\n', 1)
        return int(head.split()[1]), body


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--server', type=Path, required=True)
    parser.add_argument('--sdk-sample', type=Path, required=True)
    parser.add_argument('--host', default='127.0.0.1')
    args = parser.parse_args()
    server, sdk = args.server.resolve(), args.sdk_sample.resolve()
    with tempfile.TemporaryDirectory(prefix='cldt-mw-test-') as tmp:
        work = Path(tmp)
        data, status = free_port(args.host), free_port(args.host)
        root = work / 'root"quoted'
        root.mkdir()
        cfg = dict(bind_ip=args.host, port=data, status_bind_ip=args.host,
                   status_port=status, root_dir=str(root), io_threads=2,
                   auth_token='test-token', require_auth=1, max_connections=2,
                   max_upload_bytes=1048576, status_max_connections=2,
                   status_timeout_sec=1, idle_timeout_sec=2, log_transfers=0)
        def config(values):
            path = work / 'config'
            path.write_text(''.join(f'{k}={v}\n' for k, v in values.items()))
            return path
        for key, value in [('max_connections', '-1'), ('io_threads', '0'),
                ('io_threads', 'oops'), ('port', '70000'), ('idle_timeout_sec', 'nan'),
                ('idle_timeout_sec', 'inf'), ('idle_timeout_sec', '60garbage'),
                ('status_timeout_sec', '0'), ('auth_token', ''), ('typo_key', '1'),
                ('tls_buffer_budget_bytes','1'),('tls_buffer_budget_bytes','4294967297')]:
            result = subprocess.run([str(server), str(config(dict(cfg, **{key:value})))],
                                    capture_output=True, timeout=3)
            assert result.returncode == 1, (key, result.returncode, result.stderr)
        for port in ['0', '70000']:
            assert subprocess.run([str(server), port], capture_output=True, timeout=3).returncode == 1
        print('PASS invalid configuration/CLI rejection', flush=True)
        with (work/'server.log').open('wb') as log:
            process = subprocess.Popen([str(server), str(config(cfg))], stdout=log, stderr=log)
            try:
                for _ in range(100):
                    assert process.poll() is None, 'server exited'
                    try:
                        if http(args.host, status)[0] == 200: break
                    except OSError: time.sleep(.03)
                else: raise AssertionError('startup timeout')
                source, output = work/'source', work/'output'
                assert http(args.host,status,b'GET /tasks HTTP/1.1\r\n\r\n')[0] == 503
                payload = bytes(range(251))*2048
                source.write_bytes(payload)
                (root/'locked.bin').write_bytes(b'previous-version')
                def transfer(mode, token='test-token', success=True):
                    paths = [str(source), 'data.bin'] if mode == 'upload' else ['data.bin', str(output)]
                    result = subprocess.run([str(sdk), args.host, str(data), token, mode, *paths],
                                            capture_output=True, timeout=10)
                    assert (result.returncode == 0) == success, result.stderr
                transfer('upload')
                transfer('download')
                assert output.read_bytes() == payload
                outside = work/'outside'
                outside.mkdir()
                secret = outside/'data.bin'
                secret.write_bytes(b'outside-secret')
                (root/'link').symlink_to(outside, target_is_directory=True)
                (root/'file-link').symlink_to(secret)
                os.mkfifo(root/'pipe')
                for remote in ['link/data.bin', 'file-link', 'pipe']:
                    result = subprocess.run([str(sdk),args.host,str(data),'test-token','stat',remote],
                                            capture_output=True,timeout=3)
                    assert result.returncode != 0, remote
                result = subprocess.run([str(sdk),args.host,str(data),'test-token','upload',str(source),'link/data.bin'],
                                        capture_output=True,timeout=3)
                assert result.returncode != 0 and secret.read_bytes() == b'outside-secret'
                print('PASS symlink escape and FIFO refusal',flush=True)
                code, body = http(args.host, status)
                stats = json.loads(body)
                assert code == 200 and stats['root_dir'] == str(root)
                assert stats['transfers_ok'] == 2 and stats['bytes_transferred'] == 2*len(payload), stats
                transfer('download', 'wrong', False)
                source.write_bytes(bytes(1048577))
                transfer('upload', success=False)
                assert (root/'data.bin').read_bytes() == payload
                print('PASS SDK auth/upload/download/hash/size limit/accurate metrics/JSON escaping', flush=True)
                source.write_bytes(payload)
                with socket.create_connection((args.host,data),2) as writer:
                    extra = b'test-token\0locked.bin'
                    expected = b'lock-protected-data'
                    raw = struct.pack('<IBBHIQQQI',0x434c4454,2,1,0,len(extra),0,0,len(expected),0)
                    writer.sendall(raw[:36]+struct.pack('<I',zlib.crc32(raw+extra))+extra+expected[:1])
                    for _ in range(100):
                        if list(root.glob('.cldt-stage-*/locked.bin')): break
                        time.sleep(.01)
                    else: raise AssertionError('first upload not opened')
                    for operation,paths in [('upload',[str(source),'locked.bin']),
                                            ('download',['locked.bin',str(output)])]:
                        for _ in range(100):
                            if json.loads(http(args.host,status)[1])['active_connections'] == 1: break
                            time.sleep(.01)
                        else: raise AssertionError('previous conflict connection not released')
                        result = subprocess.run([str(sdk),args.host,str(data),'test-token',operation,*paths],
                                                capture_output=True,timeout=5)
                        if operation == 'upload':
                            assert result.returncode != 0 and b'status=2007' in result.stderr, result.stderr
                        else:
                            assert result.returncode == 0 and output.read_bytes() == b'previous-version',result.stderr
                        assert (root/'locked.bin').read_bytes() == b'previous-version'
                    writer.sendall(expected[1:])
                    writer.settimeout(3)
                    response = b''
                    while len(response) < 40:
                        block = writer.recv(40-len(response)); assert block
                        response += block
                    assert response[5] == 2 and (root/'locked.bin').read_bytes() == expected
                print('PASS writer exclusion and old-version reads until atomic publication',flush=True)
                result = subprocess.run([str(sdk),args.host,str(data),'test-token','upload',str(source),'locked.bin'],
                                        capture_output=True,timeout=5)
                assert result.returncode == 0 and (root/'locked.bin').read_bytes() == payload, result.stderr
                print('PASS completed upload releases file lock',flush=True)
                for _ in range(100):
                    if json.loads(http(args.host, status)[1])['active_connections'] == 0: break
                    time.sleep(.02)
                else: raise AssertionError('previous data connections did not close')
                with socket.create_connection((args.host, data), 2) as held:
                    second = socket.create_connection((args.host,data),2)
                    for _ in range(100):
                        if json.loads(http(args.host, status)[1])['active_connections'] == 2: break
                        time.sleep(.02)
                    else: raise AssertionError('held connection not admitted')
                    with socket.create_connection((args.host, data), 2) as rejected:
                        rejected.settimeout(2)
                        assert rejected.recv(1) == b''
                    second.close()
                print('PASS data connection limit', flush=True)
                for _ in range(100):
                    if json.loads(http(args.host, status)[1])['active_connections'] == 0: break
                    time.sleep(.02)
                else: raise AssertionError('connection limit slots not released')
                with socket.create_connection((args.host, data), 2) as idle:
                    idle.settimeout(4)
                    assert idle.recv(1) == b''
                    # Keep the peer open after FIN: server must recycle its slot.
                    for _ in range(100):
                        if json.loads(http(args.host, status)[1])['active_connections'] == 0: break
                        time.sleep(.02)
                    else: raise AssertionError('idle peer retained server slot')
                with socket.create_connection((args.host, data), 2) as invalid:
                    invalid.settimeout(3)
                    invalid.sendall(b'\0' * 40)
                    while invalid.recv(4096): pass
                    for _ in range(100):
                        if json.loads(http(args.host, status)[1])['active_connections'] == 0: break
                        time.sleep(.02)
                    else: raise AssertionError('invalid peer retained server slot')
                print('PASS idle/invalid peers release slots without peer close', flush=True)
                assert http(args.host, status, b'POST /health HTTP/1.1\r\n\r\n')[0] == 405
                assert http(args.host, status, b'nonsense\r\n\r\n')[0] == 400
                assert http(args.host, status, b'GET /none HTTP/1.1\r\n\r\n')[0] == 404
                assert http(args.host, status, b'GET / HTTP/1.1\r\nX: '+b'x'*9000+b'\r\n\r\n')[0] == 431
                with contextlib.ExitStack() as stack:
                    for _ in range(2):
                        stack.enter_context(socket.create_connection((args.host, status), 2))
                    time.sleep(.05)
                    with socket.create_connection((args.host, status), 2) as rejected:
                        rejected.settimeout(2)
                        assert rejected.recv(1) == b''
                time.sleep(.05)
                with socket.create_connection((args.host, status), 2) as slow:
                    slow.sendall(b'GET /')
                    slow.settimeout(3)
                    assert slow.recv(1) == b''
                print('PASS HTTP method/parser/header/connection limit/deadline', flush=True)
                root.rename(work/'renamed')
                assert http(args.host, status, b'GET /health HTTP/1.1\r\n\r\n')[0] == 503
                print('PASS unavailable storage health', flush=True)
                (work/'renamed').rename(root)
                with socket.create_connection((args.host, data), 2) as ongoing:
                    ongoing.settimeout(5)
                    extra = b'test-token\0draining.bin'
                    payload = b'drain-test' * 1024
                    header = struct.pack('<IBBHIQQQI', 0x434c4454, 2, 1, 0, len(extra), 0, 0, len(payload), 0)
                    checksum = zlib.crc32(header + extra)
                    ongoing.sendall(header[:36] + struct.pack('<I', checksum) + extra + payload[:1])
                    time.sleep(.1)
                    process.terminate()
                    for _ in range(100):
                        if http(args.host, status, b'GET /health HTTP/1.1\r\n\r\n')[0] == 503: break
                        time.sleep(.02)
                    else: raise AssertionError('health did not report draining')
                    ongoing.sendall(payload[1:])
                    response = b''
                    while len(response) < 40:
                        block = ongoing.recv(40-len(response))
                        assert block
                        response += block
                    assert response[5] == 2, response
                    assert (root/'draining.bin').read_bytes() == payload
                assert process.wait(5) == 0
                print('PASS graceful shutdown completes active upload and reports draining', flush=True)
            finally:
                if process.poll() is None:
                    process.kill(); process.wait()


if __name__ == '__main__': main()
