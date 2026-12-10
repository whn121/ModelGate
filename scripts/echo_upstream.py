#!/usr/bin/env python3
"""OpenAI-compatible upstream test double: normal, SSE, failure modes."""
import argparse
import json
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class Handler(BaseHTTPRequestHandler):
    server_version = "EchoOpenAI/0.4"
    protocol_version = "HTTP/1.1"

    def _json(self, status, body):
        payload = json.dumps(body, ensure_ascii=False).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)

    def _chunk(self, data):
        self.wfile.write(f"{len(data):X}\r\n".encode() + data + b"\r\n")

    def do_GET(self):  # noqa: N802
        if self.path == "/v1/models":
            self._json(200, {"object": "list", "data": [{"id": "local-model"}]})
            return
        self.send_error(404)

    def do_POST(self):  # noqa: N802
        if self.path != "/v1/chat/completions":
            self.send_error(404)
            return
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length)
        try:
            req = json.loads(raw or b"{}")
        except ValueError:
            self.send_error(400)
            return
        model = req.get("model", "unknown")
        port = self.server.server_port
        if self.server.status != 200:
            self._json(self.server.status, {"error": "test_upstream_error"})
            return
        if req.get("stream") is True:
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-cache")
            self.send_header("Connection", "close")
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            for i in range(self.server.chunks):
                if i == self.server.fail_after:
                    # Close without the terminating zero chunk: a real partial
                    # chunked transfer, not a clean EOF.
                    self.close_connection = True
                    return
                payload = json.dumps({
                    "id": f"echo-{port}",
                    "object": "chat.completion.chunk",
                    "model": model,
                    "choices": [{"index": 0, "delta": {"content": f"chunk-{i} "}}],
                    "gateway_test_double": True,
                }, ensure_ascii=False)
                self._chunk(f"data: {payload}\n\n".encode())
                self.wfile.flush()
                time.sleep(self.server.delay_ms / 1000.0)
            if req.get("stream_options", {}).get("include_usage"):
                self._chunk(b'data: {"choices":[],"usage":{"prompt_tokens":4,"completion_tokens":3,"total_tokens":7}}\n\n')
            self._chunk(b"data: [DONE]\n\n")
            self._chunk(b"")
            self.wfile.flush()
            self.close_connection = True
            return
        self._json(200, {
            "id": f"echo-{port}",
            "object": "chat.completion",
            "model": model,
            "choices": [{
                "index": 0,
                "message": {
                    "role": "assistant",
                    "content": f"echo from upstream port {port}",
                },
                "finish_reason": "stop",
            }],
            "gateway_test_double": True,
            "usage": {"prompt_tokens": 4, "completion_tokens": 3, "total_tokens": 7},
        })

    def log_message(self, *_args):
        pass


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--status", type=int, default=200)
    parser.add_argument("--chunks", type=int, default=3)
    parser.add_argument("--delay-ms", type=int, default=200)
    parser.add_argument("--fail-after", type=int, default=-1)
    args = parser.parse_args()
    server = ThreadingHTTPServer((args.host, args.port), Handler)
    server.status = args.status
    server.chunks = args.chunks
    server.delay_ms = args.delay_ms
    server.fail_after = args.fail_after
    print(f"echo upstream on 127.0.0.1:{args.port}", flush=True)
    server.serve_forever()


if __name__ == "__main__":
    main()
