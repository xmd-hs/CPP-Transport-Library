#!/usr/bin/env python3
"""TLS global application-buffer admission, metrics and lease reclamation."""
import argparse, json, os, socket, ssl, subprocess, tempfile, time
from pathlib import Path
from test_middleware import free_port, http

def main():
    p=argparse.ArgumentParser();p.add_argument('--server',type=Path,required=True)
    p.add_argument('--host',default=os.environ.get('CLDT_CONTROL_TEST_HOST','127.0.0.1'))
    a=p.parse_args();host=a.host
    with tempfile.TemporaryDirectory(prefix='cldt-tls-budget-') as d:
        work=Path(d);root=work/'root';root.mkdir();cert,key=work/'cert',work/'key'
        subprocess.run(['openssl','req','-x509','-newkey','rsa:2048','-nodes','-days','1','-subj','/CN=localhost',
            '-addext',f'subjectAltName=IP:{host}','-keyout',str(key),'-out',str(cert)],check=True,capture_output=True)
        data,status,tls=[free_port(host) for _ in range(3)]
        limit=851968 # 3*256KiB + 4*16KiB per session
        config=work/'config';config.write_text(f'bind_ip={host}\nport={data}\nroot_dir={root}\nio_threads=2\n'
            f'status_bind_ip={host}\nstatus_port={status}\ntls_enable=1\ntls_bind_ip={host}\ntls_port={tls}\n'
            f'tls_cert_file={cert}\ntls_key_file={key}\ntls_max_sessions=32\ntls_buffer_budget_bytes={limit}\n')
        with (work/'log').open('wb') as log:
            proc=subprocess.Popen([str(a.server.resolve()),str(config)],stdout=log,stderr=log);peers=[]
            try:
                for _ in range(200):
                    assert proc.poll() is None
                    try:
                        if http(host,status)[0]==200:break
                    except OSError:pass
                    time.sleep(.02)
                else:raise AssertionError('not ready')
                ctx=ssl.create_default_context(cafile=str(cert))
                peers.append(ctx.wrap_socket(socket.create_connection((host,tls),2),server_hostname='localhost'))
                for _ in range(100):
                    metrics=json.loads(http(host,status)[1])
                    if metrics['tls_buffer_reserved_bytes']==limit:break
                    time.sleep(.02)
                else:raise AssertionError(metrics)
                rejected=0
                for _ in range(5):
                    raw=socket.create_connection((host,tls),2);raw.settimeout(1)
                    try:
                        tls_peer=ctx.wrap_socket(raw,server_hostname='localhost');tls_peer.close()
                    except (OSError,ssl.SSLError):rejected+=1
                assert rejected==5
                metrics=json.loads(http(host,status)[1]);assert metrics['tls_buffer_rejections']>=5,metrics
                peers[0].close();peers.clear()
                for _ in range(100):
                    metrics=json.loads(http(host,status)[1])
                    if metrics['tls_buffer_reserved_bytes']==0:break
                    time.sleep(.02)
                assert metrics['tls_buffer_reserved_bytes']==0,metrics
                print('PASS TLS global buffer budget admission, metrics and reclamation',flush=True)
            finally:
                for peer in peers:peer.close()
                if proc.poll() is None:proc.terminate();proc.wait(5)
if __name__=='__main__':main()
