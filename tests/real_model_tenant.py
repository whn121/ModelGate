"""Optional llama.cpp -> gateway -> MySQL acceptance; not a throughput test."""
import json
import os
from pathlib import Path
from tempfile import TemporaryDirectory

from integration_tenant_platform import BATCH, configure, gateway, summary
from support import KEY, Processes, call, chat, eventually, port, services


def sse_usage(data):
    assert any(line.rstrip() == b'data: [DONE]' for line in data.splitlines())
    events = [json.loads(line[6:]) for line in data.splitlines()
              if line.startswith(b'data: ') and line.rstrip() != b'data: [DONE]']
    assert any(event.get('choices') for event in events)
    usages = [event['usage'] for event in events if event.get('usage') is not None]
    assert len(usages) == 1, usages
    return usages[0]


def main():
    llama = Path(os.environ.get('MODELGATE_LLAMA_SERVER', ''))
    model = Path(os.environ.get('MODELGATE_GGUF', ''))
    if not llama.is_file() or not model.is_file():
        raise SystemExit('Set MODELGATE_LLAMA_SERVER and MODELGATE_GGUF to local files')
    with TemporaryDirectory(prefix='mg-real-tenant-') as tmp, Processes(tmp) as proc:
        with services(proc) as svc:
            up = port()
            proc.start([llama, '-m', model, '--alias', 'm', '--host', '127.0.0.1', '--port', up,
                        '-c', '2048', '-t', '2', '--parallel', '1', '-ngl', '0'], 'llama')
            try:
                eventually(lambda: call(up, '/v1/models', 'GET')[0] == 200, timeout=90)
            except Exception:
                print((proc.directory / 'llama.log').read_text()[-6000:], flush=True)
                raise
            cfg = configure(up, svc['redis'], 'real-tenant', isolated=True)
            cfg['mysql'] = svc['mysql_config']
            cfg['audit'] = {'usage_ledger': True}
            cfg['traffic']['request_timeout_ms'] = 60000
            cfg['upstreams'][0]['timeout_ms'] = 58000
            _, target = gateway(proc, cfg, 'real-tenant')
            total = 0
            samples = []
            for role, key in (('online', KEY), ('batch', BATCH)):
                for stream in (False, True):
                    status, headers, data = call(target, key=key, timeout=60,
                                                 body=chat(stream=stream, max_tokens=16,
                                                           modelgate_token_budget=128, temperature=0))
                    assert status == 200, (status, data)
                    if stream:
                        usage = sse_usage(data)
                    else:
                        response = json.loads(data)
                        assert response['choices']
                        usage = response['usage']
                    expected = usage['total_tokens']
                    assert expected == usage['prompt_tokens'] + usage['completion_tokens'] and expected > 0
                    rid = headers['X-Request-Id']
                    query = ("USE modelgate; SELECT traffic_class,meter_state,reserved_tokens,total_tokens "
                             f"FROM usage_attempts WHERE request_id='{rid}'")
                    eventually(lambda: svc['sql'](query) == f'{role}\tconfirmed\t128\t{expected}')
                    samples.append({'class': role, 'stream': stream, 'reserved': 128, 'tokens': expected})
                    total += expected
            snap = summary(target)
            assert snap['by_state']['confirmed']['attempts'] == len(samples)
            assert int(snap['confirmed_total_tokens']) == total
            print(json.dumps({'model_file': model.name, 'samples': samples, 'ledger_tokens': total}, sort_keys=True),
                  flush=True)


if __name__ == '__main__':
    main()
