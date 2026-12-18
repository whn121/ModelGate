"""Instance stream permits never take the place of shared concurrency leases."""
from concurrent.futures import ThreadPoolExecutor
from http.client import HTTPConnection
from http.server import ThreadingHTTPServer
import json
from pathlib import Path
from tempfile import TemporaryDirectory
from threading import Thread

from integration_faults import Handler
from support import ADMIN, KEY, Processes, call, chat, config, eventually


def main():
    with ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
        thread = Thread(target=server.serve_forever)
        thread.start()
        try:
            with TemporaryDirectory(prefix='mg-stream-admission-') as name, Processes(name) as proc:
                for quota in (3, 1):
                    cfg = config(server.server_port, traffic={'request_timeout_ms': 5500},
                                 logging={'path': str(Path(name) / f'runtime-{quota}.log'), 'level': 'WARN'})
                    cfg['listen'].update(stream_threads=1, stream_queue=4, stream_admission_limit=2,
                                         max_concurrency=quota, queue_timeout_ms=900)
                    cfg['upstreams'][0]['timeout_ms'] = 5500
                    _, port = proc.gate(cfg, f'gate-{quota}')

                    def permits(count):
                        status, _, text = call(port, '/metrics', 'GET', key=ADMIN)
                        return status == 200 and f'modelgate_stream_admission_inflight {count}\n'.encode() in text

                    client = HTTPConnection('127.0.0.1', port, timeout=4)
                    stream = None
                    try:
                        client.request('POST', '/v1/chat/completions',
                                       json.dumps(chat(stream=True, test_case='silent')),
                                       {'Authorization': 'Bearer ' + KEY})
                        stream = client.getresponse()
                        assert stream.status == 200
                        eventually(lambda: permits(1))
                        if quota == 3:
                            with ThreadPoolExecutor(max_workers=1) as pool:
                                waiting = pool.submit(call, port, body=chat(stream=True, test_case='silent'))
                                eventually(lambda: permits(2))
                                status, _, body = call(port, body=chat(stream=True))
                                assert status == 503 and json.loads(body)['error']['code'] == 'STREAM_ADMISSION_LIMIT'
                                assert call(port, body=chat())[0] == 200
                                status, _, body = waiting.result(timeout=3)
                                assert status == 503 and json.loads(body)['error']['code'] == 'QUEUE_TIMEOUT'
                        else:
                            status, _, body = call(port, body=chat(stream=True))
                            assert status == 429 and json.loads(body)['error']['code'] == 'CONCURRENCY_LIMIT'
                        eventually(lambda: permits(1))
                    finally:
                        if stream is not None:
                            stream.close()
                        client.close()
                    eventually(lambda: permits(0))
                    status, _, body = call(port, body=chat(stream=True))
                    assert status == 200 and b'data: [DONE]' in body
                    eventually(lambda: permits(0))
                    denied = ('503 STREAM_ADMISSION_LIMIT, queued request 503 QUEUE_TIMEOUT' if quota == 3
                              else '429 CONCURRENCY_LIMIT')
                    print(f'Evidence: concurrency quota={quota}, rejection={denied}; '
                          f'after release status={status} with [DONE], permits=0', flush=True)
        finally:
            server.shutdown()
            thread.join()


if __name__ == '__main__':
    main()
