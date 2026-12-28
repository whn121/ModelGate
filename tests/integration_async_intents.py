"""Disposable DB, real receipts, explicit checks on both sides of the intent barrier."""
from concurrent.futures import ThreadPoolExecutor
from http.client import HTTPConnection, HTTPException
from http.server import ThreadingHTTPServer
import json
import os
import subprocess
from tempfile import TemporaryDirectory
import time
from unittest.mock import patch

from integration_idempotency import Witness, serve
from integration_tenant_platform import four_slot_config, gateway
from support import ADMIN, BIN, KEY, Processes, abort_http, call, chat, eventually, services


def run(proc, db, up):
    def sql(query):
        return db['sql']('USE modelgate; ' + query)

    def redis(*args):
        return subprocess.check_output(['redis-cli', '--raw', '-p', str(db['redis']), *args], text=True).strip()

    cfg = four_slot_config(up, db, 'async-test')
    cfg['listen'].update(work_threads=4, stream_threads=4, stream_admission_limit=64,
                         max_concurrency=128, queue_timeout_ms=2000, rpm_limit=600, tpm_limit=6000)
    cfg['traffic']['rpm_burst'] = 600
    cfg['audit'].update(async_intents=True, wal=dict(enabled=True, sync_ms=50, directory=str(proc.directory/'wal')))
    bucket = 'async-test:{quota}:global:bucket'
    redis('HSET', bucket, 'at', str(int(time.time()*1000)+120000), 'rl', '600', 'tl', '6000',
          'r', str(600*60000), 't', str(6000*60000))

    def start(name, mode='', queue=2000):
        proc.binary = BIN.with_name('test_intent_receipt') if mode else BIN
        cfg['listen']['queue_timeout_ms'] = queue
        with patch.dict(os.environ, TEST_INTENT_RECEIPT=mode):
            return gateway(proc, cfg, name)

    def stop(g):
        proc.stop(g)
        assert g.returncode == 0, g.returncode

    def balances(n, tokens):
        used = [a-int(b)//60000 for a,b in zip([600,6000], redis('HMGET',bucket,'r','t').splitlines())]
        print('charged', used, flush=True)
        assert used == [n,tokens], used

    def metric(name):
        return int(next(x.split()[1] for x in call(p,'/metrics','GET',key=ADMIN)[2].decode().splitlines()
                        if x.startswith('modelgate_'+name+' ')))

    def post(label, cost=8, stream=False, headers=None):
        return call(p,body=chat(test_case=label,stream=stream,modelgate_token_budget=cost,max_tokens=5),headers=headers)

    def seen(label):
        return [v[1] for v in Witness.receipts if v[0]==label]

    def row(rid):
        return sql(f"SELECT meter_state,total_tokens FROM usage_attempts WHERE request_id='{rid}'")

    def check(label, res, status, state):
        assert res[0]==status, res
        rid=res[1]['X-Request-Id']
        eventually(lambda:row(rid)==state)
        assert len(seen(label))==int(status==200), Witness.receipts
        print(label,rid,status,repr(row(rid)),seen(label),flush=True)
        return rid

    def drained():
        eventually(lambda: all(metric(k)==0 for k in ('async_intent_active','active_leases','active_requests',
                   'stream_admission_inflight','usage_intent_pool_in_use','audit_queue_size','audit_inflight',
                   'wal_pending_records')))

    def pending():
        return set(sql("SELECT request_id FROM usage_attempts WHERE meter_state='pending'").split())

    def drop(c):
        try:
            c.result()
        except (HTTPException,OSError):
            return
        raise AssertionError('client did not observe shutdown')

    sql("\nDELIMITER //\nCREATE TRIGGER isolate_duplicate BEFORE INSERT ON usage_attempts FOR EACH ROW "
        "BEGIN IF NEW.reserved_tokens=9 THEN SIGNAL SQLSTATE '23000' SET MYSQL_ERRNO=1062; END IF; END//\nDELIMITER ;\n")
    gate,p=start('mixed','hold')
    with ThreadPoolExecutor(12) as pool:
        leader=pool.submit(post,'leader')
        eventually(lambda:len(pending())==1)
        requests=[pool.submit(post,'member'+str(i),9 if i==3 else 8,bool(i%2)) for i in range(8)]
        eventually(lambda:metric('async_intent_active')==9)
        assert metric('pool_active{pool="work"}')==0 and not Witness.receipts
        assert call(p,'/v1/models','GET')[0]==200
        check('leader',leader.result(),200,'confirmed\t3')
        for i,f in enumerate(requests):
            r=f.result()
            check('member'+str(i),r,503 if i==3 else 200,'' if i==3 else 'confirmed\t3')
            if i%2 and i!=3:
                assert b'[DONE]' in r[2]
    drained();balances(9,24);stop(gate)
    log=(proc.directory/'mixed.log').read_text();print(log)
    assert 'intent rows 8 error 1062' in log
    sql('DROP TRIGGER isolate_duplicate')

    gate,p=start('lost','lost')
    lost=check('lost',post('lost'),503,'pending\tNULL')
    check('next',post('next'),200,'confirmed\t3')
    drained();balances(11,27);stop(gate)
    gate,p=start('late','hold',200)
    check('late',post('late'),503,'not_sent\tNULL')
    drained();balances(12,27);stop(gate)
    gate,p=start('cancel','hold')
    client=HTTPConnection('127.0.0.1',p,timeout=4)
    client.request('POST','/v1/chat/completions',json.dumps(chat(test_case='cancel',stream=True,modelgate_token_budget=8)),
                   {'Authorization':'Bearer '+KEY,'Content-Type':'application/json'})
    cancelled=eventually(lambda:pending()-{lost}).pop();abort_http(client)
    eventually(lambda:row(cancelled)=='not_sent\tNULL');drained();balances(13,27);stop(gate)
    assert not seen('cancel');print('cancel',cancelled,row(cancelled))

    with ThreadPoolExecutor(2) as pool:
        gate,p=start('shutdown','hold')
        f=pool.submit(post,'stop');stopped=eventually(lambda:pending()-{lost}).pop()
        stop(gate);drop(f);assert not seen('stop') and row(stopped)=='not_sent\tNULL'
        print('stop',stopped,row(stopped));balances(14,27)
        gate,p=start('crash','hold')
        f=pool.submit(post,'crash-before');crashed=eventually(lambda:pending()-{lost}).pop()
        proc.stop(gate,kill=True);drop(f);assert not seen('crash-before')
    gate,p=start('restart')
    assert pending()=={lost,crashed};print('restart pending',sorted(pending()));balances(15,35)
    header={'Idempotency-Key':'same'}
    rid=check('keyed',post('keyed',headers=header),200,'confirmed\t3')
    drained();stop(gate);gate,p=start('dedupe')
    result=post('keyed',headers=header)
    assert result[0]==409 and result[1]['X-Request-Id']==rid and seen('keyed')==[rid],result
    headers={'X-ModelGate-Version':'1','X-ModelGate-Task-Id':'task','X-ModelGate-Attempt-Id':'attempt',
             'X-ModelGate-Deadline-Ms':str(int(time.time()*1000)+5000),'X-ModelGate-Retries':'0'}
    rid=check('task',post('task',headers=headers),200,'confirmed\t3')
    assert seen('task')==[rid] and metric('async_intent_submitted_total')==0
    check('normal',post('normal'),200,'confirmed\t3');drained();balances(18,44)
    assert pending()=={lost,crashed}
    print('final receipts',Witness.receipts,'ledger',sql('SELECT request_id,meter_state,total_tokens FROM usage_attempts'))
    stop(gate)


with TemporaryDirectory() as directory, Processes(directory) as proc, services(proc) as db, \
        serve(ThreadingHTTPServer(('127.0.0.1',0),Witness)) as upstream:
    run(proc,db,upstream)
