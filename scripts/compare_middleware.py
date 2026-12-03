#!/usr/bin/env python3
"""Interleaved SDK -> native/middleware benchmark with identical fsync semantics."""
import argparse
import json
from pathlib import Path
import statistics
import subprocess
import sys


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--sdk-sample', required=True)
    p.add_argument('--host', default='127.0.0.1')
    p.add_argument('--rounds', type=int, default=3)
    p.add_argument('--size-mib', type=int, default=128)
    p.add_argument('--clients', type=int, default=4)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    assert min(args.rounds, args.size_mib, args.clients) > 0
    records = []
    for iteration in range(-1, args.rounds):
        order = ['native', 'middleware'] if iteration % 2 == 0 else ['middleware', 'native']
        for server in order:
            command = [sys.executable, str(Path(__file__).with_name('bench_transfer.py')),
                       '--client-kind', 'sdk', '--sdk-sample', args.sdk_sample,
                       '--server-kind', server, '--host', args.host,
                       '--size-mib', str(args.size_mib), '--clients', str(args.clients),
                       '--server-disk-workers', '4', '--work-dir', '/dev/shm']
            result = subprocess.run(command, capture_output=True, text=True, check=True, timeout=300)
            for line in result.stdout.splitlines():
                record = json.loads(line)
                record.update(round=iteration, warmup=iteration < 0)
                records.append(record)
                print(json.dumps(record), flush=True)
            args.output.write_text(json.dumps(records, indent=2)+'\n')
    for server in ['native', 'middleware']:
        for mode in ['upload', 'download']:
            rows = [r for r in records if not r['warmup'] and r['server_kind'] == server and r['mode'] == mode]
            print(server, mode, 'median MiB/s', statistics.median(r['mib_per_second'] for r in rows),
                  'CPU seconds', statistics.median(r['cpu_seconds'] for r in rows))


if __name__ == '__main__': main()
