"""Final regression: real Redis/MySQL, marked mock inference, socket-visible behavior."""
from http.server import ThreadingHTTPServer
import copy
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import threading
import time
from support import *
from integration_faults import Handler as BaseHandler


class Handler(BaseHandler):
    def do_POST(self):
        if self.path == '/date/chat/completions':
            self.rfile.read(int(self.headers['Content-Length']))
            self.send_response(429)
            self.send_header('Retry-After', 'Wed, 01 Jan 2031 00:00:00 GMT')
            self.send_header('Content-Length', '0')
            self.end_headers()
            return
        super().do_POST()


def main():
    upstream = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    threading.Thread(target=upstream.serve_forever, daemon=True).start()
    try:
        with tempfile.TemporaryDirectory(prefix='mg-final-') as tmp, Processes(tmp) as proc:
            with services(proc) as db:
                env = os.environ.copy()
                env['MODELGATE_TEST_REDIS_PORT'] = str(db['redis'])
                subprocess.run([BIN.parent/'test_quota_redis'], env=env, check=True, timeout=15)
                cfg = config(upstream.server_port, redis={'enabled': True, 'port': db['redis'],
                             'prefix': 'finalwire', 'timeout_ms': 1000}, mysql=db['mysql_config'],
                             traffic={'request_timeout_ms': 120, 'receive_timeout_ms': 250})
                cfg['logging'] = {'path': str(Path(tmp)/'runtime.log')}
                gate, p = proc.gate(cfg)

                def admin(path, method='GET', body=None):
                    version = json.loads(call(p, '/admin/status', 'GET', key=ADMIN)[2])['version']
                    s, h, b = call(p, '/admin/'+path, method, body, ADMIN, {'If-Match':str(version)})
                    return s, json.loads(b)

                assert call(p, body=chat())[0] == 200
                subprocess.run(['redis-cli', '-p', str(db['redis']), 'CLIENT', 'PAUSE', '400', 'ALL'],
                               check=True, capture_output=True)
                before = Handler.count
                start = time.monotonic()
                status, _, _ = call(p, body=chat())
                elapsed = time.monotonic()-start
                assert status == 504 and .08 <= elapsed < .3, (status, elapsed)
                assert Handler.count == before
                print('Redis paused: request deadline=120ms elapsed_ms=%.3f status=%d, zero upstream calls: PASS' % (elapsed*1000,status),flush=True)
                time.sleep(.5)
                assert call(p, body=chat())[0] == 200
                proc.stop(gate)
                cfg['traffic']['request_timeout_ms']=5000
                gate,p=proc.gate(cfg,'main-final')

                for name, prefix in [('silent', b''), ('header', b'GET /healthz HTTP/1.1\r\nHost: '),
                                     ('body', b'POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\nContent-Length: 99\r\n\r\n{')]:
                    with socket.create_connection(('127.0.0.1', p), timeout=2) as raw:
                        raw.settimeout(.02)
                        if prefix: raw.sendall(prefix)
                        start=time.monotonic();closed=False
                        while time.monotonic()-start<.8:
                            try:
                                if name!='silent':raw.sendall(b'x')
                                if raw.recv(64)==b'':closed=True;break
                            except socket.timeout:pass
                            except (BrokenPipeError,ConnectionResetError):closed=True;break
                            time.sleep(.03)
                        assert closed,(name,time.monotonic()-start)
                        print('Absolute receive timeout %s elapsed_ms=%.3f: PASS'%(name,(time.monotonic()-start)*1000),flush=True)
                # Valid fragmented request remains accepted.
                with socket.create_connection(('127.0.0.1',p),timeout=2) as raw:
                    raw.sendall(b'GET /healthz HTTP/1.1\r\n');time.sleep(.03)
                    raw.sendall(b'Host: x\r\n\r\n');assert raw.recv(512).startswith(b'HTTP/1.1 200')

                # A reply accepted into the I/O queue cannot keep a slow reader forever.
                longcfg=copy.deepcopy(cfg);longcfg['listen']['port']=port()
                longcfg['traffic'].update(request_timeout_ms=300,slow_client_timeout_ms=5000,send_high_bytes=32768)
                longgate, slowp=proc.gate(longcfg,'slow-gate')
                raw=socket.create_connection(('127.0.0.1',slowp),timeout=2)
                raw.setsockopt(socket.SOL_SOCKET,socket.SO_RCVBUF,1024)
                body=json.dumps(chat(stream=True,test_case='flood')).encode()
                raw.sendall(b'POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer '+KEY.encode()+b'\r\nContent-Length: '+str(len(body)).encode()+b'\r\n\r\n'+body)
                assert raw.recv(512).startswith(b'HTTP/1.1 200')
                start=time.monotonic()
                eventually(lambda:json.loads(call(slowp,'/admin/status','GET',key=ADMIN)[2])['active_requests']==0,1.2)
                assert time.monotonic()-start<1.2
                raw.close();proc.stop(longgate)
                print('SSE flood slow reader: 300ms request deadline overrides 5000ms per-write wait: PASS',flush=True)

                # Retry-After HTTP-date prevents transparent POST switching; only one header exists.
                retrycfg=copy.deepcopy(cfg);retrycfg['listen']['port']=port()
                retrycfg['traffic'].update(retry_http_errors=True,request_timeout_ms=2000)
                retrycfg['upstreams'][0]['base_url']=f'http://127.0.0.1:{upstream.server_port}/date'
                retrycfg['upstreams'].append({**cfg['upstreams'][0],'name':'fallback'})
                # MySQL snapshot is authoritative: update it through the management API.
                assert admin('config','PUT',{'upstreams':retrycfg['upstreams']})[0]==200
                retrygate,rp=proc.gate(retrycfg,'retry-gate')
                c=http.client.HTTPConnection('127.0.0.1',rp,timeout=3)
                c.request('POST','/v1/chat/completions',json.dumps(chat()),{'Authorization':'Bearer '+KEY})
                r=c.getresponse();headers=r.getheaders();r.read();c.close()
                assert r.status==429
                values=[v for k,v in headers if k.lower()=='retry-after']
                assert values==['Wed, 01 Jan 2031 00:00:00 GMT'],values
                proc.stop(retrygate)
                assert admin('config','PUT',{'upstreams':cfg['upstreams']})[0]==200
                print('HTTP-date Retry-After: one header, no unsafe fallback retry: PASS',flush=True)

                # Accumulated small writes must be rejected before the stored snapshot becomes unreadable.
                accepted=0
                for i in range(5):
                    before=admin('status')[1]['version']
                    status,result=admin('models','POST',{'name':f'large{i}','padding':'x'*700000})
                    if status==400:
                        assert admin('status')[1]['version']==before
                        break
                    assert status==201,(status,result)
                    accepted+=1
                assert accepted==2,accepted
                db_version=int(db['sql']('USE modelgate; SELECT version FROM control_state WHERE id=1'))
                assert db_version==admin('status')[1]['version']
                assert int(db['sql']('USE modelgate; SELECT LENGTH(configuration) FROM control_state WHERE id=1'))<2*1024*1024
                proc.stop(gate)
                gate,p=proc.gate(cfg,'reloaded')
                assert admin('status')[1]['version']==db_version
                assert call(p,body=chat())[0]==200
                # Rollback creates a new version with the original models in both snapshots.
                assert admin('config/rollback','POST',{'version':1})[0]==200
                assert db['sql']("USE modelgate; SELECT c.version,h.configuration=c.configuration,"
                                 "c.configuration->'$.models'=v.configuration->'$.models' "
                                 "FROM control_state c JOIN config_history h ON h.version=c.version "
                                 "JOIN config_history v ON v.version=1 WHERE c.id=1")==f'{db_version+1}\t1\t1'
                status,h,_=call(p,body=chat());assert status==200
                rid=h['X-Request-Id']
                eventually(lambda:rid in (Path(tmp)/'runtime.log').read_text())
                text=(Path(tmp)/'runtime.log').read_text()
                assert text.count('"request_id":"'+rid+'"')==1
                assert KEY not in text and ADMIN not in text and 'Bearer ' not in text
                metrics=call(p,'/metrics','GET',key=ADMIN)[2].decode()
                assert 'modelgate_usage_tokens_total ' in metrics
                assert 'modelgate_requests_with_usage_total ' in metrics
                eventually(lambda:db['sql']("USE modelgate; SELECT COUNT(*) FROM request_audits WHERE request_id='"+rid+"'")=='1')
                print('2MiB accumulated config cap: rejected version unchanged; restart+rollback snapshots; request_id log/audit linkage: PASS',flush=True)

                # Real Redis TIME crossing the natural-minute boundary, default RPM capacity=1.
                assert admin('config','PUT',{'rpm_limit':100})[0]==200
                while True:
                    rawtime=subprocess.check_output(['redis-cli','-p',str(db['redis']),'--raw','TIME']).splitlines()
                    ms=int(rawtime[0])*1000+int(rawtime[1])//1000
                    left=60000-ms%60000
                    if left<100:break
                    time.sleep(min((left-70)/1000,.5))
                statuses=[call(p,body=chat())[0] for _ in range(10)]
                time.sleep(.2)
                statuses += [call(p,body=chat())[0] for _ in range(10)]
                assert statuses.count(200)==1 and statuses.count(429)==19,statuses
                print('REAL Redis TIME minute boundary: 20 requests / 200ms pause, admitted=1 rejected=19 with RPM=100 burst=1: PASS',flush=True)
    finally:
        upstream.shutdown();upstream.server_close()


if __name__=='__main__':main()
