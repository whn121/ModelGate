"""Real Redis/MySQL round-two failure tests. Inference is a marked mock."""
from concurrent.futures import ThreadPoolExecutor
import copy
from http.server import ThreadingHTTPServer
import http.client
import json
import socket
import tempfile
import threading
import time
from support import *
from integration_faults import Handler


def main():
    upstream=ThreadingHTTPServer(('127.0.0.1',0),Handler)
    threading.Thread(target=upstream.serve_forever,daemon=True).start()
    try:
        with tempfile.TemporaryDirectory(prefix='mg-r2-') as tmp,Processes(tmp) as proc:
            with services(proc) as db:
                cfg=config(upstream.server_port,redis={'enabled':True,'port':db['redis'],'prefix':'round2','pool_size':4,'lease_ms':1200},mysql=db['mysql_config'],config_sync={'poll_ms':100,'stale_ms':500},audit={'queue':512,'batch':8,'shutdown_ms':1000,'wal':{'enabled':True,'directory':str(Path(tmp)/'wal-a'),'sync_ms':20,'segment_bytes':4096,'max_bytes':1048576}})
                cfg['listen'].update(work_threads=2,work_queue=2,queue_timeout_ms=300,control_threads=2,control_queue=4,control_timeout_ms=150)
                gate,a=proc.gate(cfg,'gate-a')
                db['sql']("CREATE USER 'round2_b'@'localhost' IDENTIFIED BY ''; GRANT SELECT,INSERT,UPDATE,DELETE ON modelgate.* TO 'round2_b'@'localhost';")
                second=copy.deepcopy(cfg);second['listen']['port']=port();second['audit']['wal']['directory']=str(Path(tmp)/'wal-b');second['mysql']['user']='round2_b';second['listen']['health_interval_ms']=60000
                gateb,b=proc.gate(second,'gate-b')
                def status(p=a):return json.loads(call(p,'/admin/status','GET',key=ADMIN)[2])
                def admin(path,method='GET',body=None,p=a):
                    v=status(p)['version'];s,_,data=call(p,'/admin/'+path,method,body,ADMIN,{'If-Match':str(v)})
                    return s,json.loads(data)
                eventually(lambda:status(b)['config_sync']['config_sync_last_success_ms']>0)
                # Auth attack source A cannot lock out valid keys on A or invalid attempts on B.
                for _ in range(121):code=call(a,body=chat(),key='invalid',headers={'X-Forwarded-For':'untrusted-forgery'})[0]
                assert code==429,code
                assert call(a,body=chat())[0]==200
                def from_other_source():
                    c=http.client.HTTPConnection('127.0.0.1',a,source_address=('127.0.0.2',0),timeout=4)
                    c.request('POST','/v1/chat/completions',json.dumps(chat()),{'Authorization':'Bearer invalid','X-Forwarded-For':'untrusted-forgery'})
                    r=c.getresponse();s=r.status;r.read();c.close();return s
                assert from_other_source()==401
                assert call(b,body=chat())[0]==200
                print('Socket-source failure quarantine, forged XFF ignored, valid keys usable on attacked source: PASS',flush=True)
                # Worker saturation: expired queue is answered before either upstream request completes.
                before=Handler.count
                with ThreadPoolExecutor(max_workers=6) as pool:
                    active=[pool.submit(call,a,body=chat(test_case='stall')) for _ in range(2)]
                    eventually(lambda:Handler.count>=before+2)
                    start=time.monotonic();queued=[pool.submit(call,a,body=chat()) for _ in range(2)]
                    def queued_count():
                        for line in call(a,'/metrics','GET',key=ADMIN)[2].decode().splitlines():
                            if line.startswith('modelgate_work_queue_size '):
                                return int(line.split()[1])
                        return -1
                    eventually(lambda:queued_count()==2)
                    assert call(a,'/admin/status','GET',key=ADMIN)[0]==200
                    # A fifth data task is rejected, while the first four are active/queued.
                    overflow=call(a,body=chat());assert overflow[0]==503 and (b'WORK_QUEUE_FULL' in overflow[2] or b'QUEUE_TIMEOUT' in overflow[2]),overflow
                    results=[f.result(timeout=1) for f in queued]
                    assert all(s==503 and b'QUEUE_TIMEOUT' in data for s,_,data in results),results
                    assert time.monotonic()-start<.8
                    assert Handler.count==before+2
                    try:
                        assert all(f.result(timeout=5)[0]==200 for f in active)
                    except Exception:
                        print('ACTIVE_REQUEST_FAILURE_STATUS', json.dumps(status()), flush=True)
                        runtime_log = Path('modelgate.log')
                        if runtime_log.exists():
                            print('ACTIVE_REQUEST_FAILURE_LOG', '\n'.join(runtime_log.read_text().splitlines()[-30:]), flush=True)
                        raise
                print('Saturated data workers: queued tasks expire/close promptly, no upstream calls; control pool stays live: PASS',flush=True)
                # Block MySQL control metadata transaction while data workers remain independent.
                lock=proc.start(['mysql','--no-defaults','-uroot','-S',cfg['mysql']['socket'],'modelgate','-e','START TRANSACTION; SELECT * FROM control_state FOR UPDATE; DO SLEEP(3); ROLLBACK;'],'db-lock')
                time.sleep(.2)
                with ThreadPoolExecutor(max_workers=3) as pool:
                    pending=pool.submit(admin,'models/m','PATCH',{'enabled':True})
                    start=time.monotonic();assert call(a,body=chat())[0]==200;assert time.monotonic()-start<.6
                    proc.stop(lock);s,_=pending.result(timeout=6);assert s in (200,503)
                print('MySQL control-plane lock does not occupy data workers: PASS',flush=True)
                table_lock=proc.start(['mysql','--no-defaults','--unbuffered','-uroot','-S',cfg['mysql']['socket'],'modelgate','-e',"LOCK TABLES request_audits WRITE; SELECT 'LOCKED'; DO SLEEP(3); UNLOCK TABLES;"],'audit-table-lock')
                eventually(lambda:'LOCKED' in (Path(tmp)/'audit-table-lock.log').read_text())
                with ThreadPoolExecutor(max_workers=2) as pool:
                    queries=[pool.submit(call,a,'/admin/audits','GET',None,ADMIN) for _ in range(2)]
                    time.sleep(.08)
                    start=time.monotonic();expired_control=call(a,'/admin/status','GET',key=ADMIN)
                    assert expired_control[0]==503 and b'QUEUE_TIMEOUT' in expired_control[2],expired_control
                    assert time.monotonic()-start<.8
                    assert call(a,body=chat())[0]==200
                    proc.stop(table_lock)
                    assert all(f.result(timeout=6)[0] in (200,503) for f in queries)
                print('All control workers blocked in MySQL: queued control task expires, data request still succeeds: PASS',flush=True)
                # Dynamic token policy is enforced, missing output cap is inserted into provider request.
                eventually(lambda:admin('models/m','PATCH',{'max_completion_tokens':16,'context_tokens':128})[0]==200,8)
                assert call(a,body=chat(max_tokens=17))[0]==400
                assert call(a,body=chat(modelgate_token_budget=129))[0]==400
                assert call(a,body=chat())[0]==200
                assert Handler.last_request['max_completion_tokens']==16
                # Model propagation measured independently from long health checks.
                latencies=[]
                for i in range(8):
                    start=time.monotonic();s,j=admin('models/m','PATCH',{'enabled':False});assert s==200,j
                    v=j['version'];eventually(lambda:status(b)['version']>=v,2);latencies.append((time.monotonic()-start)*1000)
                    assert call(b,body=chat())[0]==404
                    s,j=admin('models/m','PATCH',{'enabled':True});assert s==200;eventually(lambda:status(b)['version']>=j['version'],2)
                assert max(latencies)<1500,latencies
                # Long SSE holds old permissions/config while new requests observe disabled model.
                c=http.client.HTTPConnection('127.0.0.1',b,timeout=6);c.request('POST','/v1/chat/completions',json.dumps(chat(stream=True)),{'Authorization':'Bearer '+KEY});r=c.getresponse();assert r.status==200
                s,j=admin('models/m','PATCH',{'enabled':False});assert s==200;eventually(lambda:status(b)['version']>=j['version']);assert call(b,body=chat())[0]==404;assert b'[DONE]' in r.read();c.close();r.close()
                s,j=admin('models/m','PATCH',{'enabled':True});assert s==200;eventually(lambda:status(b)['version']>=j['version'])
                s,j=admin('agents/agent-a/keys/initial','PATCH',{'enabled':False});assert s==200;eventually(lambda:status(b)['version']>=j['version']);assert call(b,body=chat())[0]==401
                assert admin('agents/agent-a/keys/initial','PATCH',{'enabled':True})[0]==200
                print('CONFIG_PROPAGATION_MS '+json.dumps({'count':len(latencies),'values':latencies,'max':max(latencies)}),flush=True)
                # Only B loses database access; A remains able to publish a newer authoritative version.
                eventually(lambda:status(b)['version']==status(a)['version'])
                old_version=status(b)['version']
                db['sql']("ALTER USER 'round2_b'@'localhost' ACCOUNT LOCK;")
                ids=db['sql']("SELECT ID FROM information_schema.PROCESSLIST WHERE USER='round2_b'")
                for connection in ids.splitlines():
                    try:db['sql']('KILL '+connection)
                    except OSError:pass
                eventually(lambda:status(b)['config_sync']['config_sync_stale'],3)
                s,j=admin('models/m','PATCH',{'enabled':False});assert s==200,j
                time.sleep(.3);assert status(b)['version']==old_version
                assert call(b,body=chat())[0]==200
                db['sql']("ALTER USER 'round2_b'@'localhost' ACCOUNT UNLOCK;")
                eventually(lambda:status(b)['version']>=j['version'],4)
                assert call(b,body=chat())[0]==404
                assert not status(b)['config_sync']['config_sync_stale']
                s,j=admin('models/m','PATCH',{'enabled':True});assert s==200;eventually(lambda:status(b)['version']>=j['version'])
                print('B-only MySQL account outage: stale old snapshot survives; A publishes; B unlock reconnects/converges: PASS',flush=True)
                # MySQL outage with WAL durable confirmation, SIGKILL before database commit, replay.
                proc.stop(db['mysql'])
                eventually(lambda:status(b)['config_sync']['config_sync_stale'],3)
                previous=status()['persistence']['wal_durable_sequence']
                s,h,_=call(a,body=chat());assert s==200
                rid=h['X-Request-Id']
                eventually(lambda:status()['persistence']['wal_durable_sequence']>previous)
                assert status()['persistence']['wal_pending_records']>0
                durable=status()['persistence']['wal_durable_sequence']
                proc.stop(gate,kill=True)
                db['mysql']=proc.start(db['mysql_args'],'mysql-restored');eventually(lambda:db['sql']('SELECT 1')=='1',30)
                # Startup reads durable segments, replays them using request_id idempotency.
                gate,a=proc.gate(cfg,'gate-a-recovered')
                eventually(lambda:db['sql']("USE modelgate; SELECT COUNT(*) FROM request_audits WHERE request_id='"+rid+"'")=='1')
                eventually(lambda:status()['persistence']['wal_pending_records']==0)
                eventually(lambda:not status(b)['config_sync']['config_sync_stale'])
                assert status()['persistence']['wal_recovered_total']>0
                assert status()['persistence']['wal_checkpoint_sequence']>=durable
                assert db['sql']("USE modelgate; SELECT COUNT(*) FROM usage_records WHERE request_id='"+rid+"'")=='1'
                proc.stop(gate);gate,a=proc.gate(cfg,'gate-a-twice')
                assert db['sql']("USE modelgate; SELECT COUNT(*) FROM request_audits WHERE request_id='"+rid+"'")=='1'
                print('REAL WAL: confirmed fdatasync -> MySQL down -> SIGKILL -> scan/replay -> one audit and usage row -> restart idempotency: PASS',flush=True)
                s,j=admin('models/m','PATCH',{'enabled':False});assert s==200;eventually(lambda:status(b)['version']>=j['version']);assert call(b,body=chat())[0]==404
                assert admin('models/m','PATCH',{'enabled':True})[0]==200
                print('MySQL recovery: stale flag clears and second instance converges to later config: PASS',flush=True)
                # Real Redis pool behavior and renew/release race are exercised in a direct C++ test.
                env=os.environ.copy();env['MODELGATE_TEST_REDIS_PORT']=str(db['redis'])
                subprocess.run([BIN.parent/'test_redis_pool'],env=env,check=True,timeout=30)
                print('Real Redis pool exhaustion, renewal/release contention and old leases: PASS',flush=True)
                import secrets
                checkpoint_id=secrets.token_hex(24);checkpoint_dir=Path(tmp)/'checkpoint-crash'
                args=[BIN.parent/'test_wal_commit_crash',cfg['mysql']['socket'],checkpoint_dir,checkpoint_id]
                crashed=subprocess.run([*map(str,args),'crash'],timeout=15)
                assert crashed.returncode==88,crashed.returncode
                assert db['sql']("USE modelgate; SELECT COUNT(*) FROM request_audits WHERE request_id='"+checkpoint_id+"'")=='1'
                assert list(checkpoint_dir.glob('segment-*.wal'))
                subprocess.run([*map(str,args),'recover'],check=True,timeout=15)
                assert db['sql']("USE modelgate; SELECT COUNT(*) FROM request_audits WHERE request_id='"+checkpoint_id+"'")=='1'
                assert db['sql']("USE modelgate; SELECT COUNT(*) FROM usage_records WHERE request_id='"+checkpoint_id+"'")=='1'
                assert not list(checkpoint_dir.glob('segment-*.wal'))
                print('REAL COMMIT-before-checkpoint crash: exit at rename boundary, replay duplicate, one audit/usage row, segment reclaimed: PASS',flush=True)
    finally:upstream.shutdown();upstream.server_close()

if __name__=='__main__':main()
