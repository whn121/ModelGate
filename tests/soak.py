"""Timed soak with real Redis/MySQL, two gateways, mock inference and actual faults.
No production capacity claim. Duration is measured, never shortened in reports.
"""
import argparse
import collections
import copy
import json
import os
from pathlib import Path
import socket
import tempfile
import threading
import time
from support import *


def main():
    ap=argparse.ArgumentParser();ap.add_argument('--seconds',type=int,default=3600);ap.add_argument('--output',required=True);args=ap.parse_args()
    counters=collections.Counter();lock=threading.Lock();finish=threading.Event();samples=[];faults=[];request_ids=[]
    def count(key):
        with lock:counters[key]+=1
    with tempfile.TemporaryDirectory(prefix='mg-soak-') as tmp,Processes(tmp) as proc:
        up=port();proc.start([__import__('sys').executable,ROOT/'scripts/echo_upstream.py','--port',up,'--chunks',3,'--delay-ms',20],'mock');eventually(lambda:call(up,'/v1/models','GET')[0]==200)
        with services(proc) as db:
            cfg=config(up,redis={'enabled':True,'port':db['redis'],'prefix':'soak','pool_size':4,'lease_ms':3000},mysql=db['mysql_config'],config_sync={'poll_ms':200,'stale_ms':1000},audit={'queue':2048,'batch':32,'shutdown_ms':3000,'wal':{'enabled':True,'directory':str(Path(tmp)/'wal-a'),'sync_ms':20,'max_bytes':16777216,'segment_bytes':65536}},logging={'path':str(Path(tmp)/'gateway.log'),'level':'WARN'})
            cfg['listen'].update(queue_timeout_ms=5000,stream_threads=4,stream_queue=16,control_threads=2)
            ga,a=proc.gate(cfg,'a');other=copy.deepcopy(cfg);other['listen']['port']=port();other['audit']['wal']['directory']=str(Path(tmp)/'wal-b');gb,b=proc.gate(other,'b')
            start=time.monotonic();end=start+args.seconds
            def ordinary(index):
                while not finish.is_set():
                    try:
                        s,h,_=call([a,b][index%2],body=chat())
                        count('normal_'+str(s))
                        if s==200:
                            with lock:
                                if len(request_ids)<100:request_ids.append(h['X-Request-Id'])
                    except Exception as e:count('normal_exception_'+type(e).__name__)
                    finish.wait(.1)
            def stream(index):
                while not finish.is_set():
                    try:
                        s,_,body=call([a,b][index%2],body=chat(stream=True));count('sse_'+str(s))
                        if s==200 and b'[DONE]' not in body:count('sse_missing_done')
                    except Exception as e:count('sse_exception_'+type(e).__name__)
                    finish.wait(.2)
            def slow():
                while not finish.is_set():
                    try:
                        raw=socket.create_connection(('127.0.0.1',a),timeout=3);raw.setsockopt(socket.SOL_SOCKET,socket.SO_RCVBUF,1024);body=json.dumps(chat(stream=True)).encode();raw.sendall(b'POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer '+KEY.encode()+b'\r\nContent-Length: '+str(len(body)).encode()+b'\r\n\r\n'+body);raw.recv(128);finish.wait(.08);raw.close();count('slow_disconnects')
                    except Exception as e:count('slow_exception_'+type(e).__name__)
                    finish.wait(.5)
            threads=[threading.Thread(target=ordinary,args=(i,)) for i in range(2)]+[threading.Thread(target=stream,args=(i,)) for i in range(2)]+[threading.Thread(target=slow)]
            for t in threads:t.start()
            next_sample=0;redis_fault=False;mysql_fault=False
            try:
                while time.monotonic()<end:
                    elapsed=time.monotonic()-start
                    if elapsed>=args.seconds/3 and not redis_fault:
                        redis_fault=True;proc.stop(db['redis_process']);time.sleep(1)
                        db['redis_process']=proc.start(['redis-server','--bind','127.0.0.1','--port',db['redis'],'--save','','--appendonly','no'],'redis-restart');faults.append({'at_sec':elapsed,'service':'Redis','action':'stop 1s and restart; state intentionally not persisted'})
                    if elapsed>=args.seconds*2/3 and not mysql_fault:
                        mysql_fault=True;proc.stop(db['mysql']);time.sleep(2);db['mysql']=proc.start(db['mysql_args'],'mysql-restart');eventually(lambda:db['sql']('SELECT 1')=='1',30);faults.append({'at_sec':elapsed,'service':'MySQL','action':'stop 2s and restart same datadir'})
                    if elapsed>=next_sample:
                        sample={'elapsed_sec':elapsed,'counters':dict(counters),'instances':[]}
                        for g,p in [(ga,a),(gb,b)]:
                            try:
                                status=json.loads(call(p,'/admin/status','GET',key=ADMIN)[2]);rss=int(next(x.split()[1] for x in Path('/proc/%d/status'%g.pid).read_text().splitlines() if x.startswith('VmRSS:')))
                                sample['instances'].append({'rss_KiB':rss,'status':status})
                            except Exception as e:sample['instances'].append({'error':str(e)})
                        samples.append(sample);print(json.dumps(sample),flush=True);next_sample+=60
                    time.sleep(.5)
            finally:
                finish.set()
                for t in threads:t.join(timeout=10)
            actual=time.monotonic()-start
            def drained(p):
                s=json.loads(call(p,'/admin/status','GET',key=ADMIN)[2]);return s['active_requests']==0 and s['persistence']['wal_pending_records']==0 and s['persistence']['audit_queue_size']==0 and not s['config_sync']['config_sync_stale']
            eventually(lambda:drained(a) and drained(b),30)
            assert actual>=args.seconds
            assert ga.poll() is None and gb.poll() is None
            assert counters['normal_200']>0 and counters['sse_200']>0 and counters['sse_missing_done']==0
            for rid in request_ids:assert db['sql']("USE modelgate; SELECT COUNT(*) FROM request_audits WHERE request_id='"+rid+"'")=='1'
            final=[json.loads(call(p,'/admin/status','GET',key=ADMIN)[2]) for p in (a,b)]
            assert all(s['persistence']['audit_dropped_total']==0 for s in final),final
            assert all(s['traffic']['active_leases']==0 for s in final),final
            report={'requested_duration_sec':args.seconds,'actual_duration_sec':actual,'inference':'Python mock; real Redis/MySQL; two actual gateway OS processes','counters':dict(counters),'faults':faults,'samples':samples,'final':final,'sampled_successful_request_ids_verified_in_mysql':len(request_ids)}
            Path(args.output).write_text(json.dumps(report,indent=2)+'\n');print('SOAK_RESULT '+json.dumps({k:v for k,v in report.items() if k!='samples'}),flush=True)

if __name__=='__main__':main()
