#!/usr/bin/env python3
"""Replay a paced JSON/SSE mix against a private local gateway and check its ledger."""

import argparse
import asyncio
import collections
import csv
import hashlib
import http.client
import json
import math
import os
import random
import secrets
import signal
import socket
import subprocess
import sys
import tempfile
import time
from contextlib import ExitStack
from pathlib import Path

from bench_mixed_traffic import (
    ADMIN,
    AUTH,
    error_code,
    http_request,
    ordinary,
    percentile,
    wire,
)
from mock_upstream import USAGE

SRC = Path(__file__).resolve().parents[1]
GATE, DEPS, DRIVER, MOCK = 0, 1, 2, 3
HZ = os.sysconf("SC_CLK_TCK")


def term(sig, frame):
    raise TimeoutError(f"watchdog signal {sig}")


MIX = ["json", "json", "json", "sse"]
POLICY = ("RPM_LIMIT", "TPM_LIMIT", "CONCURRENCY_LIMIT", "STREAM_ADMISSION_LIMIT")
STATUSES = (
    "Com_commit",
    "Com_rollback",
    "Innodb_os_log_written",
    "Innodb_os_log_fsyncs",
    "Innodb_log_waits",
    "Innodb_log_write_requests",
    "Innodb_log_writes",
    "Innodb_data_fsyncs",
    "Innodb_buffer_pool_reads",
    "Innodb_buffer_pool_wait_free",
    "Threads_running",
    "Binlog_commits",
    "Binlog_group_commits",
)
BODY = {
    kind: json.dumps(
        dict(
            model="m",
            stream=kind == "sse",
            modelgate_token_budget=16,
            messages=[dict(role="user", content="synthetic fixture")],
        )
    ).encode()
    for kind in MIX
}
REQUEST = {k: http_request("POST", "/v1/chat/completions", v) for k, v in BODY.items()}


def out(name, obj):
    (ROOT / name).write_text(json.dumps(obj, indent=2, sort_keys=True) + "\n")


def run(args, timeout=8, **kw):
    return subprocess.run(
        [str(x) for x in args],
        env=ENV,
        cwd=ROOT,
        check=True,
        timeout=timeout,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        **kw,
    ).stdout


def sql(text, timeout=8):
    return run(
        [
            "taskset",
            "-c",
            DEPS,
            "mysql",
            "--no-defaults",
            "--protocol=SOCKET",
            "-uroot",
            f"-S{SQL_SOCK}",
            "--connect-timeout=1",
            "-N",
            "-B",
            "--raw",
        ],
        input=text,
        timeout=timeout,
    ).strip()


def reserve_ports(n):
    with ExitStack() as st:
        socks = [st.enter_context(socket.socket()) for _ in range(n)]
        for s in socks:
            s.bind(("127.0.0.1", 0))
        return [s.getsockname()[1] for s in socks]


def start(st, name, cpu, args, env=None):
    log = st.enter_context((ROOT / f"{name}.log").open("wb"))
    p = subprocess.Popen(
        [
            str(x)
            for x in [
                "taskset",
                "-c",
                cpu,
                "prlimit",
                "--nofile=2048:2048",
                "--fsize=134217728:134217728",
                "--core=0:0",
                "--",
                *args,
            ]
        ],
        cwd=ROOT,
        env=ENV if env is None else env,
        stdout=log,
        stderr=subprocess.STDOUT,
    )

    def clean():
        if p.poll() is None:
            p.terminate()
            try:
                p.wait(12)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
                print("forced cleanup", name, flush=True)

    st.callback(clean)
    return p


def ready(p, test, sec=20):
    deadline = time.monotonic() + sec
    while time.monotonic() < deadline:
        if p.poll() is not None:
            raise RuntimeError(f"fixture {p.args} died rc={p.returncode}")
        try:
            if test():
                return
        except (OSError, subprocess.CalledProcessError, http.client.HTTPException):
            pass
        time.sleep(0.05)
    raise RuntimeError(f"fixture not ready: {p.args}")


def get_http(port, path, timeout=0.35):
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    try:
        c.request("GET", path, headers={"Authorization": "Bearer " + ADMIN, "Connection": "close"})
        r = c.getresponse()
        if r.status != 200:
            raise ValueError(f"{r.status} {path}")
        return r.read()
    finally:
        c.close()


def proc(pid, threads=False):
    path = Path(f"/proc/{pid}")
    status = dict(x.split(":", 1) for x in (path / "status").read_text().splitlines())

    def ticks(p):
        fields = (p / "stat").read_text().rsplit(")", 1)[1].split()
        return int(fields[11]) + int(fields[12])

    r = dict(
        ticks=ticks(path),
        rss_kib=int(status["VmRSS"].split()[0]),
        threads=int(status["Threads"]),
        affinity=status["Cpus_allowed_list"].strip(),
        fds=len(list((path / "fd").iterdir())),
    )
    if threads:
        r["thread_ticks"] = {}
        for t in sorted((path / "task").iterdir()):
            try:
                r["thread_ticks"][t.name] = ticks(t)
            except FileNotFoundError:
                pass
    return r


def env_info(pids):
    cgroot = Path("/sys/fs/cgroup")
    files = (
        "cpu.max",
        "cpu.stat",
        "cpuset.cpus.effective",
        "memory.max",
        "memory.high",
        "memory.current",
        "memory.events",
        "memory.swap.max",
        "pids.max",
        "io.max",
        "io.stat",
    )
    bypath = {}
    for pid in pids.values():
        cg = next(
            (
                line[3:]
                for line in Path("/proc", str(pid), "cgroup").read_text().splitlines()
                if line.startswith("0::")
            ),
            None,
        )
        if not cg:
            continue
        bypath[cg] = {}
        for d in [
            cgroot,
            *[cgroot.joinpath(*Path(cg).parts[1:i]) for i in range(2, len(Path(cg).parts) + 1)],
        ]:
            bypath[cg][str(d)] = {k: (d / k).read_text() for k in files if (d / k).exists()}
    return {
        "kernel": os.uname().release,
        "nproc": os.cpu_count(),
        "affinity": {n: proc(pid)["affinity"] for n, pid in pids.items()},
        "cgroups": bypath,
        "lscpu": run(["lscpu", "-e"]),
        "meminfo": Path("/proc/meminfo").read_text(),
        "disk": run(["findmnt", "-T", ROOT]),
        "disk_free": run(["df", "-h", ROOT]),
        "cpu_ticks_per_second": HZ,
        "profile": options.profile,
        "rate": options.rate,
        "stage_trace": options.stage_trace,
        "smoke": options.smoke,
        "seed": options.seed,
        "seconds": options.seconds,
        "direct_seconds": options.direct_seconds,
    }


def mysql_stat():
    p = sql(
        "SHOW GLOBAL STATUS WHERE Variable_name IN (" + ",".join(repr(x) for x in STATUSES) + ");"
        "SELECT 'PS_commit_count',COUNT_STAR FROM performance_schema.events_statements_summary_global_by_event_name WHERE EVENT_NAME='statement/sql/commit';"
        "SELECT 'PS_commit_wait_ps',SUM_TIMER_WAIT FROM performance_schema.events_statements_summary_global_by_event_name WHERE EVENT_NAME='statement/sql/commit';"
    )
    return {k: int(v) for k, v in (line.split("\t") for line in p.splitlines())}


def gate_stat(port):
    return {
        k[10:]: float(v)
        for k, v in (
            line.rsplit(" ", 1)
            for line in get_http(port, "/admin/metrics").decode().splitlines()
            if line.startswith("modelgate_")
        )
    }


def snapshot(pids, gateway=None, redis=None):
    ret = {
        "t": time.monotonic(),
        "procs": {n: proc(pid, n == "gate") for n, pid in pids.items()},
        "psi": {k: Path(f"/proc/pressure/{k}").read_text() for k in ("cpu", "memory", "io")},
        "cpu": Path("/proc/stat").read_text().splitlines()[:5],
    }
    if gateway is not None:
        ret["errors"] = {}
        getters = {
            "gate": lambda: gate_stat(gateway),
            "mysql": mysql_stat,
            "redis": lambda: dict(
                x.split(":", 1)
                for x in run(
                    ["taskset", "-c", DEPS, "redis-cli", "-h", "127.0.0.1", "-p", redis, "INFO"]
                ).splitlines()
                if ":" in x and not x.startswith("#")
            ),
        }
        for k, read in getters.items():
            try:
                ret[k] = read()
            except (OSError, ValueError, http.client.HTTPException, subprocess.SubprocessError) as exc:
                ret["errors"][k] = str(exc)
    return ret


async def measure(port, label, rate, seed, pids, gateway=None, redis=None, warm=False):
    loop = asyncio.get_running_loop()
    rows = []
    active = set()
    snaps = []
    rng = random.Random(seed)
    n = 4 if warm else rate * (options.direct_seconds if gateway is None else options.seconds)
    plan = []
    while len(plan) < n:
        block = MIX.copy()
        rng.shuffle(block)
        plan.extend(block)

    async def request(i, kind, scheduled):
        began = loop.time()
        row = dict(
            i=i,
            kind=kind,
            dispatch_ms=(began - scheduled) * 1000,
            scheduled_s=scheduled - start,
            status=None,
            request_id=None,
            ttft_ms=None,
            complete=False,
            ok=False,
            disposition="other",
        )

        async def on_response(status, fields, reader):
            row["status"] = status
            row["request_id"] = fields.get(b"x-request-id", b"").decode() or None
            row["headers_ms"] = (loop.time() - scheduled) * 1000
            if status != 200 or kind == "json":
                _, data = await ordinary(status, fields, reader)
                if status != 200:
                    code = error_code(data)
                    row["code"] = code
                    row["disposition"] = (
                        "policy_rejection"
                        if code in POLICY
                        else "timeout"
                        if status == 504 or "TIMEOUT" in code
                        else "http_error"
                    )
                else:
                    doc = json.loads(data)
                    row["ok"] = (
                        doc["choices"][0]["message"]["content"] == "x" * 1024 and doc["usage"] == USAGE
                    )
                    row["disposition"] = "success" if row["ok"] else "invalid_json"
                return
            assert fields.get(b"content-type", b"").startswith(b"text/event-stream")
            assert fields.get(b"transfer-encoding", b"").lower() == b"chunked"
            buffer = b""
            events = []
            while True:
                line = await reader.readline()
                if not line.endswith(b"\r\n"):
                    raise ValueError("missing HTTP terminal chunk")
                size = int(line, 16)
                if not 0 <= size <= 65536:
                    raise ValueError("invalid chunk")
                data = await reader.readexactly(size)
                if await reader.readexactly(2) != b"\r\n":
                    raise ValueError("invalid chunk framing")
                if size == 0:
                    break
                buffer += data
                while b"\n\n" in buffer:
                    part, buffer = buffer.split(b"\n\n", 1)
                    if not part.startswith(b"data: "):
                        raise ValueError("not a data event")
                    payload = part[6:]
                    if payload == b"[DONE]":
                        events.append("done")
                        continue
                    doc = json.loads(payload)
                    if doc.get("choices") and doc["choices"][0]["delta"].get("content"):
                        if row["ttft_ms"] is None:
                            row["ttft_ms"] = (loop.time() - scheduled) * 1000
                        events.append(doc["choices"][0]["delta"]["content"])
                    elif doc.get("usage") == USAGE:
                        events.append("usage")
                    else:
                        raise ValueError("unexpected SSE application event")
            row["content_events"] = sum(x.startswith("x") for x in events)
            row["done"] = "done" in events
            row["complete"] = (
                not buffer
                and events[-2:] == ["usage", "done"]
                and len(events) == 8
                and "".join(events[:-2]) == "x" * 1024
            )
            row["ok"] = row["complete"]
            row["disposition"] = "success" if row["ok"] else "incomplete_sse"

        try:
            async with asyncio.timeout_at(scheduled + 2.5):
                await wire(port, REQUEST[kind], on_response)
        except TimeoutError:
            row["disposition"] = "timeout"
        except (ValueError, OSError, EOFError, AssertionError, KeyError, TypeError) as exc:
            row["disposition"] = (
                "incomplete_sse" if kind == "sse" and row["status"] == 200 else "transport_or_protocol"
            )
            row["error"] = f"{type(exc).__name__}: {exc}"
        row["elapsed_ms"] = (loop.time() - scheduled) * 1000
        rows.append(row)

    def snap():
        return snapshot(pids, gateway, redis)

    sampling = True

    async def observe():
        while sampling:
            await asyncio.sleep(0.5)
            if sampling:
                snaps.append(await loop.run_in_executor(None, snap))

    before = snap() if not warm else None
    start = loop.time() + 0.03
    poll = asyncio.create_task(observe()) if not warm else None
    for i, kind in enumerate(plan[:n]):
        scheduled = start + i / rate
        await asyncio.sleep(max(0, scheduled - loop.time()))
        if len(active) >= 160:
            rows.append(
                dict(
                    i=i,
                    kind=kind,
                    status=None,
                    request_id=None,
                    ttft_ms=None,
                    ok=False,
                    complete=False,
                    disposition="driver_cap",
                    scheduled_s=scheduled - start,
                    dispatch_ms=(loop.time() - scheduled) * 1000,
                    elapsed_ms=None,
                )
            )
        else:
            task = asyncio.create_task(request(i, kind, scheduled))
            active.add(task)
            task.add_done_callback(active.discard)
    await asyncio.gather(*active)
    sampling = False
    if poll is not None:
        after = snapshot(pids)  # Process CPU window through the last response, not extra drain.
        await poll
        snaps.append(snap())
    else:
        after = None
    rows.sort(key=lambda r: r["i"])
    out(
        label + ".raw.json",
        dict(rows=rows, before=before, after=after, scrapes=snaps, offer_start_ns=int(start * 1e9)),
    )
    stats = dict(
        count=len(rows),
        dispositions=dict(collections.Counter(r["disposition"] for r in rows)),
        status_codes=dict(collections.Counter(str(r["status"]) for r in rows)),
        errors=dict(collections.Counter(r["code"] for r in rows if r.get("code"))),
        dispatch_p99_ms=percentile([r["dispatch_ms"] for r in rows], 0.99),
    )
    for kind in ("json", "sse"):
        classes = [r for r in rows if r["kind"] == kind]
        good = [r for r in classes if r["ok"]]
        stats[kind] = dict(
            offered=len(classes),
            success=len(good),
            success_rate=len(good) / len(classes),
            full_body_or_stream_p99_ms=percentile([r["elapsed_ms"] for r in good], 0.99),
        )
    first = [r["ttft_ms"] for r in rows if r["kind"] == "sse" and r["ok"]]
    for key, fraction in (("p50", 0.50), ("p95", 0.95), ("p99", 0.99), ("max", 1.0)):
        stats["sse"][f"first_content_{key}_ms"] = percentile(first, fraction)
    if after:
        elapsed = after["t"] - before["t"]
        stats["mean_vcpu_pct"] = {
            k: round((v["ticks"] - before["procs"][k]["ticks"]) / HZ / elapsed * 100, 2)
            for k, v in after["procs"].items()
        }
        # The last metrics scrape may finish after the CPU measurement window.
        timeline = sorted([before, *snaps, after], key=lambda x: x["t"])
        samples = [x["procs"]["gate"] for x in timeline]
        if gateway is not None:
            with (ROOT / "resources.csv").open("w", newline="") as f:
                writer = csv.writer(f, lineterminator="\n")
                writer.writerow(["seconds", "rss_kib", "fds", "threads", "cpu_ticks"])
                for snap_at, sample in zip(timeline, samples):
                    writer.writerow(
                        [
                            round(snap_at["t"] - before["t"], 3),
                            sample["rss_kib"],
                            sample["fds"],
                            sample["threads"],
                            sample["ticks"],
                        ]
                    )
        stats["gateway_resources"] = {
            key: {"start": samples[0][key], "peak": max(x[key] for x in samples), "end": samples[-1][key]}
            for key in ("fds", "rss_kib")
        }
        stats["peak_rss_kib"] = {
            k: max(x["procs"][k]["rss_kib"] for x in [before, after, *snaps]) for k in pids
        }
        stats["seconds_before_to_last"] = elapsed
    return rows, stats, before, snaps


def drain(port):
    start = time.monotonic()
    deadline = start + 3
    keys = [
        "audit_queue_size",
        "audit_inflight",
        "wal_pending_records",
        "active_requests",
        "stream_admission_inflight",
        "stream_async_active",
    ]
    while True:
        m = gate_stat(port)
        if all(m[k] == 0 for k in keys) or time.monotonic() >= deadline:
            break
        time.sleep(0.05)
    return {
        "ms": round((time.monotonic() - start) * 1000, 3),
        "zero": all(m[k] == 0 for k in keys),
        "metrics": m,
    }


def ledger():
    stmts = {
        "audit": "request_id,http_status,state,JSON_UNQUOTE(JSON_EXTRACT(record,'$.request_id')) FROM request_audits",
        "usage": "request_id,input_tokens,output_tokens,total_tokens,usage_source FROM usage_records",
        "attempt": "request_id,attempt_no,meter_state,http_status,prompt_tokens,completion_tokens,total_tokens,IF(finished_at IS NULL,0,1) FROM usage_attempts",
    }
    return {
        k: [line.split("\t") for line in sql("USE modelgate; SELECT " + s + " ORDER BY 1;").splitlines()]
        for k, s in stmts.items()
    }


def reconcile(rows, prev, nxt, start_m, end_m):
    new = {}
    for k, table in nxt.items():
        old = set(r[0] for r in prev[k])
        new[k] = [item for item in table if item[0] not in old]
    index = {k: {r[0]: r[1:] for r in table} for k, table in new.items()}
    ids = {r["request_id"] for r in rows if r["request_id"]}
    issues = {}
    pre_expired = sum(
        not r["request_id"] and r["status"] == 503 and r.get("code") == "QUEUE_TIMEOUT" for r in rows
    )
    expkeys = [k for k in start_m if "work" in k and "expired_total" in k]
    expirations = {k: int(end_m[k] - start_m[k]) for k in expkeys}
    if pre_expired and pre_expired not in expirations.values():
        issues["pre_context_expirations"] = [pre_expired, expirations]
    if len(ids) != len(rows) - pre_expired:
        issues["missing_or_duplicate_wire_ids"] = len(rows) - pre_expired - len(ids)
    for k, expected in [
        ("audit", ids),
        ("usage", ids),
        ("attempt", {r["request_id"] for r in rows if r["ok"] and r["request_id"]}),
    ]:
        seen = set(index[k])
        missing = expected - seen
        extra = seen - expected
        if k == "attempt":
            extra = seen - ids  # Non-200 may have made an attempt; validate nonpending below.
        if missing or extra or len(seen) != len(new[k]):
            issues[k] = dict(
                missing=sorted(missing), extra=sorted(extra), duplicate_rows=len(new[k]) - len(seen)
            )
    bad = []
    for r in rows:
        i = r["request_id"]
        if not i:
            continue
        audit = index["audit"].get(i)
        usage = index["usage"].get(i)
        attempt = index["attempt"].get(i)
        if audit is None or audit[0] != str(r["status"]) or audit[2] != i:
            bad.append([i, "audit", audit])
        if r["ok"] and usage != ["4", "3", "7", "upstream"]:
            bad.append([i, "usage", usage])
        if r["ok"] and attempt != ["1", "confirmed", "200", "4", "3", "7", "1"]:
            bad.append([i, "attempt", attempt])
        if attempt and (attempt[1] == "pending" or attempt[-1] != "1"):
            bad.append([i, "not_terminal", attempt])
        if (r["disposition"] == "policy_rejection" or r.get("code") in ("BAD_JSON", "QUEUE_TIMEOUT")) and (
            attempt or usage != ["NULL", "NULL", "NULL", "unavailable"]
        ):
            bad.append([i, "pre_dispatch_should_be_unmetered", usage, attempt])
        if (
            attempt
            and attempt[1] in ("unknown", "not_sent")
            and (attempt[3:6] != ["NULL", "NULL", "NULL"] or usage != ["NULL", "NULL", "NULL", "unavailable"])
        ):
            bad.append([i, "unproven_usage_should_stay_null", usage, attempt])
    if bad:
        issues["row_values"] = bad
    counters = {
        k: int(end_m.get(k, 0) - start_m.get(k, 0))
        for k in (
            "audit_generated_total",
            "audit_write_success_total",
            "audit_dropped_total",
            "audit_write_failed_total",
            "wal_errors_total",
            "wal_full_total",
            "wal_appended_total",
        )
    }
    for k in ("audit_generated_total", "audit_write_success_total", "wal_appended_total"):
        if counters[k] != len(rows) - pre_expired:
            issues[k] = [counters[k], len(rows) - pre_expired]
    for k in ("audit_dropped_total", "audit_write_failed_total", "wal_errors_total", "wal_full_total"):
        if counters[k]:
            issues[k] = counters[k]
    return dict(
        rows={k: len(v) for k, v in new.items()},
        issues=issues,
        counters=counters,
        pre_context_expirations=pre_expired,
        pool_expirations=expirations,
    )


def cfg(port, mock, re_port):
    j = json.loads((SRC / "config/modelgate.compose.json").read_text())
    j["listen"].update(
        host="127.0.0.1",
        port=port,
        io_threads=2,
        work_threads=4,
        stream_threads=2,
        stream_async=True,
        stream_admission_limit=80,
        control_threads=2,
        work_queue=128,
        stream_queue=64,
        queue_timeout_ms=500,
        rpm_limit=60000,
        tpm_limit=2000000,
        max_concurrency=128,
    )
    j["traffic"].update(
        request_timeout_ms=2000,
        retry_attempts=1,
        retry_http_errors=False,
        rpm_burst=2000,
        agent_defaults=dict(rpm=60000, tpm=2000000, concurrency=128),
    )
    j["agents"] = [
        dict(
            agent_id="synthetic",
            name="synthetic",
            enabled=True,
            models=["m"],
            keys=[
                dict(
                    key_id="fixture",
                    digest=hashlib.sha256(AUTH.encode()).hexdigest(),
                    enabled=True,
                    expires_at=0,
                )
            ],
        )
    ]
    j["models"] = [dict(name="m", enabled=True)]
    j["upstreams"] = [
        dict(
            name="test-mock", model="m", base_url=f"http://127.0.0.1:{mock}/v1", timeout_ms=1600, enabled=True
        )
    ]
    j["redis"].update(host="127.0.0.1", port=re_port, prefix="mgmix", failure_policy="deny")
    j["mysql"].update(host="localhost", socket=str(SQL_SOCK), user="modelgate", database="modelgate")
    j["audit"].update(usage_ledger=True)
    j["audit"]["wal"].update(directory=str(ROOT / "wal"), max_bytes=64 * 1024**2)
    j["logging"]["path"] = str(ROOT / "gateway-runtime.log")
    return j


def durability(d, redisport):
    keys = "version innodb_flush_log_at_trx_commit sync_binlog log_bin performance_schema innodb_buffer_pool_size innodb_redo_log_capacity skip_networking innodb_flush_method binlog_group_commit_sync_delay innodb_use_fdatasync autocommit".split()
    mysql = dict(
        zip(keys, sql("SELECT " + ",".join("@@global." + key for key in keys) + ";").split("\t"), strict=True)
    )
    expected = dict(
        innodb_flush_log_at_trx_commit="1",
        sync_binlog="1",
        log_bin="1",
        performance_schema="1",
        skip_networking="1",
        innodb_flush_method="fsync",
        binlog_group_commit_sync_delay="0",
        autocommit="1",
    )
    assert all(mysql[k] == v for k, v in expected.items()), mysql
    redisvars = run(
        [
            "redis-cli",
            "-h",
            "127.0.0.1",
            "-p",
            redisport,
            "CONFIG",
            "GET",
            "appendonly",
            "appendfsync",
            "maxmemory",
            "maxmemory-policy",
        ]
    ).splitlines()
    redis = dict(zip(redisvars[::2], redisvars[1::2]))
    assert redis == {
        "appendonly": "yes",
        "appendfsync": "everysec",
        "maxmemory": "67108864",
        "maxmemory-policy": "noeviction",
    }, redis
    persistence = run(["redis-cli", "-h", "127.0.0.1", "-p", redisport, "INFO", "persistence"])
    assert "aof_enabled:1" in persistence and "aof_last_write_status:ok" in persistence, persistence
    return dict(mysql=mysql, redis=redis, redis_persistence=persistence, mysql_pid=d.pid)


def files(d):
    profile = sql("""SELECT EVENT_NAME,COUNT_STAR,SUM_TIMER_WAIT,COUNT_READ,SUM_TIMER_READ,SUM_NUMBER_OF_BYTES_READ,
           COUNT_WRITE,SUM_TIMER_WRITE,SUM_NUMBER_OF_BYTES_WRITE,COUNT_MISC,SUM_TIMER_MISC
           FROM performance_schema.file_summary_by_event_name
           WHERE EVENT_NAME LIKE 'wait/io/file/innodb/%' OR EVENT_NAME LIKE 'wait/io/file/sql/binlog%' ORDER BY EVENT_NAME;""")
    threads = sql(
        "SELECT THREAD_ID,NAME,TYPE,THREAD_OS_ID FROM performance_schema.threads ORDER BY THREAD_ID;"
    )
    return dict(
        t_ns=time.monotonic_ns(),
        pfs=[line.split("\t") for line in profile.splitlines()],
        threads=threads.splitlines(),
        status=mysql_stat(),
        proc_io=(Path("/proc") / str(d.pid) / "io").read_text(),
    )


def bad_json(gateport):
    c = http.client.HTTPConnection("127.0.0.1", gateport, timeout=3)
    try:
        c.request(
            "POST",
            "/v1/chat/completions",
            body=b"{",
            headers={
                "Authorization": "Bearer " + AUTH,
                "Connection": "close",
                "Content-Type": "application/json",
            },
        )
        r = c.getresponse()
        data = json.loads(r.read())
        code = data["error"]["code"]
        row = dict(
            request_id=r.getheader("X-Request-Id"),
            status=r.status,
            code=code,
            ok=False,
            disposition="http_error",
        )
        assert row["request_id"] and row["status"] == 400 and code == "BAD_JSON", row
        return row
    finally:
        c.close()


def main():
    global options, BIN, ROOT, ENV, SQL_SOCK
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", type=Path, default=SRC / "build/local-main-release/modelgate")
    ap.add_argument("--profile", action="store_true", help="collect a separate GNU gprofng CPU profile")
    ap.add_argument("--seed", type=int, default=411)
    ap.add_argument("--rate", type=int, choices=(50, 125), default=125)
    ap.add_argument("--stage-trace", action="store_true", help="enable request_stage on the private gateway")
    ap.add_argument("--smoke", action="store_true", help="override durations: 2s direct, 4s gateway; not capacity data")
    ap.add_argument("--seconds", type=int, default=180, choices=[30, 180, 300])
    ap.add_argument("--direct-seconds", type=int, default=30, choices=[10, 30])
    options = ap.parse_args()
    if options.smoke:
        options.direct_seconds, options.seconds = 2, 4
    if not {GATE, DEPS, DRIVER, MOCK} <= os.sched_getaffinity(0):
        ap.error("This benchmark requires Linux logical CPUs 0 through 3")
    if not __debug__ or os.geteuid() == 0:
        ap.error("Run as a normal user with Python assertions enabled")
    BIN = options.binary.resolve(strict=True)

    signal.signal(signal.SIGTERM, term)
    ROOT = Path(tempfile.mkdtemp(prefix="mgmix-run.", dir="/tmp"))
    print(ROOT, flush=True)
    os.umask(0o077)
    assert (
        ROOT.is_dir()
        and ROOT.stat().st_uid == os.getuid()
        and ROOT.stat().st_mode & 0o777 == 0o700
        and not any(ROOT.iterdir())
    ), ROOT
    for n in ("home", "redis", "mysql", "wal"):
        (ROOT / n).mkdir()
    ENV = {
        "HOME": str(ROOT / "home"),
        "TMPDIR": str(ROOT),
        "LANG": "C.UTF-8",
        "PATH": "/usr/sbin:/usr/bin:/bin",
    }
    assert BIN.is_file()
    os.sched_setaffinity(0, {DRIVER})
    SQL_SOCK = ROOT / "mysql.sock"
    PASS = secrets.token_hex(24)
    KEY_ENV = {**ENV, "MODELGATE_ADMIN_KEY": ADMIN, "MODELGATE_MYSQL_PASSWORD": PASS}

    KEY_ENV["MODELGATE_STAGE_TRACE"] = "1" if options.stage_trace else "0"
    mockport, redisport, gateport = reserve_ports(3)
    pids = {"driver": os.getpid()}
    with ExitStack() as st:
        m = start(
            st,
            "mock",
            MOCK,
            [
                "python3",
                "-B",
                SRC / "scripts/mock_upstream.py",
                "--port",
                mockport,
                "--response-bytes",
                1024,
                "--chunks",
                6,
                "--latency-ms",
                6,
                "--interval-ms",
                4,
            ],
        )
        ready(m, lambda: get_http(mockport, "/v1/models"))
        pids["mock"] = m.pid
        r = start(
            st,
            "redis",
            DEPS,
            [
                "redis-server",
                "--port",
                redisport,
                "--bind",
                "127.0.0.1",
                "--dir",
                ROOT / "redis",
                "--protected-mode",
                "yes",
                "--appendonly",
                "yes",
                "--appendfsync",
                "everysec",
                "--maxmemory",
                "64mb",
                "--maxmemory-policy",
                "noeviction",
                "--maxclients",
                "64",
            ],
        )
        redis_ping = lambda: run(["redis-cli", "-h", "127.0.0.1", "-p", redisport, "PING"]).strip() == "PONG"
        ready(r, redis_ping)
        pids["redis"] = r.pid
        base = [
            "taskset",
            "-c",
            DEPS,
            "mysqld",
            "--no-defaults",
            f"--datadir={ROOT}/mysql",
            "--mysqlx=OFF",
            "--innodb-buffer-pool-size=128M",
            "--innodb-redo-log-capacity=32M",
        ]
        try:
            run([*base, "--initialize-insecure", "--skip-networking"], timeout=60)
        except subprocess.CalledProcessError as exc:
            (ROOT / "mysql-init.log").write_text(exc.stdout + "\n" + exc.stderr)
            raise
        mysql_args = [
            *base[3:],
            "--skip-networking",
            f"--socket={SQL_SOCK}",
            f"--pid-file={ROOT}/mysql.pid",
            "--innodb-flush-log-at-trx-commit=1",
            "--sync-binlog=1",
            "--log-bin=mgmix-bin",
            "--max-binlog-size=16M",
            "--max-connections=20",
            "--skip-name-resolve",
        ]
        d = start(st, "mysqld", DEPS, mysql_args)
        ready(d, lambda: sql("SELECT 1") == "1", 40)
        pids["mysql"] = d.pid
        sql(
            "CREATE DATABASE modelgate; CREATE USER 'modelgate'@'localhost' IDENTIFIED BY '" + PASS + "';"
            "GRANT SELECT, INSERT, UPDATE, DELETE ON modelgate.* TO 'modelgate'@'localhost'; USE modelgate;\n"
            + "\n".join(p.read_text() for p in sorted((SRC / "migrations").glob("*.sql")))
        )
        before_dur = durability(d, redisport)
        gcfg = cfg(gateport, mockport, redisport)
        assert (
            gcfg["audit"]["usage_ledger"]
            and gcfg["audit"]["wal"]["enabled"]
            and gcfg["audit"]["wal"]["sync_ms"] == 50
        )
        out("gate.json", gcfg)
        gargs = [BIN, "--config=" + str(ROOT / "gate.json")]
        launch = (
            ["gprofng", "collect", "app", "-p", "hi", "-o", str(ROOT / "gateway.er"), *gargs]
            if options.profile
            else gargs
        )
        g = start(st, "gate", GATE, launch, KEY_ENV)
        ready(g, lambda: get_http(gateport, "/healthz"))
        pids["gate"] = g.pid
        out(
            "environment.json",
            {
                **env_info(pids),
                "pids": pids,
                "durability": before_dur,
                "binary": str(BIN),
                "sha256": hashlib.sha256(BIN.read_bytes()).hexdigest(),
                "redis_version": run(["redis-server", "--version"]).strip(),
                "python": sys.version,
                "ports": dict(gateway=gateport, mock=mockport, redis=redisport),
            },
        )
        initial = drain(gateport)["metrics"]
        empty = ledger()
        assert all(not x for x in empty.values()), empty
        warm, ws, _, _ = asyncio.run(measure(gateport, "warmup", 10, 410, pids, warm=True))
        dd = drain(gateport)
        prior = ledger()
        wcheck = reconcile(warm, empty, prior, initial, dd["metrics"])
        out("warmup.summary.json", dict(summary=ws, ledger=wcheck, drain=dd))
        assert all(r["ok"] for r in warm) and dd["zero"] and not wcheck["issues"], (warm, wcheck)
        rate, seed = options.rate, options.seed
        row = {"rps": rate, "direct_rps": math.ceil(rate * 1.25), "direct": [], "gate": []}
        label = f"{rate}.{seed}.direct"
        req, stats, _, _ = asyncio.run(measure(mockport, label, row["direct_rps"], seed, pids))
        stats["pass"] = (
            all(x["ok"] for x in req)
            and stats["dispatch_p99_ms"] <= 5
            and stats["sse"]["first_content_p99_ms"] <= 60
            and all(stats["mean_vcpu_pct"][k] < 70 for k in ("driver", "mock"))
        )
        row["direct"].append(stats)
        print(label, json.dumps(stats), flush=True)
        time.sleep(0.3)
        if not stats["pass"]:
            row["verdict"] = "direct_not_qualified"
            out("summary.json", [row])
            raise SystemExit(row["verdict"])

        label = f"{rate}.{seed}.gate"
        start_io = files(d)
        req, s, before, snaps = asyncio.run(measure(gateport, label, rate, seed, pids, gateport, redisport))
        dd = drain(gateport)
        end_io = files(d)
        after = ledger()
        out(label + ".storage.json", dict(before=start_io, after=end_io))
        s["drain_ms"] = dd["ms"]
        s["drained"] = dd["zero"]
        s["scrape_errors"] = sum(bool(x["errors"]) for x in [before, *snaps])
        s["ledger"] = reconcile(req, prior, after, before["gate"], dd["metrics"])
        out(label + ".drain.json", dd)
        out(label + ".ledger.json", after)
        s["pass"] = (
            min(s[k]["success_rate"] for k in ("json", "sse")) >= 0.99
            and s["dispatch_p99_ms"] <= 20
            and s["sse"]["first_content_p99_ms"] is not None
            and s["sse"]["first_content_p99_ms"] <= 100
            and s["drained"]
            and not s["scrape_errors"]
            and not s["ledger"]["issues"]
            and s["mean_vcpu_pct"]["driver"] < 70
            and not s["dispositions"].get("driver_cap")
        )
        row["gate"].append(s)
        prior = after
        print(label, json.dumps(s), flush=True)
        row["verdict"] = "pass" if s["pass"] else "gate_did_not_meet_contract"
        out("summary.json", [row])
        time.sleep(0.3)
        before_reject = drain(gateport)
        assert before_reject["zero"]
        rejected = bad_json(gateport)
        last = drain(gateport)
        with_reject = ledger()
        reject_check = reconcile([rejected], prior, with_reject, before_reject["metrics"], last["metrics"])
        out("rejected.json", dict(wire=rejected, check=reject_check, drain=last))
        g.terminate()
        g.wait(timeout=12)
        final = ledger()
        out("final.ledger.json", final)
        d.terminate()
        d.wait(timeout=12)
        assert d.returncode == 0, d.returncode
        d2 = start(st, "mysql-restart", DEPS, mysql_args)
        ready(d2, lambda: sql("SELECT 1") == "1", 40)
        restarted_dur = durability(d2, redisport)
        gate2 = start(st, "gate-restart", GATE, gargs, KEY_ENV)
        ready(gate2, lambda: get_http(gateport, "/healthz"))
        replay = drain(gateport)
        rw = ledger()
        s2 = dict(before=before_dur, after=restarted_dur)
        out("post-restart.durability.json", s2)
        out("post-restart.ledger.json", rw)
        gate2.terminate()
        gate2.wait(timeout=12)
        verified = ledger()
        check = dict(
            gateway_exit=g.returncode,
            gateway_restart_exit=gate2.returncode,
            identical_to_last_drained=final == with_reject,
            identical_after_mysql_and_gate_restart=rw == final == verified,
            shutdown_drain=last["zero"],
            restart_drain=replay["zero"],
            durability_unchanged=before_dur["mysql"] == restarted_dur["mysql"]
            and before_dur["redis"] == restarted_dur["redis"],
            counts={k: len(v) for k, v in final.items()},
            reject=rejected,
            reject_check=reject_check,
        )
        out("final.check.json", check)
        assert all(
            (
                g.returncode == 0,
                gate2.returncode == 0,
                final == with_reject == rw == verified,
                last["zero"],
                replay["zero"],
                not reject_check["issues"],
                check["durability_unchanged"],
            )
        ), check

    print("Restart checks:", check["counts"], flush=True)
    if row["verdict"] != "pass":
        raise SystemExit(row["verdict"])


if __name__ == "__main__":
    main()
