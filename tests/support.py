"""Local process fixtures. These use real network services, never production data."""
import contextlib
import hashlib
import http.client
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
LOCAL_BIN = ROOT / 'build/local-main-release/modelgate'
BIN = Path(os.environ.get('MODELGATE_BIN', LOCAL_BIN if LOCAL_BIN.is_file() else ROOT / 'build/modelgate'))
ADMIN = 'test-only-admin-' + 'a' * 32
KEY = 'test-only-agent-' + 'b' * 32


def port():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def eventually(fn, timeout=8):
    end = time.monotonic() + timeout
    last = None
    while time.monotonic() < end:
        try:
            value = fn()
            if value:
                return value
        except (OSError, http.client.HTTPException, json.JSONDecodeError) as exc:
            last = exc
        time.sleep(.03)
    raise AssertionError(f'condition did not become true: {last}')


def call(p, path='/v1/chat/completions', method='POST', body=None, key=KEY, headers=None, timeout=8):
    c = http.client.HTTPConnection('127.0.0.1', p, timeout=timeout)
    h = {'Authorization': 'Bearer ' + key, 'Content-Type': 'application/json'}
    h.update(headers or {})
    payload = json.dumps(body) if body is not None else None
    c.request(method, path, body=payload, headers=h)
    r = c.getresponse()
    data = r.read()
    result = r.status, dict(r.getheaders()), data
    c.close()
    return result


def reset_on_close(sock):
    """Send a TCP reset when the last client-side socket reference closes."""
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))


def abort_http(client, response=None):
    reset_on_close(client.sock)
    if response is not None:
        response.close()
    client.close()


def chat(**extra):
    return {'model': 'm', 'messages': [{'role': 'user', 'content': 'hello'}], **extra}


def config(up, **extra):
    c = {'listen': {'host': '127.0.0.1', 'port': port(), 'io_threads': 2, 'work_threads': 4,
                    'stream_threads': 2, 'health_interval_ms': 200},
         'auth': {'enabled': True},
         'agents': [{'agent_id': 'agent-a', 'name': 'test', 'enabled': True, 'models': ['m'],
                     'keys': [{'key_id': 'initial', 'digest': hashlib.sha256(KEY.encode()).hexdigest(),
                               'enabled': True, 'expires_at': 0}]}],
         'models': [{'name': 'm', 'enabled': True}],
         'upstreams': [{'name': 'up-a', 'model': 'm', 'base_url': f'http://127.0.0.1:{up}/v1',
                        'timeout_ms': 4000}]}
    c.update(extra)
    if os.environ.get('MODELGATE_TEST_ASYNC') == '1':
        c['listen'].update(stream_async=True, stream_admission_limit=16)
    return c


class Processes:
    def __init__(self, directory, binary=BIN):
        self.binary = binary
        self.directory = Path(directory)
        self.processes = []
        self.files = []

    def start(self, args, name, env=None):
        log = open(self.directory / (name + '.log'), 'ab')
        self.files.append(log)
        p = subprocess.Popen([str(a) for a in args], stdout=log, stderr=subprocess.STDOUT, env=env)
        self.processes.append(p)
        return p

    def gate(self, cfg, name='gate'):
        path = self.directory / (name + '.json')
        path.write_text(json.dumps(cfg))
        env = os.environ.copy()
        env['MODELGATE_ADMIN_KEY'] = ADMIN
        p = self.start([self.binary, '--config=' + str(path)], name, env)
        addr = cfg['listen']['port']
        startup=time.monotonic()
        try:
            eventually(lambda: call(addr, '/healthz', 'GET')[0] == 200, timeout=8)
            if time.monotonic()-startup>8:print('Gateway startup_sec',name,time.monotonic()-startup,flush=True)
        except Exception:
            print('Failed gateway',name,'exit_code',p.poll(),flush=True)
            if p.poll() is None:
                for task in Path('/proc/%d/task'%p.pid).iterdir():
                    try: print('thread',task.name,'wait', (task/'wchan').read_text(),flush=True)
                    except OSError: pass
            print((self.directory / (name + '.log')).read_text(),flush=True)
            raise
        assert p.poll() is None
        return p, addr

    def stop(self, p, kill=False):
        if p.poll() is None:
            (p.kill if kill else p.terminate)()
            p.wait(timeout=12)

    def close(self):
        for p in reversed(self.processes):
            if p.poll() is None:
                try:
                    self.stop(p)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()
        for f in self.files:
            f.close()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()


@contextlib.contextmanager
def services(proc):
    """Dedicated Redis and MySQL data directories; no system service or credentials used."""
    root = proc.directory
    rp = port()
    redis = proc.start(['redis-server', '--port', rp, '--bind', '127.0.0.1', '--save', '',
                        '--appendonly', 'no', '--dir', root], 'redis')
    eventually(lambda: subprocess.run(['redis-cli', '-p', str(rp), 'PING'], capture_output=True).stdout.strip() == b'PONG')
    data = root / 'mysql-data'
    data.mkdir()
    sock = root / 'mysql.sock'
    init = subprocess.run(['mysqld', '--no-defaults', '--initialize-insecure', '--datadir=' + str(data)],
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
    if init.returncode:
        raise AssertionError(init.stdout.decode())
    mysql_args = ['mysqld', '--no-defaults', '--datadir=' + str(data), '--socket=' + str(sock),
                  '--skip-networking', '--mysqlx=OFF', '--pid-file=' + str(root / 'mysql.pid'),
                  '--log-error=' + str(root / 'mysql-error.log'), '--innodb-buffer-pool-size=32M']
    mysql = proc.start(mysql_args, 'mysql')
    def sql(text):
        r = subprocess.run(['mysql', '--no-defaults', '-uroot', '-S', str(sock), '-N', '-B'], input=text,
                           text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=8)
        if r.returncode:
            raise OSError(r.stderr)
        return r.stdout.strip()
    eventually(lambda: sql('SELECT 1') == '1', timeout=30)
    sql('CREATE DATABASE modelgate; USE modelgate;\n' + '\n'.join(p.read_text() for p in sorted((ROOT / 'migrations').glob('*.sql'))))
    yield {'redis': rp, 'mysql': mysql, 'mysql_args': mysql_args, 'redis_process': redis, 'sql': sql,
           'mysql_config': {'enabled': True, 'host': 'localhost', 'user': 'root', 'socket': str(sock),
                            'database': 'modelgate', 'timeout_seconds': 1}}
