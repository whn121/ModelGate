"""Current checkout audit reproducers. Temporary services; no production state."""
import json
import socket
import subprocess
import sys
import tempfile
import threading
import time
from http.server import ThreadingHTTPServer
from pathlib import Path
sys.path.insert(0, '/home/whn/ModelGate/tests')
from support import Processes, call, chat, config, eventually, port, ADMIN
from integration_faults import Handler

server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
threading.Thread(target=server.serve_forever, daemon=True).start()
try:
    with tempfile.TemporaryDirectory(prefix='mg-audit-probe-') as tmp, Processes(tmp) as proc:
        redis_port = port()
        proc.start(['redis-server', '--bind', '127.0.0.1', '--port', redis_port,
                    '--save', '', '--appendonly', 'no', '--dir', tmp], 'redis')
        def cli(*args):
            return subprocess.run(['redis-cli', '-p', str(redis_port), *args],
                                  capture_output=True, text=True).stdout.strip()
        eventually(lambda: cli('PING') == 'PONG')
        cfg = config(server.server_port, redis={'enabled': True, 'port': redis_port,
                     'prefix': 'audit', 'timeout_ms': 1000},
                     traffic={'request_timeout_ms': 50})
        cfg['logging'] = {'path': str(Path(tmp) / 'runtime.log')}
        _, gate_port = proc.gate(cfg)
        assert call(gate_port, body=chat())[0] == 200
        cli('CLIENT', 'PAUSE', '350', 'ALL')
        started = time.monotonic()
        result = call(gate_port, body=chat())
        print(json.dumps({'probe': 'redis_deadline', 'configured_ms': 50,
                          'elapsed_ms': (time.monotonic()-started)*1000,
                          'status': result[0], 'body': result[2].decode()}), flush=True)
        raw = socket.create_connection(('127.0.0.1', gate_port), timeout=2)
        try:
            raw.sendall(b'GET /healthz HTTP/1.1\r\nHost: ')
            started = time.monotonic()
            for _ in range(7):
                time.sleep(10)
                raw.sendall(b'x')
            raw.sendall(b'\r\n\r\n')
            response = raw.recv(1024)
            print(json.dumps({'probe': 'slow_header', 'elapsed_sec': time.monotonic()-started,
                              'response': response.decode()}), flush=True)
        finally:
            raw.close()
finally:
    server.shutdown()
    server.server_close()
