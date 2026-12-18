"""Exercise the bundled console and config API against an isolated gateway."""
import json
import sys
import tempfile

from support import ADMIN, Processes, call, config, eventually, chat, port, ROOT


def main():
    with tempfile.TemporaryDirectory(prefix="mg-console-") as root, Processes(root) as proc:
        upstream = port()
        proc.start([sys.executable, ROOT / "scripts/echo_upstream.py", "--port", upstream], "upstream")
        eventually(lambda: call(upstream, "/v1/models", "GET")[0] == 200)
        cfg = config(upstream)
        cfg["listen"].update(stream_async=True, stream_admission_limit=8)
        proc.gate(cfg, "console")
        gateway = cfg["listen"]["port"]
        status, headers, html = call(gateway, "/console", "GET", key="")
        assert status == 200 and "text/html" in headers["Content-Type"]
        assert headers["Cache-Control"] == "no-store"
        assert "frame-ancestors 'none'" in headers["Content-Security-Policy"]
        assert b"/console/app.js" in html
        assert call(gateway, "/console/app.js", "GET", key="")[0] == 200
        assert call(gateway, "/console/style.css", "GET", key="")[0] == 200
        assert call(gateway, "/admin/status", "GET", key="")[0] == 401
        status, _, body = call(gateway, "/admin/config", "GET", key=ADMIN)
        assert status == 200
        match = {"If-Match": str(json.loads(body)["version"])}
        update = {"served_model": "provider-v2", "weight": 4}
        assert call(gateway, "/admin/upstreams/up-a", "PATCH", update, ADMIN, match)[0] == 200
        assert call(gateway, "/admin/upstreams/up-a", "PATCH", update, ADMIN, match)[0] == 409
        _, _, body = call(gateway, "/admin/status", "GET", key=ADMIN)
        instance = json.loads(body)["upstreams"][0]
        assert instance["weight"] == 4 and instance["served_model"] == "provider-v2"
        _, _, body = call(gateway, "/v1/chat/completions", "POST", chat())
        assert json.loads(body)["model"] == "provider-v2"
        status, _, body = call(gateway, "/v1/chat/completions", "POST", chat(stream=True))
        assert status == 200 and b"[DONE]" in body and b"provider-v2" in body
        eventually(lambda: b"modelgate_requests_success_total 2\n" in
                   call(gateway, "/admin/metrics", "GET", key=ADMIN)[2])
        print(f"Evidence: unauthenticated admin=401, stale write=409; served_model={instance['served_model']}, "
              f"weight={instance['weight']}; SSE status={status} with [DONE]", flush=True)


if __name__ == "__main__":
    main()
