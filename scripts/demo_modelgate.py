#!/usr/bin/env python3
"""本地演示 ModelGate 的并发保护，也可查看路由、SSE 和完整指标。"""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from hashlib import sha256
import http.client
import json
import os
from pathlib import Path
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_BIN = ROOT / "build" / "modelgate"
LOCAL_BIN = ROOT / "build" / "local-main-release" / "modelgate"
ECHO = ROOT / "scripts" / "echo_upstream.py"

sys.path.insert(0, str(ROOT / "tests"))
from integration_tenant_platform import BATCH, Fixture, USAGE, upstream
from support import ADMIN, Processes, call, chat, config, eventually, port


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def occupied_slots(gateway):
    status, _, body = call(gateway, "/metrics", "GET", key=ADMIN, timeout=2)
    require(status == 200, f"读取网关指标返回 HTTP {status}")
    names = (b"modelgate_active_leases", b"modelgate_batch_admission_inflight")
    values = dict(line.split() for line in body.splitlines() if line.split(b" ", 1)[0] in names)
    return tuple(int(values[name]) for name in names)


def show_isolation(proc):
    print("场景  离线评测和在线聊天共用模型入口（本地 Mock 上游）")
    total_limit, batch_limit = 2, 1
    print(f"规则  总共 {total_limit} 个并发槽位，离线评测最多占 {batch_limit} 个")
    with upstream() as upstream_port:
        cfg = config(upstream_port, logging={"path": str(proc.directory / "runtime.log")},
                     traffic={"batch_concurrency": batch_limit, "request_timeout_ms": 17000})
        # 让第二个离线请求进入并发配额检查，避免入口先返回 503。
        cfg["listen"].update(max_concurrency=total_limit, batch_admission_limit=2,
                             stream_async=True, stream_admission_limit=3)
        cfg["upstreams"][0]["timeout_ms"] = 16000
        cfg["agents"].append({"agent_id": "offline", "traffic_class": "batch", "models": ["m"],
                              "keys": [{"key_id": "offline", "digest": sha256(BATCH.encode()).hexdigest()}]})
        _, gateway = proc.gate(cfg)

        Fixture.json_started.clear()
        Fixture.json_continue.clear()
        with ThreadPoolExecutor(max_workers=1) as executor:
            first = executor.submit(call, gateway, body=chat(test_case="blocked_json"), key=BATCH, timeout=18)
            try:
                require(Fixture.json_started.wait(4), "首个离线请求未抵达模拟上游")
                total, offline = occupied_slots(gateway)
                print(f"离线评测  首个请求已到上游，离线占用 {offline}/{batch_limit}，总占用 {total}/{total_limit}")
                require((total, offline) == (1, 1) and not first.done(), "未确认首个离线请求正在占用槽位")

                status, _, body = call(gateway, body=chat(), key=BATCH, timeout=2)
                code = json.loads(body).get("error", {}).get("code")
                print(f"离线评测  再提交一条，返回 HTTP {status} {code or ''}".rstrip())
                require((status, code) == (429, "BATCH_SHARED_LIMIT"), "超额离线请求未被并发上限拒绝")

                status, _, body = call(gateway, body=chat(), timeout=2)
                print(f"在线聊天  发送一条请求，返回 HTTP {status}")
                require(status == 200 and json.loads(body).get("usage") == USAGE, "在线请求未收到预期上游响应")
                eventually(lambda: occupied_slots(gateway) == (1, 1), timeout=2)
                require(not first.done(), "在线请求完成前，首个离线请求已结束")
            finally:
                Fixture.json_continue.set()
            status, _, body = first.result(timeout=4)
            require(status == 200 and json.loads(body).get("usage") == USAGE, "首个离线请求未正常结束")
            eventually(lambda: occupied_slots(gateway) == (0, 0), timeout=2)
    print(f"PASS  在线聊天先于首个离线请求完成。放行首个离线请求后收到 HTTP {status}，槽位已归还")


def show_smoke(proc):
    upstreams = []
    for name, model in (("test-a-1", "local-model-a"), ("test-a-2", "local-model-a"),
                        ("test-b-1", "local-model-b")):
        upstream_port = port()
        proc.start([sys.executable, ECHO, "--port", upstream_port], name)
        eventually(lambda: call(upstream_port, "/v1/models", "GET", timeout=1)[0] == 200, timeout=5)
        upstreams.append({"name": name, "model": model, "base_url": f"http://127.0.0.1:{upstream_port}/v1",
                          "timeout_ms": 5000, "enabled": True})

    cfg = {"listen": {"host": "127.0.0.1", "port": port(), "io_threads": 2,
                      "work_threads": 4, "health_interval_ms": 500},
           "logging": {"path": str(proc.directory / "runtime.log")},
           "auth": {"enabled": False}, "upstreams": upstreams}
    _, gateway = proc.gate(cfg)
    print("ModelGate demo (all upstreams are test doubles, not real models)")
    status, _, content = call(gateway, "/healthz", "GET")
    print("health:", status, content.decode())
    require(status == 200, "health request failed")

    for model in ("local-model-a", "local-model-b"):
        status, headers, content = call(gateway, body=chat(model=model))
        routed = headers.get("X-ModelGate-Upstream")
        require(status == 200 and any(u["model"] == model and u["name"] == routed for u in upstreams),
                f"routing failed: {model} returned HTTP {status} via {routed}")
        body = json.loads(content)
        print(f"{model}: {status} upstream={routed} content={body['choices'][0]['message']['content']!r}")

    with closing(http.client.HTTPConnection("127.0.0.1", gateway, timeout=10)) as client:
        start = time.monotonic()
        client.request("POST", "/v1/chat/completions", body=json.dumps(chat(model="local-model-a", stream=True)),
                       headers={"Content-Type": "application/json"})
        with client.getresponse() as response:
            first = response.readline()
            elapsed = time.monotonic() - start
            rest = response.read()
            media = response.getheader("Content-Type", "")
            print(f"SSE: status={response.status} type={media} "
                  f"encoding={response.getheader('Transfer-Encoding')} first={elapsed:.3f}s")
            has_done = b"data: [DONE]" in first + rest
            print("SSE contains [DONE]:", has_done)
            require(response.status == 200 and media.startswith("text/event-stream") and has_done,
                    "SSE request failed")

    status, _, body = call(gateway, "/metrics", "GET")
    require(status == 200, f"metrics returned HTTP {status}")
    print("metrics:")
    for line in body.decode().splitlines():
        if line.startswith("modelgate_"):
            print("  " + line)
    print("PASS")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--smoke", action="store_true", help="显示普通路由、SSE 和完整指标样本")
    args = parser.parse_args()
    default_bin = DEFAULT_BIN if DEFAULT_BIN.is_file() else LOCAL_BIN
    binary = Path(os.environ.get("MODELGATE_BIN", default_bin)).resolve()
    if not binary.is_file():
        parser.error(f"找不到网关 {binary}。请按 README 构建，或设置 MODELGATE_BIN。")

    try:
        with tempfile.TemporaryDirectory(prefix="modelgate-demo-") as directory, Processes(directory, binary) as proc:
            (show_smoke if args.smoke else show_isolation)(proc)
    except (OSError, http.client.HTTPException, ValueError, KeyError, RuntimeError, AssertionError) as error:
        sys.stdout.flush()
        print(f"FAIL  {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
