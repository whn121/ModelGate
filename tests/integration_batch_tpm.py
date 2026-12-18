"""Reproduce shared TPM starvation with two gateways and a private Redis."""
import argparse
from contextlib import closing
from http.client import HTTPConnection
import json
import subprocess
from tempfile import TemporaryDirectory

from gateway_capacity import CapacityUpstream
from gateway_traffic_experiment import mixed_upstream, post
from integration_tenant_platform import BATCH, configure, gateway
from support import Processes, call, chat, eventually, port


def trial(cap):
    with TemporaryDirectory(prefix='mg-batch-tpm-') as tmp, Processes(tmp) as proc, mixed_upstream(CapacityUpstream) as up:
        redis = port()
        proc.start(['redis-server', '--port', redis, '--bind', '127.0.0.1', '--save', '',
                    '--appendonly', 'no', '--dir', tmp], 'redis')

        def redis_call(*args):
            return subprocess.run(['redis-cli', '--raw', '-p', str(redis), *args], capture_output=True,
                                  text=True, timeout=1).stdout.strip()

        eventually(lambda: redis_call('PING') == 'PONG')
        cfg = configure(up, redis, 'batch-tpm-test', isolated=True)
        cfg['listen'].update(tpm_limit=60, max_concurrency=8, stream_admission_limit=16)
        if cap:
            cfg['traffic']['batch_tpm_limit'] = cap
        ingress, replica = [gateway(proc, cfg, name)[1] for name in ('ingress', 'replica')]
        CapacityUpstream.release.clear()
        try:
            with closing(HTTPConnection('127.0.0.1', ingress, timeout=4)) as conn, post(conn, BATCH,
                    stream=True, test_case='long', modelgate_token_budget=60) as offline:
                error = json.loads(offline.read())['error']['code'] if offline.status != 200 else None
                live = int(redis_call('ZCARD', 'batch-tpm-test:{quota}:global:leases'))
                online, _, body = call(replica, body=chat(modelgate_token_budget=12))
                online_error = json.loads(body)['error']['code'] if online != 200 else None
                result = dict(batch_tpm=cap, batch_status=offline.status, batch_error=error,
                              global_slots_used=live, online_status=online, online_error=online_error)
        finally:
            CapacityUpstream.release.set()
        return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--baseline-only', action='store_true')
    args = parser.parse_args()
    baseline = trial(0)
    print('Evidence (batch TPM cap disabled):', json.dumps(baseline), flush=True)
    assert baseline == dict(batch_tpm=0, batch_status=200, batch_error=None, global_slots_used=1,
                            online_status=429, online_error='TPM_LIMIT')
    if not args.baseline_only:
        protected = trial(30)
        print('Evidence (batch TPM cap enabled):', json.dumps(protected), flush=True)
        assert protected == dict(batch_tpm=30, batch_status=429, batch_error='BATCH_TPM_LIMIT',
                                 global_slots_used=0, online_status=200, online_error=None)


if __name__ == '__main__':
    main()
