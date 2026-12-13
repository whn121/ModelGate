#!/usr/bin/env python3
"""Independent, deterministic Mock upstream. No inference; Python standard library only."""
import argparse
import json
import socket
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

USAGE = {'prompt_tokens': 4, 'completion_tokens': 3, 'total_tokens': 7}


class Server(ThreadingHTTPServer):
    request_queue_size = 512
    daemon_threads = True

    def get_request(self):
        conn, addr = super().get_request()
        conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        return conn, addr


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *_):
        pass

    def respond(self, status, content_type, payload):
        self.send_response(status)
        self.send_header('Content-Type', content_type)
        self.send_header('Content-Length', str(len(payload)))
        self.send_header('Connection', 'close')
        self.end_headers()
        self.close_connection = True
        self.wfile.write(payload)

    def do_GET(self):
        self.respond(200, 'application/json', b'{"object":"list","data":[{"id":"m"}]}')

    def do_POST(self):
        try:
            req = json.loads(self.rfile.read(int(self.headers.get('Content-Length', '0'))))
            args = self.server.args
            time.sleep(args.latency_ms / 1000)
            if args.status != 200:
                self.respond(args.status, 'application/json', b'{"error":"mock injected status"}')
            elif not req.get('stream'):
                self.respond(200, 'application/json', self.server.json_payload)
            else:
                self.send_response(200)
                self.send_header('Content-Type', 'text/event-stream')
                self.send_header('Transfer-Encoding', 'chunked')
                self.send_header('Connection', 'close')
                self.end_headers()
                self.close_connection = True
                for i, part in enumerate(self.server.sse_parts):
                    if i == args.disconnect_after:
                        return  # Missing HTTP zero chunk: actual transport truncation.
                    self.wfile.write(f'{len(part):x}\r\n'.encode() + part + b'\r\n')
                    self.wfile.flush()
                    if i < args.chunks - 1:
                        time.sleep(args.interval_ms / 1000)
                self.wfile.write(b'0\r\n\r\n')
        except (BrokenPipeError, ConnectionResetError):
            pass  # Expected cancellation by client/gateway.


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--response-bytes', type=int, default=1024, help='JSON content bytes / total SSE content bytes')
    p.add_argument('--chunks', type=int, default=8)
    p.add_argument('--latency-ms', type=float, default=0)
    p.add_argument('--interval-ms', type=float, default=0)
    p.add_argument('--status', type=int, default=200)
    p.add_argument('--disconnect-after', type=int, default=-1)
    args = p.parse_args()
    if args.response_bytes < 0 or args.chunks < 1 or min(args.latency_ms, args.interval_ms) < 0:
        p.error('Sizes/delays must be nonnegative; chunks must be positive')
    with Server(('127.0.0.1', args.port), Handler) as server:
        server.args = args
        server.json_payload = json.dumps({'id': 'mock-fixed', 'object': 'chat.completion', 'model': 'm',
            'choices': [{'message': {'role': 'assistant', 'content': 'x' * args.response_bytes}}],
            'usage': USAGE, 'gateway_test_double': True}, separators=(',', ':')).encode()
        server.sse_parts = []
        for i in range(args.chunks):
            size = args.response_bytes // args.chunks + (i < args.response_bytes % args.chunks)
            payload = {'choices': [{'index': 0, 'delta': {'content': 'x' * size}}], 'gateway_test_double': True}
            server.sse_parts.append(('data: ' + json.dumps(payload, separators=(',', ':')) + '\n\n').encode())
        server.sse_parts += [('data: ' + json.dumps({'choices': [], 'usage': USAGE}) + '\n\n').encode(), b'data: [DONE]\n\n']
        print(json.dumps({'mock': True, 'parameters': vars(args), 'json_wire_body_bytes': len(server.json_payload),
                          'sse_wire_body_bytes': sum(map(len, server.sse_parts))}), flush=True)
        server.serve_forever()


if __name__ == '__main__':
    main()
