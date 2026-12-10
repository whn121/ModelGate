"""Optional real llama.cpp acceptance. Requires an actual local GGUF and server binary."""
import copy
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
import http.client
from support import *


def main():
    llama = os.environ.get('MODELGATE_LLAMA_SERVER', '/home/whn/src/llama.cpp/build/bin/llama-server')
    model = os.environ.get('MODELGATE_GGUF', '/home/whn/models/qwen2.5-0.5b-instruct-q4_k_m.gguf')
    if not Path(llama).is_file() or not Path(model).is_file():
        raise SystemExit('Real model NOT RUN: set MODELGATE_LLAMA_SERVER and MODELGATE_GGUF')
    with tempfile.TemporaryDirectory(prefix='mg-real-') as tmp, Processes(tmp) as proc:
        ports = [port(), port()]
        servers = []
        for i, p in enumerate(ports):
            servers.append(proc.start([llama, '-m', model, '--alias', 'm', '--host', '127.0.0.1', '--port', p,
                                       '-c', '2048', '-t', '2', '--parallel', '1'], 'llama' + str(i)))
        for p in ports:
            eventually(lambda: call(p, '/v1/models', 'GET')[0] == 200, 90)
        cfg = config(ports[0])
        cfg['upstreams'].append({'name': 'up-b', 'model': 'm', 'base_url': f'http://127.0.0.1:{ports[1]}/v1',
                                 'timeout_ms': 30000})
        cfg['upstreams'][0]['timeout_ms'] = 30000
        cfg['traffic'] = {'request_timeout_ms': 30000}
        gate, p = proc.gate(cfg)
        s, _, b = call(p, '/v1/models', 'GET')
        assert s == 200 and json.loads(b)['data'][0]['id'] == 'm'
        print('REAL llama.cpp models through authenticated gateway: PASS')
        for i in range(3):
            s, h, b = call(p, body=chat(max_tokens=16), timeout=40)
            j = json.loads(b)
            assert s == 200 and j['choices'][0]['message']['content'] and j['usage']['total_tokens'] > 0, (s, j)
            print('REAL non-stream iteration=%d status=%d upstream=%s usage=%s' % (i, s, h['X-ModelGate-Upstream'], j['usage']))
        s, h, b = call(p, body=chat(stream=True, max_tokens=32), timeout=40)
        assert s == 200 and b'delta' in b and b'data: [DONE]' in b and b'usage' in b
        print('REAL SSE delta + final usage + DONE: PASS')
        proc.stop(servers[0])
        eventually(lambda: not json.loads(call(p, '/admin/status', 'GET', key=ADMIN)[2])['upstreams'][0]['healthy'])
        s, h, b = call(p, body=chat(max_tokens=8), timeout=40)
        assert s == 200 and h['X-ModelGate-Upstream'] == 'up-b'
        print('REAL upstream process failure -> second model process: PASS')
        c = http.client.HTTPConnection('127.0.0.1', p, timeout=40)
        c.request('POST', '/v1/chat/completions', json.dumps(chat(stream=True, max_tokens=256)), {'Authorization': 'Bearer ' + KEY})
        r = c.getresponse();assert r.status == 200;r.read(64);c.close();r.close()
        eventually(lambda: json.loads(call(p, '/admin/status', 'GET', key=ADMIN)[2])['active_requests'] == 0, 4)
        print('REAL client disconnect releases active request: PASS')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
