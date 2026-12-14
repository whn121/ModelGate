"""Optional real llama.cpp acceptance. Requires an actual local GGUF and server binary."""
import http.client
import json
import os
from pathlib import Path
import tempfile

from support import ADMIN, KEY, Processes, call, chat, config, eventually, port


def main():
    llama = os.environ.get('MODELGATE_LLAMA_SERVER', '')
    model = os.environ.get('MODELGATE_GGUF', '')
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
        _, p = proc.gate(cfg)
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
        def version():
            s, _, data = call(p, '/admin/status', 'GET', key=ADMIN)
            assert s == 200
            return json.loads(data)['version']

        previous = version()
        s, _, data = call(p, '/admin/upstreams/up-a', 'PATCH', {'enabled': False}, ADMIN,
                          {'If-Match': str(previous)})
        assert s == 200, data
        disabled = json.loads(data)['version']
        assert disabled > previous
        for stream in (False, True):
            s, h, data = call(p, body=chat(stream=stream, max_tokens=8), timeout=40)
            assert s == 200 and h['X-ModelGate-Upstream'] == 'up-b', (s, data)
            if stream:
                assert b'data: [DONE]' in data
        s, _, data = call(p, '/admin/config/rollback', 'POST', {'version': previous}, ADMIN,
                          {'If-Match': str(disabled)})
        assert s == 200 and json.loads(data)['version'] > disabled, (s, data)
        restored = set()
        for _ in range(2):
            s, h, data = call(p, body=chat(max_tokens=8), timeout=40)
            assert s == 200 and json.loads(data)['usage']['total_tokens'] > 0, (s, data)
            restored.add(h['X-ModelGate-Upstream'])
        assert restored == {'up-a', 'up-b'}, restored
        print('REAL disable -> JSON/SSE on remaining endpoint -> config rollback restores both: PASS')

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
