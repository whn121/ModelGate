#!/usr/bin/env python3
"""Visible real llama.cpp demo. All children and optional databases are isolated and cleaned up."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import contextlib
import http.client
import json
import os
from pathlib import Path
import secrets
import shutil
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/'tests'))
import support


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--instances', type=int, choices=(1, 2), default=2)
    parser.add_argument('--with-databases', action='store_true', help='start temporary REAL Redis/MySQL and WAL')
    parser.add_argument('--output', type=Path, help='write a credential-free JSON evidence report')
    args = parser.parse_args()
    binary = Path(os.environ.get('MODELGATE_BIN', ROOT/'build/modelgate')).resolve()
    llama = Path(os.environ.get('MODELGATE_LLAMA_SERVER', '')).expanduser()
    gguf = Path(os.environ.get('MODELGATE_GGUF', '')).expanduser()
    if not binary.is_file() or not llama.is_file() or not gguf.is_file():
        parser.error('Build ModelGate and set MODELGATE_BIN, MODELGATE_LLAMA_SERVER and MODELGATE_GGUF to existing files. No model download or mock substitution is performed.')
    for command in ('redis-server','redis-cli','mysqld','mysql') if args.with_databases else ():
        if not shutil.which(command): parser.error('Missing local demo dependency: '+command)
    support.BIN = binary
    support.ADMIN = secrets.token_hex(32)
    admin_key = support.ADMIN
    report = {'inference':'real llama.cpp', 'model_file':gguf.name, 'instances':args.instances,
              'redis_mysql_wal':args.with_databases, 'events':[], 'requests':[]}
    started=time.monotonic()

    def show(event, **fields):
        entry={'event':event, **fields}
        report['events'].append(entry)
        print(json.dumps(entry, ensure_ascii=False), flush=True)

    with tempfile.TemporaryDirectory(prefix='modelgate-demo-') as tmp, support.Processes(tmp) as proc:
        try:
            ports=[support.port() for _ in range(args.instances)]
            servers=[]
            def start_model(index):
                return proc.start([llama.resolve(),'-m',gguf.resolve(),'--alias','m','--host','127.0.0.1',
                                   '--port',ports[index],'-c','2048','-t','2','--parallel','1'],f'llama-{index}')
            for index in range(args.instances): servers.append(start_model(index))
            for model_port in ports:
                support.eventually(lambda: support.call(model_port,'/v1/models','GET')[0]==200,90)
            show('Independent llama.cpp services ready', instances=len(servers), model=gguf.name)
            database_context = support.services(proc) if args.with_databases else contextlib.nullcontext({})
            with database_context as db:
                cfg={'listen':{'host':'127.0.0.1','port':support.port(),'work_threads':4,'stream_threads':2,
                               'health_interval_ms':5000},'auth':{'enabled':True},'agents':[],'models':[],
                     'logging':{'path':str(Path(tmp)/'gateway.log')},
                     'traffic':{'request_timeout_ms':45000,'receive_timeout_ms':10000,
                                'rpm_burst':1,'circuit_failures':1,'circuit_open_ms':300},
                     'upstreams':[{'name':'bootstrap-disabled','model':'m','enabled':False,
                                   'base_url':'http://127.0.0.1:1/v1'}]}
                if db:
                    cfg.update(redis={'enabled':True,'port':db['redis'],'prefix':'demo'+secrets.token_hex(6),
                                      'lease_ms':3000},mysql=db['mysql_config'],
                               audit={'wal':{'enabled':True,'directory':str(Path(tmp)/'wal'),'sync_ms':20}})
                gate,p=proc.gate(cfg)
                def call(path='/v1/chat/completions',method='POST',body=None,key=admin_key):
                    return support.call(p,path,method,body,key,timeout=50)
                def status(): return json.loads(call('/admin/status','GET')[2])
                def admin(path,method='GET',body=None):
                    h={'If-Match':str(status()['version'])} if method!='GET' else {}
                    code,_,data=support.call(p,'/admin/'+path,method,body,admin_key,h,timeout=10)
                    value=json.loads(data)
                    if code>=300: raise RuntimeError('Admin operation failed: '+path+' '+str(code)+' '+str(value))
                    return value
                show('ModelGate independently started', version=status()['version'], upstreams=status()['upstreams'])
                for index,model_port in enumerate(ports):
                    result=admin('upstreams','POST',{'name':'real-'+str(index),'model':'m',
                                 'base_url':f'http://127.0.0.1:{model_port}/v1','timeout_ms':30000})
                    show('Registered real upstream', name='real-'+str(index), version=result['version'])
                admin('models','POST',{'name':'m','max_completion_tokens':128,'context_tokens':2048})
                admin('agents','POST',{'agent_id':'interview','name':'Interview demo','models':['m']})
                created=admin('agents/interview/keys','POST',{})
                agent_key=created['api_key']
                key_id=created['key_id']
                show('Logical model and Agent created; key generated without printing its value',model='m',agent='interview',key_id=key_id)
                assert call('/admin/status','GET',key=agent_key)[0]==401
                assert call('/v1/models','GET',key=admin_key)[0]==401
                def body(**extra):
                    return {'model':'m','messages':[{'role':'user','content':'Reply in one short sentence: what does an API gateway do?'}],
                            'max_tokens':24,'temperature':0,**extra}
                def complete(**extra):
                    begin=time.monotonic()
                    code,headers,data=call(body=body(**extra),key=agent_key)
                    value=json.loads(data)
                    if code==200:
                        usage=value['usage'];content=value['choices'][0]['message']['content']
                        assert content and usage['total_tokens']>0
                        record={'request_id':headers['X-Request-Id'],'upstream':headers['X-ModelGate-Upstream'],
                                'usage':usage,'elapsed_ms':(time.monotonic()-begin)*1000,'content':content}
                        report['requests'].append(record);show('Real JSON response',**record)
                    else:show('Gateway rejected request',status=code,error=value.get('error'))
                    return code,headers,value
                assert complete()[0]==200
                c=http.client.HTTPConnection('127.0.0.1',p,timeout=50)
                try:
                    c.request('POST','/v1/chat/completions',json.dumps(body(stream=True)),{'Authorization':'Bearer '+agent_key})
                    r=c.getresponse();assert r.status==200
                    rid=r.getheader('X-Request-Id');route=r.getheader('X-ModelGate-Upstream')
                    print('REAL SSE answer: ',end='',flush=True);usage=None;done=False;content=''
                    while line:=r.readline():
                        if not line.startswith(b'data:'):continue
                        data=line[5:].strip()
                        if data==b'[DONE]':done=True;break
                        chunk=json.loads(data)
                        if isinstance(chunk.get('usage'),dict):usage=chunk['usage']
                        for choice in chunk.get('choices',[]):
                            delta=choice.get('delta',{}).get('content') or ''
                            content+=delta;print(delta,end='',flush=True)
                    r.read();print(flush=True)
                    assert done and content and usage and usage['total_tokens']>0
                    report['requests'].append({'request_id':rid,'upstream':route,'usage':usage,'stream':True})
                    show('Real SSE finished',request_id=rid,upstream=route,usage=usage,done=done)
                finally:c.close()
                if args.instances==2:
                    assert len({row['upstream'] for row in report['requests']})==2
                    show('Round robin observed',routes=[row['upstream'] for row in report['requests']])

                admin('agents/interview','PATCH',{'limits':{'rpm':1}})
                assert complete()[0]==200
                assert complete()[0]==429
                show('RPM bucket enforced',rate_per_minute=1,burst_capacity=1)
                admin('agents/interview','PATCH',{'limits':{'tpm':128}})
                assert complete(modelgate_token_budget=129)[0]==429
                assert complete(modelgate_token_budget=128)[0]==200
                assert complete(modelgate_token_budget=128)[0]==429
                show('TPM reservation settled using real usage',capacity=128,missing_usage_policy='retain reservation')
                admin('agents/interview','PATCH',{'limits':{'concurrency':1}})
                c=http.client.HTTPConnection('127.0.0.1',p,timeout=50)
                try:
                    c.request('POST','/v1/chat/completions',json.dumps(body(stream=True,max_tokens=128)),{'Authorization':'Bearer '+agent_key})
                    r=c.getresponse();assert r.status==200
                    assert complete()[0]==429
                    r.read(16);r.close()
                finally:c.close()
                support.eventually(lambda:status()['active_requests']==0,5)
                show('Concurrency=1 enforced; real SSE disconnect releases lease',active_requests=status()['active_requests'])
                admin('agents/interview','PATCH',{'limits':{}})
                if args.instances==2:
                    proc.stop(servers[0])
                    # A changed upstream snapshot starts a fresh circuit. Trigger an actual refused
                    # connection before the next periodic health probe, then observe safe failover.
                    opened=False
                    for attempt in range(3):
                        admin('upstreams/real-0','PATCH',{'timeout_ms':30001+attempt})
                        result=complete()
                        assert result[0]==200 and result[1]['X-ModelGate-Upstream']=='real-1'
                        state=next(u for u in status()['upstreams'] if u['name']=='real-0')
                        if state['circuit']=='OPEN':opened=True;break
                    assert opened,state
                    show('Real connection failure opens circuit and safely switches before POST',
                         failed='real-0',selected='real-1',circuit=state['circuit'],tried=result[1].get('X-ModelGate-Tried'))
                    servers[0]=start_model(0)
                    support.eventually(lambda:support.call(ports[0],'/v1/models','GET')[0]==200,90)
                    support.eventually(lambda:next(u for u in status()['upstreams'] if u['name']=='real-0')['healthy'],8)
                    routes={complete()[1]['X-ModelGate-Upstream'] for _ in range(3)}
                    assert routes=={'real-0','real-1'},routes
                    show('Real upstream restarted and recovered',routes=sorted(routes),circuits=status()['upstreams'])
                if db:
                    rid=report['requests'][0]['request_id']
                    def persisted():
                        rows=admin('audits?limit=200')['data']
                        return next((row for row in rows if row['request_id']==rid),None)
                    audit=support.eventually(persisted,10)
                    assert audit['usage']['total_tokens']==report['requests'][0]['usage']['total_tokens']
                    show('Real MySQL audit and usage linked to response',request_id=rid,upstream=audit['upstream_id'],usage=audit['usage'])
                    show('Persistence and WAL state',**status()['persistence'])
                else:show('Audit persistence NOT RUN; use --with-databases for Redis/MySQL/WAL demo')
                code,_,metrics=call('/metrics','GET')
                assert code==200
                selected=[line for line in metrics.decode().splitlines() if line.startswith(('modelgate_requests_','modelgate_active_requests ',
                          'modelgate_tpm_limited_total ','modelgate_rpm_limited_total ','modelgate_concurrency_limited_total ',
                          'modelgate_lease_release_failed_total ','modelgate_wal_pending_records ',
                          'modelgate_usage_tokens_total ','modelgate_requests_with_usage_total '))]
                show('Observable request/limit/persistence metrics',lines=selected)
                admin('agents/interview/keys/'+key_id,'DELETE')
                assert complete()[0]==401
                show('Key disabled: next request rejected',status=401)
                proc.stop(gate)
                report['elapsed_sec']=time.monotonic()-started
                report['result']='PASS'
                if args.output:
                    args.output.parent.mkdir(parents=True,exist_ok=True)
                    args.output.write_text(json.dumps(report,indent=2,ensure_ascii=False)+'\n')
                show('Real model interview demo completed',elapsed_sec=report['elapsed_sec'])
        except Exception:
            # Show service diagnostics without dumping configs, environment or admin responses containing keys.
            for log in Path(tmp).glob('llama-*.log'):
                print(log.name+' tail:\n'+'\n'.join(log.read_text(errors='replace').splitlines()[-8:]),file=sys.stderr)
            raise
    return 0


if __name__=='__main__':raise SystemExit(main())
