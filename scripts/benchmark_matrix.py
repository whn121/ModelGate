#!/usr/bin/env python3
"""Reproducible same-host Mock/real matrix. Raw samples; successful latency; no capacity claims."""
import argparse
import datetime
import hashlib
import gzip
import http.client
import json
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import support
from bench_modelgate import measure


def source_hashes():
    files = subprocess.check_output(['git', 'ls-files', 'src', 'include', 'CMakeLists.txt'], cwd=ROOT, text=True).splitlines()
    return {p: hashlib.sha256((ROOT / p).read_bytes()).hexdigest() for p in files}


def metrics(port):
    text = support.call(port, '/metrics', 'GET', key=support.ADMIN)[2].decode()
    return {line.split()[0]: float(line.split()[1]) for line in text.splitlines() if line and not line.startswith('#')}


def resources(gates):
    cpu = rss = threads = 0
    for gate in gates:
        fields = Path(f'/proc/{gate.pid}/stat').read_text().split()
        cpu += int(fields[13]) + int(fields[14])
        status = dict(line.split(':', 1) for line in Path(f'/proc/{gate.pid}/status').read_text().splitlines() if ':' in line)
        rss += int(status['VmRSS'].split()[0])
        threads += int(status['Threads'])
    return {'cpu_sec': cpu / os.sysconf('SC_CLK_TCK'), 'rss_sum_kib': rss, 'threads_sum': threads}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--baseline', type=Path)
    p.add_argument('--current', type=Path, required=True)
    p.add_argument('--real', action='store_true')
    p.add_argument('--wal', action='store_true', help='Enable a private WAL per gateway; requires MySQL')
    p.add_argument('--request-bytes', type=int, default=4)
    p.add_argument('--quota-checks', action='store_true', help='Enforce high but finite RPM/TPM/concurrency during load')
    p.add_argument('--mysql-profile', action='store_true', help='Capture aggregate DB waits and status outside measured windows')
    p.add_argument('--build-manifest', type=Path, help='JSON source/binary SHA256 captured at build time')
    p.add_argument('--requests', type=int, default=2000)
    p.add_argument('--concurrency', type=int, nargs='+', default=[1, 16, 64, 128])
    p.add_argument('--repeat', type=int, default=2)
    p.add_argument('--warmup', type=int, default=200)
    p.add_argument('--instances', type=int, nargs='+', default=[1, 2])
    p.add_argument('--databases', nargs='+', choices=['none', 'redis', 'mysql', 'both'], default=['none', 'redis', 'mysql', 'both'])
    p.add_argument('--response-bytes', type=int, default=1024)
    p.add_argument('--latency-ms', type=float, default=0)
    p.add_argument('--chunks', type=int, default=8)
    p.add_argument('--interval-ms', type=float, default=0)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    if min(args.requests, args.repeat, *args.concurrency, *args.instances) < 1 or args.warmup < 0:
        p.error('Counts must be positive; warmup nonnegative')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    raw = args.output.with_suffix('.samples.jsonl.gz')
    if args.output.exists() or raw.exists():
        p.error('Output already exists; use a new path to preserve evidence')
    report = {'utc': datetime.datetime.now(datetime.timezone.utc).isoformat(),
              'head': subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT, text=True).strip(),
              'workspace_source_sha256': source_hashes(), 'script_sha256': {str(f.relative_to(ROOT)): hashlib.sha256(f.read_bytes()).hexdigest()
                        for f in (Path(__file__).resolve(), ROOT/'scripts/bench_modelgate.py', ROOT/'scripts/mock_upstream.py')},
              'environment': {'platform': platform.platform(), 'cpu_count': os.cpu_count(),
                 'meminfo': Path('/proc/meminfo').read_text(), 'cpuinfo': Path('/proc/cpuinfo').read_text().split('\n\n')[0]},
              'parameters': {k: str(v) if isinstance(v, Path) else v for k, v in vars(args).items()},
              'method': 'closed loop, new TCP per request, nearest-rank successful latency; warmup excluded; direct-upstream control is a separate run; difference of means is NOT isolated gateway processing time; CPU is gateway process CPU (100%=one core); RSS and queue sampling 50ms may miss peaks; raw samples in companion gzip JSONL', 'rows': []}
    def save():
        args.output.write_text(json.dumps(report, indent=2) + '\n')
    if args.build_manifest:
        manifest = json.loads(args.build_manifest.read_text())
        if manifest['binary_sha256'] != hashlib.sha256(args.current.read_bytes()).hexdigest():
            p.error('Build manifest does not match current binary')
        report['measured_build'] = manifest
    save()
    with gzip.open(raw, 'xt') as rawfile, tempfile.TemporaryDirectory(prefix='mg-engineering-matrix-') as tmp, support.Processes(tmp) as proc:
        up = support.port()
        if args.real:
            llama = Path(os.environ.get('MODELGATE_LLAMA_SERVER', ''))
            model = Path(os.environ.get('MODELGATE_GGUF', ''))
            if not llama.is_file() or not model.is_file():
                p.error('Real mode requires MODELGATE_LLAMA_SERVER and MODELGATE_GGUF')
            proc.start([llama.resolve(), '-m', model.resolve(), '--alias', 'm', '--host', '127.0.0.1', '--port', up,
                        '-c', '2048', '-t', '2', '--parallel', '1'], 'llama')
        else:
            proc.start([sys.executable, ROOT/'scripts/mock_upstream.py', '--port', up,
                '--response-bytes', args.response_bytes, '--latency-ms', args.latency_ms,
                '--chunks', args.chunks, '--interval-ms', args.interval_ms], 'mock')
        support.eventually(lambda: support.call(up, '/v1/models', 'GET')[0] == 200, 90)
        def run(label, gates, ports, dbmode, instances, sha):
            request_options = {'request_bytes': args.request_bytes,
                               'expected_content_bytes': None if args.real else args.response_bytes,
                               'token_budget': 16 if args.quota_checks and gates else None}
            identifiers = set()
            for stream in (False, True):
                for concurrency in args.concurrency:
                    for repeat in range(args.repeat):
                        if args.warmup:
                            warm, warm_rows = measure(ports, 'm', stream, support.KEY, args.warmup, concurrency, **request_options)
                            identifiers.update(r['request_id'] for r in warm_rows if r.get('request_id'))
                            if warm['errors']:
                                raise RuntimeError('Warmup errors: ' + json.dumps(warm))
                        before = resources(gates) if gates else None
                        mb = [metrics(port) for port in ports] if gates else []
                        observations = [before] if gates else []
                        metric_samples = []
                        sampling_errors = []
                        done = threading.Event()
                        def sample():
                            while not done.wait(.05):
                                try:
                                    observations.append(resources(gates))
                                    metric_samples.append([metrics(port) for port in ports])
                                except (OSError, ValueError, http.client.HTTPException) as exc:
                                    sampling_errors.append(type(exc).__name__)
                        watcher = threading.Thread(target=sample)
                        if gates:
                            watcher.start()
                        try:
                            summary, samples = measure(ports, 'm', stream, support.KEY, args.requests, concurrency, **request_options)
                            identifiers.update(r['request_id'] for r in samples if r.get('request_id'))
                        finally:
                            done.set()
                            if gates:
                                watcher.join()
                        after = resources(gates) if gates else None
                        ma = [metrics(port) for port in ports] if gates else []
                        row = {'id': len(report['rows']), 'binary': label, 'binary_sha256': sha, 'inference': 'real' if args.real else 'Mock',
                               'database': dbmode, 'instances': instances, 'stream': stream, 'round': repeat, **summary}
                        if gates:
                            observations.append(after)
                            row.update(gateway_cpu_sec=after['cpu_sec']-before['cpu_sec'],
                                gateway_cpu_percent=100*(after['cpu_sec']-before['cpu_sec'])/summary['elapsed_sec'],
                                rss_peak_sum_kib=max(r['rss_sum_kib'] for r in observations),
                                threads_peak_sum=max(r['threads_sum'] for r in observations),
                                metrics_before=mb, metrics_after=ma, sampling_errors=sampling_errors,
                                active_peak_sampled={pool: max(sum(m.get('modelgate_pool_active{pool="' + pool + '"}', 0)
                                    for m in snapshot) for snapshot in [mb, *metric_samples, ma])
                                    for pool in ('work', 'control', 'stream')},
                                queue_peak_sampled={key: max(sum(m.get(key, 0) for m in snapshot) for snapshot in [mb, *metric_samples, ma])
                                    for key in ('modelgate_work_queue_size', 'modelgate_pool_queued{pool="work"}',
                                                'modelgate_pool_queued{pool="control"}', 'modelgate_pool_queued{pool="stream"}',
                                                'modelgate_audit_queue_size')})
                        rawfile.write(json.dumps({'id': row['id'], 'samples': samples}) + '\n')
                        rawfile.flush()
                        report['rows'].append(row)
                        save()
                        print(json.dumps({k:v for k,v in row.items() if not k.startswith('metrics_')}), flush=True)
            return identifiers
        # Run a direct control at the same concurrency/chunk schedule, without gate/DB.
        run('direct-upstream', [], [up], 'none', 0, None)
        report['audit_validation'] = []
        # Database fixtures have private temporary data directories and no production credentials.
        with support.services(proc) as db:
            binaries = [('baseline', args.baseline), ('current', args.current)] if args.baseline else [('current', args.current)]
            for label, binary in binaries:
                support.BIN = binary.resolve()
                sha = hashlib.sha256(binary.read_bytes()).hexdigest()
                for dbmode in args.databases:
                    # MySQL config is persisted: separate logical database per configuration.
                    database = 'matrix_' + label + '_' + dbmode
                    db['sql']('CREATE DATABASE ' + database + '; USE ' + database + ';\n' + '\n'.join(f.read_text() for f in sorted((ROOT/'migrations').glob('*.sql'))))
                    for instances in args.instances:
                        audit_before, usage_before = map(int, db['sql']('USE ' + database + '; SELECT COUNT(*) FROM request_audits; SELECT COUNT(*) FROM usage_records').splitlines())
                        cfg = support.config(up, redis={'enabled': dbmode in ('redis', 'both'), 'port': db['redis'],
                            'prefix': database + str(instances), 'pool_size': 8},
                            mysql={**db['mysql_config'], 'database': database, 'enabled': dbmode in ('mysql', 'both')},
                            traffic={'request_timeout_ms': 30000})
                        cfg['listen'].update(work_threads=8, stream_threads=8, work_queue=256, stream_queue=256,
                                             queue_timeout_ms=15000, health_interval_ms=5000)
                        if args.quota_checks:
                            cfg['listen'].update(rpm_limit=1000000, tpm_limit=1000000000, max_concurrency=512)
                            cfg.setdefault('traffic', {}).update(rpm_burst=1000000)
                        cfg['logging'] = {'path': str(Path(tmp)/'requests.log'), 'level': 'WARN'}
                        gates, ports = [], []
                        for index in range(instances):
                            cfg['listen']['port'] = support.port()
                            if args.wal and dbmode in ('mysql', 'both'):
                                cfg.setdefault('audit', {})['wal'] = {'enabled': True, 'directory': str(Path(tmp)/f'wal-{label}-{dbmode}-{instances}-{index}')}
                            gate, port = proc.gate(cfg, f'{label}-{dbmode}-{instances}-{index}')
                            actual_wal = json.loads(support.call(port, '/admin/status', 'GET', key=support.ADMIN)[2])['persistence']['wal_enabled']
                            assert actual_wal == (args.wal and dbmode in ('mysql', 'both')), 'WAL runtime setting differs from requested profile'
                            gates.append(gate); ports.append(port)
                        if args.mysql_profile:
                            status_before = db['sql']("SHOW GLOBAL STATUS WHERE Variable_name IN ('Com_commit','Com_stmt_prepare','Com_stmt_execute','Innodb_data_fsyncs','Innodb_buffer_pool_reads','Innodb_row_lock_waits')")
                        identifiers = run(label, gates, ports, dbmode, instances, sha)
                        if args.mysql_profile:
                            profile = {'binary': label, 'database': dbmode, 'instances': instances,
                                'before': status_before,
                                'after': db['sql']("SHOW GLOBAL STATUS WHERE Variable_name IN ('Com_commit','Com_stmt_prepare','Com_stmt_execute','Innodb_data_fsyncs','Innodb_buffer_pool_reads','Innodb_row_lock_waits')"),
                                'waits': db['sql']("SELECT EVENT_NAME,COUNT_STAR,ROUND(SUM_TIMER_WAIT/1000000000,3) FROM performance_schema.events_waits_summary_global_by_event_name WHERE COUNT_STAR>0 ORDER BY SUM_TIMER_WAIT DESC LIMIT 12")}
                            report.setdefault('mysql_profiles', []).append(profile)
                        # HTTP success is independent of asynchronous durability. Preserve
                        # queue-full drops as measured outcomes; do not silently enlarge queues.
                        # HTTP read completion can precede Finalize. Wait for the exact
                        # issued set size before taking accounting/terminating the process.
                        support.eventually(lambda: sum(metrics(port).get('modelgate_audit_finalized_total', 0) for port in ports) >= len(identifiers), 10)
                        final_metrics = [metrics(port) for port in ports]
                        finalized = sum(m['modelgate_audit_finalized_total'] for m in final_metrics)
                        for gate in gates:
                            proc.stop(gate)
                        if dbmode in ('mysql', 'both'):
                            counts = db['sql']('USE ' + database + '; SELECT COUNT(*) FROM request_audits; SELECT COUNT(*) FROM usage_records').splitlines()
                            persisted = set(db['sql']('USE ' + database + '; SELECT request_id FROM request_audits').splitlines())
                            report['audit_validation'].append({'binary': label, 'database': dbmode, 'instances': instances,
                                'finalized_including_warmup': finalized, 'response_request_ids': len(identifiers),
                                'response_ids_absent_after_shutdown': len(identifiers - persisted),
                                'accounting_before_shutdown': [{k:v for k,v in m.items() if 'audit_' in k or 'wal_' in k or 'active_leases' in k} for m in final_metrics], 'audit_rows_added_after_shutdown': int(counts[0])-audit_before,
                                'usage_rows_added_after_shutdown': int(counts[1])-usage_before,
                                'missing_audit_rows': finalized-(int(counts[0])-audit_before),
                                'dropped_before_shutdown': sum(m['modelgate_audit_dropped_total'] for m in final_metrics)})
                            save()
    report['complete'] = True
    report['errors'] = sum(r['errors'] for r in report['rows'])
    save()
    return 2 if report['errors'] else 0


if __name__ == '__main__':
    raise SystemExit(main())
