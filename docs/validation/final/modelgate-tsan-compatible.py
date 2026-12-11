import datetime,json,subprocess,time
from pathlib import Path
out=Path('/home/whn/ModelGate/docs/validation/final')
args=['setarch','x86_64','-R','ctest','--test-dir','/tmp/modelgate-delivery-tsan2','-V','-j2']
start=time.monotonic();stamp=datetime.datetime.now(datetime.timezone.utc).isoformat()
with (out/'tsan-compatible-clock-ctest.log').open('w') as stream:
    stream.write('COMMAND '+json.dumps(args)+'\nUTC '+stamp+'\nPer-process ASLR disabled; no TSan suppressions or global sysctl changes.\n');stream.flush()
    result=subprocess.run(args,stdout=stream,stderr=subprocess.STDOUT)
entry={'command':args,'utc':stamp,'elapsed_sec':time.monotonic()-start,'exit_code':result.returncode,'log':'docs/validation/final/tsan-compatible-clock-ctest.log','scope':'ASLR disabled only for CTest and descendants; TSan instrumentation unchanged'}
(out/'tsan-compatible-clock-ctest.json').write_text(json.dumps(entry,indent=2)+'\n')
print(json.dumps(entry));raise SystemExit(result.returncode)
