#!/usr/bin/env python3
"""Exercise one TLS relay session with simultaneous slow full-duplex traffic."""
import argparse
import hashlib
import os
from pathlib import Path
import socket
import ssl
import subprocess
import tempfile
import select
import time


def free_port():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def recv_exact(sock, size):
    chunks = bytearray()
    while len(chunks) < size:
        data = sock.recv(min(16384, size - len(chunks)))
        if not data:
            raise AssertionError(f'early EOF after {len(chunks)} of {size} bytes')
        chunks.extend(data)
    return bytes(chunks)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--probe', type=Path, required=True)
    p.add_argument('--mib', type=int, default=16)
    p.add_argument('--delay-ms', type=int, default=2)
    p.add_argument('--timeout', type=int, default=30)
    args = p.parse_args()
    size = args.mib * 1024 * 1024
    with tempfile.TemporaryDirectory(prefix='cldt-tls-duplex-') as td:
        root = Path(td); cert = root / 'cert.pem'; key = root / 'key.pem'
        tls_port = free_port()
        subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1',
            '-subj', '/CN=localhost', '-addext', 'subjectAltName=DNS:localhost,IP:127.0.0.1',
            '-keyout', str(key), '-out', str(cert)], check=True, capture_output=True)
        env = dict(os.environ)
        env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', 'detect_leaks=1:abort_on_error=1')
        with (root / 'probe.log').open('wb') as log:
            probe = subprocess.Popen([str(args.probe.resolve()), str(tls_port), str(cert), str(key)],
                                     stdout=subprocess.PIPE, stderr=log, text=True, env=env)
            client = None
            try:
                line = ''
                for _ in range(30):
                    line = probe.stdout.readline().strip()
                    if line == 'READY':
                        break
                assert line == 'READY', (root / 'probe.log').read_text(errors='replace')
                ctx = ssl.create_default_context(cafile=str(cert))
                client = ctx.wrap_socket(socket.create_connection(('127.0.0.1', tls_port), 3),
                                         server_hostname='localhost')
                client.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 32768)
                client.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 32768)
                tx = bytes((i * 31 + 7) & 255 for i in range(size))
                expected = hashlib.sha256(tx).digest()
                received = bytearray()
                client.setblocking(False)
                off = 0
                next_read = time.monotonic()
                started = time.monotonic()
                while off < size or len(received) < size:
                    if time.monotonic() - started > args.timeout:
                        break
                    want_read = len(received) < size and time.monotonic() >= next_read
                    tls_pending = client.pending() > 0
                    readable, writable, _ = select.select([client] if want_read else [],
                        [client] if off < size else [], [], 0 if want_read and tls_pending else .005)
                    if readable or (want_read and tls_pending):
                        try:
                            chunk = client.recv(min(8192, size - len(received)))
                            if not chunk: break
                            received.extend(chunk)
                            next_read = time.monotonic() + args.delay_ms / 1000.0
                        except (ssl.SSLWantReadError, ssl.SSLWantWriteError, BlockingIOError):
                            pass
                    if writable:
                        try:
                            off += client.send(tx[off:off + 8192])
                        except (ssl.SSLWantReadError, ssl.SSLWantWriteError, BlockingIOError):
                            pass
                elapsed = time.monotonic() - started
                if off != size: raise AssertionError(f'upload stalled: sent {off} expected {size}')
                if len(received) != size:
                    raise AssertionError(f'download stalled/EOF: got {len(received)} expected {size}')
                if hashlib.sha256(received).digest() != expected:
                    raise AssertionError('full-duplex SHA-256 mismatch')
                assert not probe.poll() == 0
                print(f'PASS TLS full-duplex slow peer: {args.mib} MiB each direction, '
                      f'{elapsed:.2f}s, {2*args.mib/elapsed:.1f} MiB/s, SHA-256 matched')
            finally:
                if client:
                    try: client.close()
                    except OSError: pass
                if probe.poll() is None:
                    probe.terminate()
                    try: probe.wait(4)
                    except subprocess.TimeoutExpired: probe.kill(); probe.wait()
                if probe.returncode not in (0, -15):
                    raise AssertionError((root / 'probe.log').read_text(errors='replace')[-12000:])


if __name__ == '__main__': main()
