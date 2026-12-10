"""Same-process fixtures, same requests and hardware for baseline/current HTTP comparison.
Inference is explicitly a Python mock; Redis is a real local service. Optional fixed
RTT TCP relay is symmetric and identical for both binaries.
"""
from concurrent.futures import ThreadPoolExecutor
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import argparse
import json
import os
from pathlib import Path
import socket
import threading
import time
import tempfile
import support
from support import *

class MockServer(ThreadingHTTPServer):
    request_queue_size=256
    daemon_threads=True

class Mock(BaseHTTPRequestHandler):
    def log_message(self, *_): pass
    def do_GET(self): self.reply({'data': [{'id': 'm'}]})
    def reply(self, j):
        b=json.dumps(j).encode(); self.send_response(200);self.send_header('Content-Type','application/json');self.send_header('Content-Length',str(len(b)));self.end_headers();self.wfile.write(b)
    def do_POST(self):
        self.rfile.read(int(self.headers['Content-Length']));self.reply({'choices':[], 'usage':{'prompt_tokens':4,'completion_tokens':3,'total_tokens':7}})

class Relay:
    def __init__(self,target,delay):
        self.target=target;self.delay=delay;self.socket=socket.socket();self.socket.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1);self.socket.bind(('127.0.0.1',0));self.socket.listen(64);self.port=self.socket.getsockname()[1];self.closed=False
        threading.Thread(target=self.accept,daemon=True).start()
    def accept(self):
        while not self.closed:
            try:c,_=self.socket.accept()
            except OSError:return
            threading.Thread(target=self.pair,args=(c,),daemon=True).start()
    def pair(self,c):
        try:s=socket.create_connection(('127.0.0.1',self.target))
        except OSError:c.close();return
        def pump(a,b,delay):
            try:
                while data:=a.recv(65536):
                    if delay:time.sleep(delay)
                    b.sendall(data)
            except OSError:pass
            finally:
                try:b.shutdown(socket.SHUT_WR)
                except OSError:pass
        t=threading.Thread(target=pump,args=(s,c,self.delay),daemon=True);t.start();pump(c,s,0);t.join();s.close();c.close()
    def close(self):self.closed=True;self.socket.close()

def run(binary,proc,up,redis,name,requests):
    old=support.BIN;support.BIN=Path(binary);result=[]
    try:
        for workers in (2,4,8):
            for concurrency in (16,64,128):
                cfg=config(up,redis={'enabled':True,'port':redis,'prefix':'bench'+name+str(workers)+str(concurrency),'pool_size':workers,'pool_wait_ms':1000,'lease_ms':10000})
                cfg['listen'].update(work_threads=workers,work_queue=512,queue_timeout_ms=30000)
                cfg['traffic']={'request_timeout_ms':30000}
                gate,p=proc.gate(cfg,name+str(workers)+'-'+str(concurrency))
                for _ in range(10):assert call(p,body=chat())[0]==200
                def one(_):
                    start=time.perf_counter();status,_,_=call(p,body=chat(),timeout=40);return status,(time.perf_counter()-start)*1000
                start=time.perf_counter()
                with ThreadPoolExecutor(max_workers=concurrency) as pool:rows=list(pool.map(one,range(requests)))
                elapsed=time.perf_counter()-start;lat=sorted(v for _,v in rows)
                status=json.loads(call(p,'/admin/status','GET',key=ADMIN)[2])['traffic']
                row={'binary':name,'workers':workers,'concurrency':concurrency,'requests':requests,'duration_sec':elapsed,'qps':requests/elapsed,'p50_ms':lat[(len(lat)-1)*50//100],'p95_ms':lat[(len(lat)-1)*95//100],'p99_ms':lat[(len(lat)-1)*99//100],'quota_rejected_rate':sum(s==429 for s,_ in rows)/len(rows),'errors':sum(s!=200 for s,_ in rows),'traffic':status}
                assert row['errors']==0,row
                result.append(row);print(json.dumps(row),flush=True);proc.stop(gate)
    finally:support.BIN=old
    return result

def main():
    parser=argparse.ArgumentParser();parser.add_argument('--baseline',required=True);parser.add_argument('--current');parser.add_argument('--requests',type=int,default=512);parser.add_argument('--relay-delay-ms',type=float,default=2);parser.add_argument('--output',required=True);args=parser.parse_args()
    server=MockServer(('127.0.0.1',0),Mock);threading.Thread(target=server.serve_forever,daemon=True).start()
    with tempfile.TemporaryDirectory(prefix='mg-bench-') as tmp,Processes(tmp) as proc:
        rp=port();proc.start(['redis-server','--bind','127.0.0.1','--port',rp,'--save','','--appendonly','no'],'redis');eventually(lambda:__import__('subprocess').run(['redis-cli','-p',str(rp),'PING'],capture_output=True).stdout.strip()==b'PONG')
        relay=Relay(rp,args.relay_delay_ms/1000)
        try:
            rows=run(args.baseline,proc,server.server_port,relay.port,'baseline',args.requests)
            if args.current:rows+=run(args.current,proc,server.server_port,relay.port,'current',args.requests)
            Path(args.output).write_text(json.dumps({'redis':'real Redis','inference':'Python mock','mock_accept_backlog':256,'relay_response_delay_ms':args.relay_delay_ms,'rows':rows},indent=2)+'\n')
        finally:relay.close();server.shutdown();server.server_close()

if __name__=='__main__':main()
