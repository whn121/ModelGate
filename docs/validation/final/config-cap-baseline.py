import sys,tempfile,json
from pathlib import Path
sys.path.insert(0,'/home/whn/ModelGate/tests')
from support import *
with tempfile.TemporaryDirectory(prefix='mg-cap-before-') as tmp, Processes(tmp) as proc:
    with services(proc) as db:
        cfg=config(port(),mysql=db['mysql_config'])
        gate,p=proc.gate(cfg)
        for i in range(7):
            v=json.loads(call(p,'/admin/status','GET',key=ADMIN)[2])['version']
            code,_,body=call(p,'/admin/models','POST',{'name':'large'+str(i),'padding':'x'*700000},ADMIN,{'If-Match':str(v)})
            print('update',i,'status',code,'bytes-before',db['sql']('USE modelgate; SELECT LENGTH(configuration) FROM control_state'),flush=True)
            assert code==201,(code,body)
        size=int(db['sql']('USE modelgate; SELECT LENGTH(configuration) FROM control_state'))
        print('BASELINE config bytes=',size,flush=True)
        proc.stop(gate)
        proc2=proc.start([BIN,'--config='+str(Path(tmp)/'gate.json')],'restart',dict(os.environ,MODELGATE_ADMIN_KEY=ADMIN))
        rc=proc2.wait(timeout=8)
        log=(Path(tmp)/'restart.log').read_text()
        assert rc!=0 and 'MYSQL_RESULT_TOO_LARGE' in log,(rc,log)
        print('BASELINE saved 7 legal small updates, restart exit=',rc,'error=',log.strip(),flush=True)
