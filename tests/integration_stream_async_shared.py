"""Real Redis + two gateway processes: an instance permit is not tenant fairness."""
from copy import deepcopy
import hashlib
from http.client import HTTPConnection
from http.server import ThreadingHTTPServer
import json
import subprocess
from tempfile import TemporaryDirectory
from threading import Thread

from integration_stream_async import DONE, Upstream, metric
from support import KEY, Processes, abort_http, call, chat, config, eventually, port

OTHER = 'fixture-second-tenant-' + 'c' * 32


def hold(target, key):
    client = HTTPConnection('127.0.0.1', target, timeout=6)
    client.request('POST', '/v1/chat/completions', json.dumps(chat(stream=True, test_case='held')),
                   {'Authorization': 'Bearer ' + key})
    response = client.getresponse()
    assert response.status == 200
    return client, response


def close(pair):
    abort_http(*pair)


def error(response):
    return response[0], json.loads(response[2])['error']['code']


def main():
    with ThreadingHTTPServer(('127.0.0.1', 0), Upstream) as server:
        thread = Thread(target=server.serve_forever)
        thread.start()
        try:
            with TemporaryDirectory(prefix='mg-shared-async-') as name, Processes(name) as proc:
                redis_port = port()
                redis = proc.start(['redis-server', '--bind', '127.0.0.1', '--port', redis_port,
                    '--save', '', '--appendonly', 'no', '--dir', name], 'redis')
                eventually(lambda: subprocess.run(['redis-cli', '-p', str(redis_port), 'PING'],
                    capture_output=True, timeout=1).stdout.strip() == b'PONG')
                cfg = config(server.server_port, redis={'enabled': True, 'port': redis_port,
                    'prefix': 'asyncshared', 'lease_ms': 1800})
                cfg['logging'] = {'path': name + '/gate-a-runtime.log'}
                cfg['listen'].update(stream_async=True, stream_admission_limit=4, max_concurrency=3)
                cfg['agents'][0]['limits'] = {'concurrency': 2}
                cfg['agents'].append({'agent_id': 'agent-b', 'name': 'second fixture', 'enabled': True,
                    'models': ['m'], 'keys': [{'key_id': 'second', 'enabled': True,
                        'digest': hashlib.sha256(OTHER.encode()).hexdigest()}]})
                cfg['upstreams'][0]['timeout_ms'] = 10000
                _, a = proc.gate(cfg, 'gate-a')
                cfg_b = deepcopy(cfg)
                cfg_b['listen']['port'] = port()
                cfg_b['logging']['path'] = name + '/gate-b-runtime.log'
                _, b = proc.gate(cfg_b, 'gate-b')
                clients = []
                try:
                    clients.append(hold(a, KEY))
                    clients.append(hold(b, KEY))
                    assert metric(a, 'stream_async_active') == metric(b, 'stream_async_active') == 1
                    assert error(call(b, body=chat(stream=True))) == (429, 'CONCURRENCY_LIMIT')
                    assert call(a, key=OTHER, body=chat(stream=True, test_case='quick'))[2] == DONE
                    clients.append(hold(b, OTHER))
                    # The explicit per-agent cap kept one lane available in this setup;
                    # the global cap still rejects another tenant when every lane is held.
                    assert error(call(a, key=OTHER, body=chat())) == (429, 'CONCURRENCY_LIMIT')
                    close(clients.pop(0))
                    eventually(lambda: metric(a, 'stream_admission_inflight') == 0)
                    assert call(b, key=OTHER, body=chat())[0] == 200
                    proc.stop(redis)
                    status, _, _ = call(a, key=OTHER, body=chat())
                    assert status in (503, 504), status
                    # In-progress streams cannot outlive the last confirmed Redis lease.
                    eventually(lambda: metric(b, 'stream_async_active') == 0, timeout=4)
                    eventually(lambda: metric(b, 'stream_admission_inflight') == 0, timeout=4)
                    print(f'Evidence: both replicas see shared concurrency limit (429 CONCURRENCY_LIMIT); '
                          f'after Redis stop new request={status}, existing streams and permits drain to 0',
                          flush=True)
                finally:
                    for pair in clients:
                        close(pair)
        finally:
            Upstream.release.set()
            server.shutdown()
            thread.join()


if __name__ == '__main__':
    main()
