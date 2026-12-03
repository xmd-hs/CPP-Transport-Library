#!/usr/bin/env python3
"""SDK TLS transfer integrity and constant-thread idle session regression."""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import socket
import ssl
import statistics
import subprocess
import tempfile
import time
from test_middleware import free_port, http


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--server',type=Path,required=True)
    p.add_argument('--sdk-sample',type=Path,required=True)
    p.add_argument('--host',default=os.environ.get('CLDT_CONTROL_TEST_HOST','127.0.0.1'))
    p.add_argument('--clients',type=int,default=8);p.add_argument('--size-mib',type=int,default=8)
    args=p.parse_args(); host=args.host
    with tempfile.TemporaryDirectory(prefix='cldt-tls-reactor-') as directory:
        work=Path(directory); root=work/'root'; root.mkdir()
        cert,key=work/'cert.pem',work/'key.pem'
        subprocess.run(['openssl','req','-x509','-newkey','rsa:2048','-nodes','-days','1',
            '-subj','/CN=localhost','-addext',f'subjectAltName=DNS:localhost,IP:{host}',
            '-keyout',str(key),'-out',str(cert)],check=True,capture_output=True)
        data,status,tls=[free_port(host) for _ in range(3)]
        max_sessions=max(96,args.clients+48)
        config=work/'config'
        config.write_text(f'bind_ip={host}\nport={data}\nroot_dir={root}\nio_threads=2\n'
            f'status_bind_ip={host}\nstatus_port={status}\ntls_enable=1\ntls_bind_ip={host}\ntls_port={tls}\n'
            f'tls_cert_file={cert}\ntls_key_file={key}\ntls_max_sessions={max_sessions}\n'
            f'tls_buffer_budget_bytes={max_sessions*1024*1024}\nmax_connections={max(128,args.clients+8)}\n'
            'auth_token=secret\nrequire_auth=1\nlog_transfers=0\nidle_timeout_sec=30\n')
        source=work/'source';source.write_bytes(os.urandom(args.size_mib*1024*1024))
        digest=hashlib.sha256(source.read_bytes()).digest()
        env=dict(os.environ,CLDT_TLS_CA=str(cert),CLDT_TLS_SERVER_NAME='localhost')
        peers=[]
        durations=[];threading_mod=__import__('threading');monitor_stop=threading_mod.Event()
        rss_peak=0;thread_peak=0;cpu_start=None;cpu_end=None
        with (work/'server.log').open('wb') as log:
            process=subprocess.Popen([str(args.server.resolve()),str(config)],stdout=log,stderr=log)
            try:
                for _ in range(200):
                    assert process.poll() is None
                    try:
                        if http(host,status)[0]==200:break
                    except OSError:pass
                    time.sleep(.02)
                else:raise AssertionError('server not ready')
                def monitor():
                    nonlocal rss_peak,thread_peak,cpu_start,cpu_end
                    while not monitor_stop.wait(.025):
                        try:
                            status=Path(f'/proc/{process.pid}/status').read_text().splitlines()
                            for line in status:
                                if line.startswith('VmRSS:'):rss_peak=max(rss_peak,int(line.split()[1]))
                                elif line.startswith('Threads:'):thread_peak=max(thread_peak,int(line.split()[1]))
                            stat=Path(f'/proc/{process.pid}/stat').read_text().split()
                            ticks=int(stat[13])+int(stat[14])
                            if cpu_start is None:cpu_start=(ticks,time.monotonic())
                            cpu_end=(ticks,time.monotonic())
                        except OSError:pass
                monitor_thread=__import__('threading').Thread(target=monitor,daemon=True);monitor_thread.start()
                def rss_now():
                    for line in Path(f'/proc/{process.pid}/status').read_text().splitlines():
                        if line.startswith('VmRSS:'):return int(line.split()[1])
                    return 0
                rss_baseline=rss_now()
                def transfer(i):
                    remote=f'file-{i}'; output=work/f'output-{i}'
                    elapsed=[]
                    for mode,paths in [('upload',[source,remote]),('download',[remote,output])]:
                        started=time.monotonic()
                        r=subprocess.run([str(args.sdk_sample.resolve()),host,str(tls),'secret',mode,*map(str,paths)],
                            env=env,capture_output=True,timeout=30)
                        elapsed.append(time.monotonic()-started)
                        assert r.returncode==0,r.stderr
                    assert hashlib.sha256(output.read_bytes()).digest()==digest
                    return elapsed
                with concurrent.futures.ThreadPoolExecutor(max_workers=args.clients) as pool:
                    started=time.monotonic();durations=list(pool.map(transfer,range(args.clients)));wave_seconds=time.monotonic()-started
                def threads():
                    return len(list(Path(f'/proc/{process.pid}/task').iterdir()))
                before=threads();ctx=ssl.create_default_context(cafile=str(cert))
                for _ in range(48):
                    peers.append(ctx.wrap_socket(socket.create_connection((host,tls),2),server_hostname='localhost'))
                after=threads()
                assert after<=before+1,(before,after)
                assert http(host,status,b'GET /health HTTP/1.1\r\n\r\n')[0]==200
                # Middleware intentionally drains live CLDT connections for up
                # to 30 seconds. Close idle peers before timing graceful exit;
                # control_faults separately tests forced TLS proxy stop.
                for peer in peers:peer.close()
                peers.clear()
                monitor_stop.set();monitor_thread.join(2)
                for _ in range(100):
                    if json.loads(http(host,status)[1])['active_connections']==0:break
                    time.sleep(.02)
                else:raise AssertionError('idle TLS connections did not drain')
                start=time.monotonic();process.terminate();process.wait(5)
                assert process.returncode==0 and time.monotonic()-start<3
                all_durations=sorted(x for row in durations for x in row)
                cpu_seconds=0.0
                if cpu_start and cpu_end:
                    hz=os.sysconf('SC_CLK_TCK')
                    cpu_seconds=max(0,(cpu_end[0]-cpu_start[0])/hz)
                print(json.dumps(dict(sha256='PASS',files=args.clients,size_mib=args.size_mib,held_tls_sessions=48,
                    threads_before=before,threads_after=after,shutdown_seconds=time.monotonic()-start,
                    transfer_wall_seconds=wave_seconds,throughput_mib_s=2*args.clients*args.size_mib/wave_seconds,
                    transfer_latency_p50_ms=1000*statistics.median(all_durations),
                    transfer_latency_p95_ms=1000*all_durations[min(len(all_durations)-1,int(.95*(len(all_durations)-1)))],
                    transfer_latency_p99_ms=1000*all_durations[min(len(all_durations)-1,int(.99*(len(all_durations)-1)))],
                    backend_rss_baseline_kib=rss_baseline,backend_peak_rss_kib=rss_peak,
                    backend_peak_rss_delta_kib=max(0,rss_peak-rss_baseline),
                    backend_peak_threads=thread_peak,cpu_seconds_sampled=cpu_seconds,
                    cpu_cores=os.cpu_count())),flush=True)
            except BaseException:
                print((work/'server.log').read_text(errors='replace')[-12000:],flush=True)
                raise
            finally:
                for peer in peers:peer.close()
                if process.poll() is None:process.kill();process.wait()


if __name__=='__main__':main()
