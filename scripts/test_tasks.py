#!/usr/bin/env python3
"""Exercise task admission, progress, cancellation, retention and HTTP auth."""
import argparse
import concurrent.futures
import contextlib
import json
import os
import socket
import struct
import subprocess
import tempfile
import time
import zlib
from pathlib import Path
from test_middleware import free_port, http


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--server', type=Path, required=True)
    p.add_argument('--host', default='127.0.0.1')
    args = p.parse_args()
    with tempfile.TemporaryDirectory(prefix='cldt-tasks-') as tmp:
        work = Path(tmp)
        root = work/'root'; root.mkdir()
        data, status = free_port(args.host), free_port(args.host)
        config = work/'config'
        base = (f'bind_ip={args.host}\nport={data}\nroot_dir={root}\nio_threads=2\n'
                f'status_bind_ip={args.host}\nstatus_port={status}\nauth_token=data-secret\n'
                'require_auth=1\nlog_transfers=0\ntask_api_token=admin-secret\n'
                'task_capacity=2\ntask_retention_sec=2\nidle_timeout_sec=10\n')
        config.write_text(base)
        for old, new in [('task_capacity=2','task_capacity=0'),
                         ('task_capacity=2','task_capacity=100001'),
                         ('task_retention_sec=2','task_retention_sec=-1'),
                         ('task_retention_sec=2','task_retention_sec=604801'),
                         ('task_api_token=admin-secret','task_api_token=two words')]:
            config.write_text(base.replace(old,new))
            result = subprocess.run([str(args.server.resolve()),str(config)],capture_output=True,timeout=3)
            assert result.returncode == 1, (new,result.stderr)
        config.write_text(base)
        shim = work/'fault.so'
        subprocess.run(['cc','-shared','-fPIC',str(Path(__file__).with_name('fault_io.c')),
                        '-ldl','-o',str(shim)],check=True)
        preload = str(shim)
        if os.environ.get('ASAN_OPTIONS'):
            runtime = subprocess.check_output(['cc','-print-file-name=libasan.so'],text=True).strip()
            preload = runtime+':'+preload
        environment = dict(os.environ, LD_PRELOAD=preload)
        def api(path='/tasks', method='GET', token='admin-secret', extra=b''):
            auth = f'Authorization: Bearer {token}\r\n' if token is not None else ''
            code, body = http(args.host, status,
                f'{method} {path} HTTP/1.1\r\nHost: localhost\r\n{auth}'.encode()+extra+b'\r\n')
            return code, json.loads(body)
        def wait_for(predicate, seconds=4):
            end = time.monotonic()+seconds
            while time.monotonic() < end:
                result = predicate()
                if result: return result
                time.sleep(.02)
            raise AssertionError('condition timed out')
        def find(path):
            rows = api()[1]['tasks']
            return next((r for r in rows if r['path'] == path), None)
        def upload(sock, name, total, body=b'', token=b'data-secret'):
            extra = token+b'\0'+name.encode()
            raw = struct.pack('<IBBHIQQQI',0x434c4454,2,1,0,len(extra),0,0,total,0)
            sock.sendall(raw[:36]+struct.pack('<I',zlib.crc32(raw+extra))+extra+body)
        def exact(sock, size):
            value = b''
            while len(value)<size:
                block = sock.recv(size-len(value)); assert block
                value += block
            return value
        def read_upload_done(sock, expect_path=None):
            # UploadDone extra may be path or path + '\\0' + server task_id.
            header = exact(sock, 40)
            assert header[5] == 2, header[5]
            extra_len = struct.unpack_from('<I', header, 8)[0]
            extra = exact(sock, extra_len) if extra_len else b''
            path = extra.split(b'\0', 1)[0]
            if expect_path is not None:
                want = expect_path.encode() if isinstance(expect_path, str) else expect_path
                assert path == want
            return header, extra
        def connect():
            s = socket.create_connection((args.host,data),2); s.settimeout(3); return s
        with (work/'server.log').open('wb') as log:
            server = subprocess.Popen([str(args.server.resolve()),str(config)],stdout=log,stderr=log,env=environment)
            try:
                def ready():
                    assert server.poll() is None, (work/'server.log').read_text()
                    try: return http(args.host,status)[0] == 200
                    except OSError: return False
                wait_for(ready)
                assert api(token=None)[0] == 401
                assert api(token='data-secret')[0] == 401
                assert api(extra=b'aUtHoRiZaTiOn: Bearer admin-secret\r\n')[0] == 400
                assert api(extra=b'Content-Length: 1\r\n')[0] == 400
                assert api(extra=b'Transfer-Encoding: chunked\r\n')[0] == 400
                for query in ('limit=0','limit=101','cursor=-1','state=bogus','limit=1&limit=2','typo=1'):
                    assert api('/tasks?'+query)[0] == 400
                assert api('/tasks','POST')[0] == 405
                print('PASS task HTTP auth/parser/query bounds',flush=True)
                with connect() as denied:
                    upload(denied,'denied',10,token=b'bad')
                    assert exact(denied,40)[5] == 5
                assert not api()[1]['tasks'], 'unauthenticated request created task'
                with connect() as one, connect() as two:
                    upload(one,'one',1024*1024,b'x'*4096)
                    first = wait_for(lambda: find('one'))
                    id1 = first['task_id']
                    wait_for(lambda: api('/tasks/'+id1)[1]['transferred_bytes'] >= 4096)
                    upload(two,'two',1024*1024,b'y'*4096)
                    second = wait_for(lambda: find('two'))
                    id2 = second['task_id']
                    assert id1 != id2
                    with connect() as excess:
                        upload(excess,'excess',10)
                        h = exact(excess,40)
                        assert h[5] == 5 and struct.unpack_from('<Q',h,20)[0] == 7
                    assert not (root/'excess').exists()
                    page = api('/tasks?limit=1')[1]
                    assert len(page['tasks']) == 1
                    page2 = api('/tasks?limit=1&cursor='+str(page['next_cursor']))[1]
                    assert page['tasks'][0]['task_id'] != page2['tasks'][0]['task_id']
                    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
                        codes = list(pool.map(lambda _: api('/tasks/'+id1+'/cancel','POST')[0],range(4)))
                    assert all(c in (200,202) for c in codes)
                    assert wait_for(lambda: api('/tasks/'+id1)[1]['state'] == 'cancelled')
                    assert api('/tasks/'+id1+'/cancel','POST')[0] == 200
                    assert api('/tasks/'+id2)[1]['state'] == 'running'
                    assert api('/tasks/'+id2+'/cancel','GET')[0] == 405
                    assert api('/tasks/'+id2+'/cancel','POST')[0] in (200,202)
                    wait_for(lambda: api('/tasks/'+id2)[1]['state'] == 'cancelled')
                print('PASS bounded live tasks/progress/pagination/concurrent idempotent cancel',flush=True)
                with connect() as pending:
                    upload(pending,'task-slow.bin',8192,b'p'*4096)
                    task = wait_for(lambda: find('task-slow.bin'))
                    task_id = task['task_id']
                    time.sleep(.05)
                    assert api('/tasks/'+task_id+'/cancel','POST')[0] == 202
                    assert api('/tasks/'+task_id)[1]['state'] == 'cancelling'
                    wait_for(lambda: api('/tasks/'+task_id)[1]['state'] == 'cancelled')
                with connect() as pending_reuse:
                    upload(pending_reuse,'task-slow.bin',0)
                    read_upload_done(pending_reuse, 'task-slow.bin')
                print('PASS pending disk cancel settles before terminal state and unlocks',flush=True)
                # A cancelled upload's lock is released before terminal state.
                with connect() as reused:
                    payload = b'complete-data'
                    upload(reused,'one',len(payload),payload)
                    read_upload_done(reused, 'one')
                    # Reuse a data connection: one task per transfer, distinct IDs.
                    upload(reused,'next',0)
                    read_upload_done(reused, 'next')
                done = wait_for(lambda: find('next'))
                assert done['state'] == 'succeeded' and done['ended_at_ms'] >= done['started_at_ms']
                assert (root/'one').read_bytes() == b'complete-data'
                assert api('/tasks/'+id1)[0] == 404, 'oldest terminal task not evicted'
                print('PASS lock release/reused connection/success/history eviction',flush=True)
                with connect() as invalid:
                    upload(invalid,'../escape',10)
                    assert exact(invalid,40)[5] == 5
                failed = wait_for(lambda: find('../escape'))
                assert failed['state'] == 'failed'
                assert failed['error_code'] == 3
                failed_id = failed['task_id']
                assert api('/tasks/'+failed_id+'/cancel','POST')[0] == 200
                wait_for(lambda: api('/tasks/'+failed_id)[0] == 404,seconds=4)
                print('PASS failed task/error code/TTL expiration',flush=True)
                # Slow download does not report queued bytes as delivered to peer.
                (root/'large').write_bytes(b'z'*(16*1024*1024))
                with connect() as reader:
                    extra = b'data-secret\0large'
                    raw = struct.pack('<IBBHIQQQI',0x434c4454,2,3,0,len(extra),0,0,0,0)
                    reader.sendall(raw[:36]+struct.pack('<I',zlib.crc32(raw+extra))+extra)
                    t = wait_for(lambda: find('large'))
                    time.sleep(.15)
                    t = api('/tasks/'+t['task_id'])[1]
                    assert t['state'] == 'running' and t['transferred_bytes'] < t['total_bytes']
                    api('/tasks/'+t['task_id']+'/cancel','POST')
                    wait_for(lambda: api('/tasks/'+t['task_id'])[1]['state'] == 'cancelled')
                print('PASS slow download progress/cancel',flush=True)
                with connect() as writer:
                    upload(writer,'中文".bin',3,b'abc')
                    read_upload_done(writer, '中文".bin')
                    task = wait_for(lambda: find('中文".bin'))
                    assert task['state'] == 'succeeded' and task['transferred_bytes'] == 3
                with connect() as reader:
                    extra = b'data-secret\0'+ '中文".bin'.encode()
                    raw = struct.pack('<IBBHIQQQI',0x434c4454,2,3,0,len(extra),0,0,0,0)
                    reader.sendall(raw[:36]+struct.pack('<I',zlib.crc32(raw+extra))+extra)
                    header = exact(reader,40)
                    assert header[5] == 4
                    extra_len = struct.unpack_from('<I',header,8)[0]
                    body_len = struct.unpack_from('<Q',header,12)[0]
                    exact(reader,extra_len)
                    assert exact(reader,body_len) == b'abc'
                    def downloaded():
                        return next((r for r in api()[1]['tasks'] if r['direction'] == 'download'
                            and r['path'] == '中文".bin' and r['state'] == 'succeeded'),None)
                    task = wait_for(downloaded)
                    assert task['transferred_bytes'] == task['total_bytes'] == 3
                print('PASS Unicode/JSON escaping and completed download byte count',flush=True)
                (root/'resume').write_bytes(b'0123456789')
                with connect() as writer:
                    extra = b'data-secret\0resume'
                    raw = struct.pack('<IBBHIQQQI',0x434c4454,2,1,0,len(extra),0,4,10,0)
                    writer.sendall(raw[:36]+struct.pack('<I',zlib.crc32(raw+extra))+extra+b'abcdef')
                    read_upload_done(writer, 'resume')
                    task = wait_for(lambda: find('resume'))
                    assert task['state'] == 'succeeded' and task['total_bytes'] == task['transferred_bytes'] == 6
                    assert (root/'resume').read_bytes() == b'0123abcdef'
                print('PASS resumed upload counts only transfer segment',flush=True)
                with connect() as writer:
                    extra = b'data-secret\0invalid-\xff.bin'
                    raw = struct.pack('<IBBHIQQQI',0x434c4454,2,1,0,len(extra),0,0,0,0)
                    writer.sendall(raw[:36]+struct.pack('<I',zlib.crc32(raw+extra))+extra)
                    read_upload_done(writer)
                    wait_for(lambda: find('invalid-\ufffd.bin'))
                print('PASS arbitrary POSIX path bytes produce valid JSON',flush=True)
            finally:
                if server.poll() is None:
                    server.terminate()
                    try: server.wait(5)
                    except subprocess.TimeoutExpired: server.kill(); server.wait()
        # IDs are boot scoped; restart drops task history.
        with (work/'restart.log').open('wb') as log:
            server = subprocess.Popen([str(args.server.resolve()),str(config)],stdout=log,stderr=log)
            try:
                wait_for(ready)
                assert api()[1]['tasks'] == []
                assert api('/tasks/'+failed_id)[0] == 404
            finally:
                server.terminate(); server.wait(5)
        print('PASS restart clears task history',flush=True)


if __name__ == '__main__': main()
