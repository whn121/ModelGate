#!/usr/bin/env python3
"""Same-host before/after matrix. End-to-end latency includes inference; never labels it gateway overhead."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'tests'))
import support


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--baseline',type=Path,required=True)
    parser.add_argument('--current',type=Path,required=True)
    parser.add_argument('--real',action='store_true')
    parser.add_argument('--requests',type=int,default=16)
    parser.add_argument('--concurrency',type=int,default=4)
    parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args()
    if args.requests<4 or args.concurrency<1:parser.error('Use requests>=4 and concurrency>=1')
    rows=[]
    started=time.monotonic()
    with tempfile.TemporaryDirectory(prefix='mg-matrix-') as tmp,support.Processes(tmp) as proc:
        up=support.port()
        if args.real:
            llama=Path(os.environ.get('MODELGATE_LLAMA_SERVER',''))
            model=Path(os.environ.get('MODELGATE_GGUF',''))
            if not llama.is_file() or not model.is_file():parser.error('Real mode needs existing MODELGATE_LLAMA_SERVER and MODELGATE_GGUF')
            proc.start([llama.resolve(),'-m',model.resolve(),'--alias','m','--host','127.0.0.1','--port',up,
                        '-c','2048','-t','2','--parallel','1'],'llama')
        else:
            proc.start([sys.executable,ROOT/'scripts/echo_upstream.py','--port',up,'--chunks','2','--delay-ms','10'],'marked-mock')
        support.eventually(lambda:support.call(up,'/v1/models','GET')[0]==200,90)
        with support.services(proc) as db:
            for label,binary in [('baseline',args.baseline),('current',args.current)]:
                support.BIN=binary.resolve()
                for redis_enabled,mysql_enabled in [(False,False),(True,False),(False,True),(True,True)]:
                    for instances in (1,2):
                        cfg=support.config(up,redis={'enabled':redis_enabled,'port':db['redis'],
                                           'prefix':'matrix'+label,'pool_size':4},
                                           mysql={**db['mysql_config'],'enabled':mysql_enabled},
                                           traffic={'request_timeout_ms':30000})
                        cfg['listen'].update(work_threads=8,stream_threads=8,work_queue=128,stream_queue=128,
                                             queue_timeout_ms=10000,health_interval_ms=5000)
                        gates=[];ports=[]
                        for index in range(instances):
                            cfg['listen']['port']=support.port()
                            cfg['logging']={'path':str(Path(tmp)/f'{label}-{redis_enabled}-{mysql_enabled}-{index}.log')}
                            gate,p=support.Processes.gate(proc,cfg,f'{label}-{redis_enabled}-{mysql_enabled}-{index}')
                            gates.append(gate);ports.append(p)
                        for stream in (False,True):
                            body={'model':'m','messages':[{'role':'user','content':'Say hello briefly.'}],
                                  'max_tokens':8,'temperature':0,'stream':stream}
                            for target in ports:
                                assert support.call(target,body=body,timeout=35)[0]==200
                            samples=[];done=threading.Event()
                            ticks=os.sysconf(os.sysconf_names['SC_CLK_TCK'])
                            def resources():
                                cpu=0;rss=0;queued=0
                                for gate,target in zip(gates,ports):
                                    fields=Path(f'/proc/{gate.pid}/stat').read_text().split()
                                    cpu+=int(fields[13])+int(fields[14])
                                    status=Path(f'/proc/{gate.pid}/status').read_text().splitlines()
                                    rss+=int(next(line.split()[1] for line in status if line.startswith('VmRSS:')))
                                    text=support.call(target,'/metrics','GET',key=support.ADMIN)[2].decode()
                                    queued+=int(next(line.split()[1] for line in text.splitlines() if line.startswith('modelgate_work_queue_size ')))
                                return cpu/ticks,rss,queued
                            before=resources()
                            def sample():
                                while not done.wait(.05):
                                    try:samples.append(resources())
                                    except OSError:pass
                            watcher=threading.Thread(target=sample);watcher.start()
                            def one(index):
                                begin=time.perf_counter()
                                code,_,data=support.call(ports[index%len(ports)],body=body,timeout=35)
                                valid=code==200 and (b'[DONE]' in data if stream else 'usage' in json.loads(data))
                                return valid,(time.perf_counter()-begin)*1000
                            begin=time.perf_counter()
                            try:
                                with ThreadPoolExecutor(max_workers=args.concurrency) as pool:
                                    result=list(pool.map(one,range(args.requests)))
                            finally:done.set();watcher.join()
                            elapsed=time.perf_counter()-begin;after=resources();samples.extend([before,after])
                            lat=sorted(value for _,value in result)
                            row={'binary':label,'binary_sha256':__import__('hashlib').sha256(binary.read_bytes()).hexdigest(),
                                 'inference':'real llama.cpp' if args.real else 'marked Python mock',
                                 'redis':redis_enabled,'mysql':mysql_enabled,'instances':instances,'stream':stream,
                                 'requests':args.requests,'concurrency':args.concurrency,'elapsed_sec':elapsed,
                                 'qps':args.requests/elapsed,'p50_ms':lat[(len(lat)-1)*50//100],
                                 'p95_ms':lat[(len(lat)-1)*95//100],'p99_ms':lat[(len(lat)-1)*99//100],
                                 'errors':sum(not valid for valid,_ in result),
                                 'rss_peak_sum_kib':max(value[1] for value in samples),
                                 'gateway_cpu_sec':max(0,after[0]-before[0]),
                                 'work_queue_peak_sampled':max(value[2] for value in samples),
                                 'sampling_ms':50,'max_tokens':8}
                            rows.append(row);print(json.dumps(row),flush=True)
                            assert row['errors']==0,row
                        for gate in gates:proc.stop(gate)
    args.output.parent.mkdir(parents=True,exist_ok=True)
    args.output.write_text(json.dumps({'note':'Short same-host sequential before/after samples. Latency includes inference and queueing. Not production capacity or isolated gateway overhead; 16 samples give weak tail estimates. CPU/RSS exclude upstream/DB processes. Queue sampling may miss peaks.',
                                      'elapsed_sec':time.monotonic()-started,'rows':rows},indent=2)+'\n')


if __name__=='__main__':main()
