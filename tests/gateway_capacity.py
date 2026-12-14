#!/usr/bin/env python3
"""Paired, open-loop capacity trials against two gateways and one private Redis."""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import hashlib
from http.client import HTTPConnection
import json
import math
import os
from pathlib import Path
import platform
import random
import socket
import subprocess
from tempfile import TemporaryDirectory
from threading import Event, Thread
import time

from gateway_traffic_experiment import (BURST, DONE, JSON, STREAM, SAMPLE_FIELDS, METRICS, MixedUpstream,
                                        metrics, mixed_upstream, ms, post, probe, sources_digest)
from integration_tenant_platform import BATCH, configure, gateway
from support import BIN, Processes, eventually, port

SEEDS = (411, 412, 413)
SECONDS = 2.5
FIRST_P99_MS = 100
COMPLETE_FLOOR = .99
SCHEDULE_P99_MS = 20
NORMAL_SCRAPE = .5
JSON_DELAY = .020
SSE_DELAY = .006
FIELDS = METRICS + ('batch_admission_inflight', 'batch_shared_rejected_total',
                    'pool_active{pool="work"}', 'pool_queue_peak{pool="work"}',
                    'pool_expired_total{pool="work"}', 'requests_cancelled_total',
                    'lease_renew_failed_total', 'lease_release_missing_total', 'redis_errors_total',
                    'redis_pool_timeouts_total', 'stream_async_completion_queue')
CASES = (
    ('idle', 25, 0, 0, True, NORMAL_SCRAPE),
    ('idle-100', 100, 0, 0, True, NORMAL_SCRAPE),
    ('held', 25, 8, 0, True, NORMAL_SCRAPE),
    ('slow', 25, 0, 2, True, NORMAL_SCRAPE),
    ('mixed-unprotected', 25, 6, 2, False, NORMAL_SCRAPE),
    ('mixed', 25, 6, 2, True, NORMAL_SCRAPE),
    ('mixed-50', 50, 6, 2, True, NORMAL_SCRAPE),
    ('mixed-75', 75, 6, 2, True, NORMAL_SCRAPE),
    ('mixed-100', 100, 6, 2, True, NORMAL_SCRAPE),
    ('mixed-200', 200, 6, 2, True, NORMAL_SCRAPE),
    ('mixed-scrape', 25, 6, 2, True, .025),
    ('mixed-warn', 25, 6, 2, True, NORMAL_SCRAPE),
)


class CapacityUpstream(MixedUpstream):
    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        try:
            if not body.get('stream'):
                time.sleep(JSON_DELAY)
                self.reply(JSON, 'application/json')
            elif body.get('test_case') == 'long':
                self.send_response(200)
                self.send_header('Content-Type', 'text/event-stream')
                self.send_header('Content-Length', str(len(STREAM)))
                self.send_header('Connection', 'close')
                self.end_headers()
                self.close_connection = True
                # Send one event, then wait for the trial to end or the client to leave.
                self.wfile.write(STREAM[:-len(DONE)])
                self.release.wait(40)
            elif body.get('test_case') == 'burst':
                self.reply(BURST + DONE, 'text/event-stream')
            else:
                time.sleep(SSE_DELAY)
                self.reply(STREAM, 'text/event-stream')
        except (BrokenPipeError, ConnectionResetError):
            pass


def percent(values, p):
    return sorted(values)[math.ceil(len(values) * p) - 1] if values else None


def process(pid):
    path = Path(f'/proc/{pid}')
    stat = (path / 'stat').read_text().rsplit(')', 1)[1].split()
    status = dict(line.split(':', 1) for line in (path / 'status').read_text().splitlines())
    sockets = 0
    for fd in (path / 'fd').iterdir():
        try:
            sockets += os.readlink(fd).startswith('socket:')
        except FileNotFoundError:
            pass
    return {'cpu_ticks': int(stat[11]) + int(stat[12]), 'rss_kib': int(status['VmRSS'].split()[0]),
            'threads': int(status['Threads']), 'socket_fds': sockets}


def open_batch(target, kind, clients):
    client = HTTPConnection('127.0.0.1', target, timeout=4)
    clients.callback(client.close)
    if kind == 'burst':
        client.connect()
        client.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2048)
    response = clients.enter_context(post(client, BATCH, stream=True, test_case=kind))
    if response.status == 200:
        return [kind, response.status, None]
    return [kind, response.status, json.loads(response.read())['error']['code']]


def traffic(targets, rate, seed, seconds):
    # Same per-class arrival times and destinations for all trials at one rate/seed.
    rng = random.Random(seed)
    with ThreadPoolExecutor(max_workers=128) as workers:
        start = time.monotonic() + .04
        futures = []
        for i in range(math.ceil(rate * seconds)):
            offset = i / rate
            a = rng.randrange(len(targets))
            kinds = ('json', 'sse') if rng.getrandbits(1) else ('sse', 'json')
            time.sleep(max(0, start + offset - time.monotonic()))
            for k, kind in enumerate(kinds):
                replica = (a + k) % len(targets)
                futures.append((replica, workers.submit(probe, targets[replica], kind, start, offset)))
        return [[replica, *future.result()] for replica, future in futures]


def summarize(samples):
    slip = percent([row[3] for row in samples], .99)
    result = {'dispatch_p99_ms': slip, 'driver_valid': slip <= SCHEDULE_P99_MS}
    for kind in ('json', 'sse'):
        rows = [row for row in samples if row[1] == kind]
        finished = [row[6] for row in rows if row[5]]
        first = [row[7] for row in rows if row[7] is not None]
        result[kind] = {'attempts': len(rows), 'complete': len(finished),
                        'complete_p99_ms': percent(finished, .99), 'first_count': len(first),
                        'first_ms': [percent(first, p) for p in (.50, .95, .99)],
                        'errors': dict(Counter(row[8] for row in rows if not row[5]))}
    result['meets_target'] = (result['driver_valid'] and
                              all(result[k]['complete'] >= COMPLETE_FLOOR * result[k]['attempts']
                                  for k in ('json', 'sse')) and
                              result['sse']['first_ms'][2] is not None and
                              result['sse']['first_ms'][2] <= FIRST_P99_MS)
    return result


def trial(directory, binary, up, redis, redis_pid, case, seed, threads, slots, repeat, seconds):
    label, rate, held, slow, isolated, scrape_interval = case
    name = f'capacity-{label}-{repeat}'
    cfg = configure(up, redis, name, isolated=isolated)
    cfg['listen'].update(work_threads=threads, stream_admission_limit=16, max_concurrency=slots,
                         queue_timeout_ms=250, work_queue=256)
    cfg['traffic'].update(send_high_bytes=32768, slow_client_timeout_ms=round((seconds + 6) * 1000),
                          request_timeout_ms=round((seconds + 10) * 1000))
    cfg['upstreams'][0]['timeout_ms'] = round((seconds + 8) * 1000)
    cfg['logging'] = {'level': 'WARN' if label == 'mixed-warn' else 'INFO'}
    if isolated:
        cfg['listen']['batch_admission_limit'] = 8
        cfg['traffic']['batch_concurrency'] = 4
    CapacityUpstream.release.clear()
    with Processes(directory, binary) as proc:
        gates = [gateway(proc, cfg, f'{name}-{letter}') for letter in ('a', 'b')]
        targets = [addr for _, addr in gates]
        pids = [p.pid for p, _ in gates] + [redis_pid, os.getpid()]
        for addr in targets:
            for kind in ('json', 'sse'):
                if not probe(addr, kind, time.monotonic(), 0)[4]:
                    raise RuntimeError(f'{name}: warm-up failed: {kind}')
            eventually(lambda: metrics(addr)['stream_admission_inflight'] == 0)
        with ExitStack() as clients:
            opened = [open_batch(targets[i % 2], kind, clients)
                      for i, kind in enumerate(['burst'] * slow + ['long'] * held)]
            admitted = [sum(row[1] == 200 for row in opened[i::2]) for i in range(2)]
            expected = min(4 if isolated else slots, held + slow)
            if sum(admitted) != expected or any(row[1] != 200 and row[2] != 'BATCH_SHARED_LIMIT' for row in opened):
                raise RuntimeError(f'{name}: unexpected background admission: {opened}')
            if slow:
                for addr in targets:
                    eventually(lambda: metrics(addr)['stream_async_pauses_total'] > 0)
            snapshots, scrapes = [], []
            stop = Event()

            def sample():
                while not stop.is_set():
                    began = time.monotonic()
                    points = []
                    for addr in targets:
                        try:
                            points.append(metrics(addr, FIELDS))
                        except (OSError, EOFError, RuntimeError):
                            points.append(None)
                    scrapes.append([ms(time.monotonic() - began), points])
                    stop.wait(max(0, scrape_interval - (time.monotonic() - began)))

            sampler = Thread(target=sample)
            before = [process(pid) for pid in pids]
            metrics_before = [metrics(addr, FIELDS) for addr in targets]
            sampler.start()
            try:
                samples = traffic(targets, rate, seed, seconds)
            finally:
                stop.set()
                sampler.join()
            after = [process(pid) for pid in pids]
            background_valid = True
            for addr, count in zip(targets, admitted):
                # Online SSE can temporarily mask a missing background stream in
                # the total gauge. With isolation enabled, read the batch gauge.
                if isolated:
                    point = metrics(addr, FIELDS)
                    valid = point['batch_admission_inflight'] == count
                else:
                    try:
                        point = eventually(lambda: (p if (p := metrics(addr, FIELDS))[
                            'stream_admission_inflight'] == count else None), timeout=.8)
                        valid = True
                    except AssertionError:
                        point = metrics(addr, FIELDS)
                        valid = False
                # Do not discard the online samples if the background exited early.
                background_valid = background_valid and valid
                snapshots.append(point)
        CapacityUpstream.release.set()
        for addr in targets:
            eventually(lambda: metrics(addr)['stream_admission_inflight'] == 0)
    summary = summarize(samples)
    if not background_valid:
        summary['meets_target'] = False
    return {'case': label, 'seed': seed, 'work_threads': threads, 'max_concurrency': slots,
            'rate_per_class': rate, 'background_valid': background_valid,
            'isolated': isolated, 'scrape_interval_ms': ms(scrape_interval), 'batch': opened,
            'summary': summary, 'samples': samples, 'before': before, 'after': after,
            'metrics_before': metrics_before, 'metrics_after': snapshots, 'scrapes': scrapes,
            'logging': cfg['logging'],
            'log_bytes': [Path(directory, f'{name}-{letter}-runtime.log').stat().st_size
                          for letter in ('a', 'b')]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, default=BIN)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--seconds', type=float, choices=(SECONDS, 12., 20.), default=SECONDS)
    parser.add_argument('--rounds', type=int, choices=(1, 2, 3), default=3)
    parser.add_argument('--work-threads', type=int, choices=(1, 2, 4), default=1)
    parser.add_argument('--shared-slots', type=int, choices=(8, 10), default=8)
    parser.add_argument('--case', choices=[case[0] for case in CASES], action='append')
    args = parser.parse_args()
    binary = args.binary.resolve(strict=True)
    args.output.parent.mkdir(exist_ok=True, parents=True)
    cases = [case for case in CASES if args.case is None or case[0] in args.case]
    with TemporaryDirectory(prefix='mg-capacity-') as name, Processes(name) as proc, mixed_upstream(CapacityUpstream) as up:
        redis = port()
        rp = proc.start(['redis-server', '--bind', '127.0.0.1', '--port', redis, '--save', '',
                         '--appendonly', 'no', '--dir', name], 'redis')
        eventually(lambda: subprocess.run(['redis-cli', '-p', str(redis), 'PING'],
                   capture_output=True, timeout=1).stdout.strip() == b'PONG')
        with args.output.open('x', encoding='utf-8') as out:
            def write(row):
                print(json.dumps(row, separators=(',', ':')), file=out, flush=True)

            write({'meta': {'profile_seconds': args.seconds, 'json_delay_ms': ms(JSON_DELAY),
                            'sse_delay_ms': ms(SSE_DELAY), 'burst_bytes': len(BURST + DONE),
                            'sample_fields': ['replica', *SAMPLE_FIELDS], 'seeds': SEEDS[:args.rounds],
                            'complete_floor': COMPLETE_FLOOR, 'first_p99_ms': FIRST_P99_MS,
                            'dispatch_max_p99_ms': SCHEDULE_P99_MS, 'kernel': platform.release(),
                            'cpu_count': os.cpu_count(), 'clock_ticks': os.sysconf('SC_CLK_TCK'),
                            'elf_sha256': hashlib.sha256(binary.read_bytes()).hexdigest(),
                            'input_sha256': sources_digest(), 'process_order': ['a', 'b', 'redis', 'driver'],
                            'mysql': 'disabled', 'connections': 'loopback',
                            'max_concurrency': args.shared_slots, 'batch_concurrency': 4, 'stream_admission_limit': 16,
                            'batch_admission_limit': 8, 'queue_timeout_ms': 250, 'send_high_bytes': 32768,
                            'redis_version': subprocess.check_output(['redis-server', '--version'],
                                                                     text=True).strip()}})
            for i, seed in enumerate(SEEDS[:args.rounds]):
                ordered = cases if i % 2 == 0 else list(reversed(cases))
                for case in ordered:
                    row = trial(name, binary, up, redis, rp.pid, case, seed, args.work_threads,
                                args.shared_slots, i, args.seconds)
                    write(row)
                    print(row['case'], seed, 'background_valid=' + str(row['background_valid']),
                          json.dumps(row['summary']), flush=True)


if __name__ == '__main__':
    main()
