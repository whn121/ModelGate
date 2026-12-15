"""Mixed traffic while separate async streams cancel, time out and truncate."""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, closing
from copy import deepcopy
from http.client import HTTPConnection
import json
from pathlib import Path
import socket
from tempfile import TemporaryDirectory
from threading import Event, Lock
import time

from gateway_capacity import summarize, traffic
from gateway_traffic_experiment import BURST, DONE, FIRST, JSON, STREAM, MixedUpstream, metrics, mixed_upstream, ms, post
from integration_tenant_platform import BATCH, configure, gateway
from support import Processes, abort_http, chat, eventually, services

RATE, SECONDS = 25, 1.5
DRAIN_SECONDS = 3
SEEDS = (411, 412, 413)
GAUGES = ('active_requests', 'active_leases', 'stream_admission_inflight', 'batch_admission_inflight',
          'stream_async_active', 'stream_async_completion_queue', 'audit_queue_size', 'wal_pending_records')
COUNTERS = ('audit_finalized_total', 'stream_async_pauses_total', 'lease_renew_failed_total',
            'lease_release_failed_total', 'audit_dropped_total')
CASES = ('before-headers', 'paused', 'truncated', 'timed-out')


class FaultUpstream(MixedUpstream):
    seen = Counter()
    lock = Lock()
    before_headers = Event()
    release = Event()
    truncate = Event()

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        case = body.get('test_case')
        if case in CASES:
            with self.lock:
                self.seen[case] += 1
        try:
            if case == 'before-headers':
                self.before_headers.set()
                self.release.wait(8)
            elif case in ('truncated', 'timed-out'):
                self.send_response(200)
                self.send_header('Content-Type', 'text/event-stream')
                self.send_header('Content-Length', str(len(STREAM)))
                self.send_header('Connection', 'close')
                self.end_headers()
                self.close_connection = True
                self.wfile.write(FIRST + b'\n')
                (self.truncate if case == 'truncated' else self.release).wait(8)
            elif case == 'paused':
                self.reply(BURST + DONE, 'text/event-stream')
            elif body.get('stream'):
                self.reply(STREAM, 'text/event-stream')
            else:
                self.reply(JSON, 'application/json')
        except (BrokenPipeError, ConnectionResetError):
            pass


def states(targets):
    return [metrics(target, GAUGES + COUNTERS) for target in targets]


def request_sockets(pid, gateway_port, upstream_port):
    # Only downstream gateway and upstream fixture TCP sockets. MySQL, Redis
    # pool connections and listeners can remain open after a request ends.
    path = Path(f'/proc/{pid}')
    owned = set()
    for fd in (path / 'fd').iterdir():
        try:
            target = fd.readlink().name
        except FileNotFoundError:
            continue
        if target.startswith('socket:['):
            owned.add(target[8:-1])
    return sum(fields[3] != '0A' and fields[9] in owned and
               (int(fields[1].rsplit(':', 1)[1], 16) == gateway_port or
                int(fields[2].rsplit(':', 1)[1], 16) == upstream_port)
               for line in (path / 'net/tcp').read_text().splitlines()[1:] if (fields := line.split()))


def run_wave(targets, pids, upstream, sql, seed, emit):
    FaultUpstream.before_headers.clear()
    FaultUpstream.release.clear()
    FaultUpstream.truncate.clear()
    with FaultUpstream.lock:
        FaultUpstream.seen.clear()
    before = states(targets)
    request_ids = {}
    try:
        with ExitStack() as stack, ThreadPoolExecutor(max_workers=1) as pool:
            clients = [stack.enter_context(closing(HTTPConnection('127.0.0.1', target, timeout=5)))
                       for target in (targets[0], targets[1], targets[0], targets[1])]
            early, paused, truncated, timed = clients
            early.request('POST', '/v1/chat/completions', json.dumps(chat(stream=True, test_case='before-headers')), {'Authorization': 'Bearer ' + BATCH})
            assert FaultUpstream.before_headers.wait(2), 'early cancel never reached upstream'
            paused.connect()
            paused.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2048)
            blocked_response = stack.enter_context(post(paused, BATCH, stream=True, test_case='paused'))
            assert blocked_response.status == 200
            request_ids['paused'] = blocked_response.getheader('X-Request-Id')
            eventually(lambda: metrics(targets[1], ('stream_async_pauses_total',))['stream_async_pauses_total'] >
                       before[1]['stream_async_pauses_total'], timeout=2)

            long_responses = [stack.enter_context(post(c, BATCH, stream=True, test_case=name))
                              for c, name in ((truncated, 'truncated'), (timed, 'timed-out'))]
            for name, response in zip(('truncated', 'timed-out'), long_responses):
                assert response.status == 200 and response.readline() == FIRST and response.readline() == b'\n'
                request_ids[name] = response.getheader('X-Request-Id')
            armed = states(targets)
            assert [x['batch_admission_inflight'] for x in armed] == [2, 2], armed

            online = pool.submit(traffic, targets, RATE, seed, SECONDS)
            time.sleep(.2)  # Leave some online traffic on both sides of the fault boundary.
            injected = time.monotonic()
            abort_http(early)
            abort_http(paused, blocked_response)
            FaultUpstream.truncate.set()
            wire = {}
            for name, response in zip(('truncated', 'timed-out'), long_responses):
                wire[name] = response.read().decode()
            fault_wire_ms = ms(time.monotonic() - injected)
            samples = online.result()
            summary = summarize(samples)

        start_drain = time.monotonic()
        timeline = []

        def drained():
            point = states(targets)
            fds = [request_sockets(pid, port, upstream) for pid, port in zip(pids, targets)]
            timeline.append({'ms': ms(time.monotonic() - start_drain), 'values': point, 'request_socket_fds': fds})
            return not any(fds) and not any(x[key] for x in point for key in GAUGES)

        try:
            eventually(drained, timeout=DRAIN_SECONDS)
        except AssertionError:
            emit({'seed': seed, 'before': before, 'drain': timeline,
                  'summary': summary, 'wire': wire, 'fault_wire_ms': fault_wire_ms})
            raise AssertionError(f'failed to drain: {timeline[-1]}') from None
        after = timeline[-1]['values']
        with FaultUpstream.lock:
            seen = dict(FaultUpstream.seen)
        audits = sql("USE modelgate; SELECT request_id,state,JSON_UNQUOTE(JSON_EXTRACT(record,'$.error')) "
                     "FROM request_audits WHERE agent_id='offline' ORDER BY request_id;")
        ledger = sql("USE modelgate; SELECT request_id,COUNT(*),MIN(meter_state),COUNT(total_tokens) "
                     "FROM usage_attempts WHERE agent_id='offline' GROUP BY request_id ORDER BY request_id;")
        finalized = sum(a['audit_finalized_total'] - b['audit_finalized_total'] for a, b in zip(after, before))
        result = {'seed': seed, 'armed': armed, 'before': before, 'wire': wire, 'fault_wire_ms': fault_wire_ms,
                  'request_ids': request_ids, 'seen': seen, 'samples': samples, 'summary': summary,
                  'drain': timeline, 'last_drain_ms_since_fault': ms(start_drain - injected) + timeline[-1]['ms'],
                  'audit': audits, 'ledger': ledger, 'finalized': finalized}
        emit(result)

        assert seen == dict.fromkeys(CASES, 1), seen
        assert len(request_ids) == len(set(request_ids.values())) and all(request_ids.values())
        for name, code in (('truncated', 'STREAM_ABORTED_AFTER_BYTES'), ('timed-out', 'UPSTREAM_TIMEOUT')):
            event, data = wire[name].strip().split('\n')
            assert event == 'event: error' and data.startswith('data: '), wire[name]
            payload = json.loads(data[6:])
            assert (payload['error']['code'], payload['request_id']) == (code, request_ids[name]), payload
        # Each wave starts with its own private ledger, so an extra or missing
        # request cannot be hidden by a count from another round.
        states_by_id = dict(line.split('\t', 1) for line in audits.splitlines())
        assert len(states_by_id) == len(CASES), audits
        for name, expected in (('paused', 'CANCELLED'), ('truncated', 'FAILED'), ('timed-out', 'TIMEOUT')):
            assert states_by_id[request_ids[name]].split('\t')[0] == expected, (name, audits)
        early_id, = states_by_id.keys() - set(request_ids.values())
        assert states_by_id[early_id].startswith('CANCELLED\t'), audits
        billed_ids = set()
        for line in ledger.splitlines():
            rid, count, state, tokens = line.split('\t')
            assert (count, state, tokens) == ('1', 'unknown', '0'), ledger
            billed_ids.add(rid)
        assert billed_ids == states_by_id.keys(), ledger
        assert finalized == len(samples) + len(CASES), finalized
        assert all(a[key] == b[key] for a, b in zip(after, before) for key in
                   ('lease_renew_failed_total', 'lease_release_failed_total', 'audit_dropped_total')), after
        stored = sql("USE modelgate; SELECT COUNT(*) FROM request_audits;")
        assert int(stored) == finalized, stored
        return result
    finally:
        FaultUpstream.release.set()
        FaultUpstream.truncate.set()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--rounds', type=int, choices=(1, 3), default=1)
    args = parser.parse_args()
    with ExitStack() as files:
        raw = files.enter_context(args.output.open('x', encoding='utf-8')) if args.output else None

        def emit(row):
            if raw:
                print(json.dumps(row, separators=(',', ':')), file=raw, flush=True)

        for seed in SEEDS[:args.rounds]:
            with TemporaryDirectory(prefix='mg-async-recovery-') as tmp, Processes(tmp) as proc,                     services(proc) as db, mixed_upstream(FaultUpstream) as up:
                cfg = configure(up, db['redis'], 'stream-recovery', isolated=True)
                # This test isolates transport faults. The 1200 ms lease stress
                # case stays in test_redis_pool; use the gateway default here.
                cfg['redis']['lease_ms'] = 10000
                cfg['listen'].update(work_threads=2, max_concurrency=16,
                                     stream_admission_limit=16, batch_admission_limit=4)
                cfg['traffic'].update(batch_concurrency=4, send_high_bytes=32768, slow_client_timeout_ms=3000,
                                      request_timeout_ms=3500, retry_attempts=2, circuit_failures=100)
                cfg['upstreams'][0]['timeout_ms'] = 1200
                cfg['upstreams'].append(dict(cfg['upstreams'][0], name='up-b'))
                cfg['mysql'] = db['mysql_config']
                cfg['audit'] = {'usage_ledger': True, 'wal': {'enabled': True, 'directory': str(Path(tmp) / 'wal-a')}}
                other = deepcopy(cfg)
                other['audit']['wal']['directory'] = str(Path(tmp) / 'wal-b')
                a, b = [gateway(proc, c, f'stream-recovery-{i}') for i, c in enumerate((cfg, other))]
                try:
                    result = run_wave([a[1], b[1]], [a[0].pid, b[0].pid], up, db['sql'], seed, emit)
                except Exception:
                    if args.output:
                        for log in Path(tmp).glob('stream-recovery-*.log'):
                            args.output.with_name(f'{args.output.stem}-{seed}-{log.name}').write_bytes(log.read_bytes())
                    raise
                print('async recovery:', seed, json.dumps(result['summary']),
                      'drain_since_injection_ms=', round(result['last_drain_ms_since_fault'], 3), flush=True)
                assert result['summary']['meets_target'], result['summary']


if __name__ == '__main__':
    main()
