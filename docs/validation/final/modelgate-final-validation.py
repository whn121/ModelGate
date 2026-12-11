import datetime,json,os,subprocess,sys,time
from pathlib import Path
root=Path('/home/whn/ModelGate');evidence=root/'docs/validation/final'
variant=sys.argv[1];mode=variant.rstrip('23');stage=sys.argv[2]
build=Path('/tmp/modelgate-delivery-'+variant)
commands={'configure':['cmake','-S',str(root),'-B',str(build),'-DCMAKE_BUILD_TYPE='+('Release' if mode=='release' else 'Debug')]+([] if mode=='release' else ['-DMODELGATE_'+('SANITIZE' if mode=='asan' else 'TSAN')+'=ON']),
          'build':['cmake','--build',str(build),'-j2'],
          'ctest':['ctest','--test-dir',str(build),'-V','-j2']}
args=commands[stage.split('-')[0]]
start=time.monotonic();stamp=datetime.datetime.now(datetime.timezone.utc).isoformat()
log=evidence/(variant+'-'+stage+'.log')
with log.open('w') as stream:
    stream.write('COMMAND '+json.dumps(args)+'\nUTC '+stamp+'\n');stream.flush()
    result=subprocess.run(args,cwd=root,stdout=stream,stderr=subprocess.STDOUT)
entry={'mode':mode,'stage':stage,'command':args,'utc':stamp,'elapsed_sec':time.monotonic()-start,'exit_code':result.returncode,'log':str(log.relative_to(root))}
(evidence/(variant+'-'+stage+'.json')).write_text(json.dumps(entry,indent=2)+'\n')
print(json.dumps(entry),flush=True)
sys.exit(result.returncode)
