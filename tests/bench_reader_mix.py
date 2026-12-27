"""Loopback: 10 simultaneous large SSE clients, plus paced normal JSON/SSE probes.

MODELGATE_BIN must point at the ELF being measured. Emit one raw JSON object per cell.
"""
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from http.client import HTTPConnection, HTTPException
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import socket
from tempfile import TemporaryDirectory
from threading import Thread
import time

from gateway_traffic_experiment import BURST, DONE, MixedUpstream, metrics, post, probe, SAMPLE_FIELDS
from integration_stream_recovery import request_sockets
from support import KEY, Processes, config, eventually


class Server(ThreadingHTTPServer):
    request_queue_size = 128


def burst(target, mode):
    try:
        with closing(HTTPConnection('127.0.0.1', target, timeout=6)) as c:
            c.connect()
            if mode != 'fast':
                c.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 32768)
            with post(c, KEY, stream=True, test_case='burst') as r:
                if r.status != 200:
                    return [mode, r.status, False]
                if mode == 'unread':
                    time.sleep(1.4)  # No application body reads after headers.
                    return [mode, r.status, None]
                data = bytearray()
                while block := r.read(16384):
                    data.extend(block)
                    if mode == 'slow':
                        time.sleep(.005)
                return [mode, r.status, data == BURST + DONE]
    except (HTTPException, OSError) as err:
        return [mode, type(err).__name__, False]


def run(up, mode, n):
    with TemporaryDirectory() as root, Processes(root) as proc:
        log = Path(root, 'runtime.log')
        cfg = config(up, logging={'path': str(log)}, traffic={'send_high_bytes': 32768,
                     'slow_client_timeout_ms': 600, 'request_timeout_ms': 5000})
        cfg['listen'].update(stream_async=True, stream_admission_limit=32, max_concurrency=48)
        gate, target = proc.gate(cfg)
        status = Path(f'/proc/{gate.pid}/status')

        def ticks():
            fields = status.with_name('stat').read_text().rsplit(')', 1)[1].split()
            return int(fields[11]) + int(fields[12])

        before = ticks()
        start = time.monotonic()
        with ThreadPoolExecutor(32) as pool:
            large = [pool.submit(burst, target, mode if i < n else 'fast') for i in range(10)]
            ordinary = []
            for i in range(100):
                offset = i / 100
                time.sleep(max(0, start + offset - time.monotonic()))
                ordinary.append(pool.submit(probe, target, ('json', 'sse')[i % 2], start, offset))
            results = [dict(zip(SAMPLE_FIELDS, f.result())) for f in ordinary]
            streams = [f.result() for f in large]
        cpu = (ticks() - before) / os.sysconf('SC_CLK_TCK')
        elapsed = time.monotonic() - start
        peak = int(next(line.split()[1] for line in status.read_text().splitlines() if line.startswith('VmHWM:')))
        counters = metrics(target, ('send_pending_peak_bytes', 'stream_async_pauses_total',
                                    'active_requests', 'stream_admission_inflight'))
        eventually(lambda: request_sockets(gate.pid, target, up) == 0, 6)
        proc.stop(gate)
        closed = re.findall(r'handleClose: fd=(\d+)', log.read_text())
        print(json.dumps(dict(mode=mode, impaired=n, streams=streams, probes=results, counters=counters,
                              elapsed=elapsed, cpu_seconds=cpu, peak_rss_kib=peak, drained_sockets=True,
                              close_events=len(closed), distinct_closed_fds=len(set(closed)))), flush=True)
        assert counters['send_pending_peak_bytes'] <= 32768


if __name__ == '__main__':
    with Server(('127.0.0.1', 0), MixedUpstream) as server:
        thread = Thread(target=server.serve_forever)
        thread.start()
        try:
            for mode in ('slow', 'unread'):
                for n in (0, 1, 3, 5):
                    run(server.server_port, mode, n)
        finally:
            server.shutdown()
            thread.join()
