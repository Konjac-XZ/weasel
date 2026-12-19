"""Round-2 isolated native C API evaluator. Immutable resources are hardlinked."""
import argparse,ctypes as C,hashlib,importlib.util,json,math,os,re,shutil,time
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]/'build/sentence-release'
OLD=Path(r'D:\Datasets\ime-long-sentence-1000')
spec=importlib.util.spec_from_file_location('baseline',OLD/'scripts/run_baseline.py')
b=importlib.util.module_from_spec(spec);spec.loader.exec_module(b)
def sha(p):return hashlib.sha256(p.read_bytes()).hexdigest()
def distance(a,b):
 row=list(range(len(b)+1))
 for i,x in enumerate(a,1):
  nxt=[i]
  for j,y in enumerate(b,1):nxt.append(min(nxt[-1]+1,row[j]+1,row[j-1]+(x!=y)))
  row=nxt
 return row[-1]
def resources(src,dst):
 if Path(src).suffix in ('.bin','.gram','.ocd2'):os.link(src,dst)
 else:shutil.copy2(src,dst)
 return dst
def property_value(engine,s,name):
 buf=C.create_string_buffer(2000000)
 engine.fn('get_property',C.c_int,C.c_size_t,C.c_char_p,C.c_void_p,C.c_size_t)(s,name.encode(),buf,len(buf))
 return buf.value.decode()
def memory():
 class Counters(C.Structure):
  _fields_=[('cb',C.c_ulong),('PageFaultCount',C.c_ulong)]+[(n,C.c_size_t) for n in
   ('PeakWorkingSetSize','WorkingSetSize','QuotaPeakPagedPoolUsage','QuotaPagedPoolUsage',
    'QuotaPeakNonPagedPoolUsage','QuotaNonPagedPoolUsage','PagefileUsage','PeakPagefileUsage')]
 info=Counters();info.cb=C.sizeof(info)
 C.windll.psapi.GetProcessMemoryInfo.argtypes=[C.c_void_p,C.POINTER(Counters),C.c_ulong]
 C.windll.kernel32.GetCurrentProcess.restype=C.c_void_p
 assert C.windll.psapi.GetProcessMemoryInfo(C.windll.kernel32.GetCurrentProcess(),C.byref(info),C.sizeof(info))
 return dict(peak_working_set_mb=info.PeakWorkingSetSize/1048576,working_set_mb=info.WorkingSetSize/1048576,
             peak_private_commit_mb=info.PeakPagefileUsage/1048576)
def main():
 p=argparse.ArgumentParser();p.add_argument('--name',required=True);p.add_argument('--options-file')
 p.add_argument('--data',default=str(OLD/'data/dataset.jsonl'));p.add_argument('--split',default='dev')
 p.add_argument('--diagnostic',action='store_true');p.add_argument('--dll',default=str(ROOT.parent/'build/bin/Release/rime.dll'))
 p.add_argument('--limit',type=int)
 args=p.parse_args();opts=json.loads(Path(args.options_file).read_text(encoding='utf-8')) if args.options_file else {}
 opts.setdefault('sentence_metrics',True)
 out=ROOT/'results'/args.name;out.mkdir(parents=True,exist_ok=False)
 user=out/'user';shutil.copytree(OLD/'results/baseline-20261023/user',user,copy_function=resources,
  ignore=shutil.ignore_patterns('*.userdb','*.log','personal.sqlite3*'))
 schema=user/'build/baseline_native.schema.yaml';text=schema.read_text(encoding='utf-8')
 block=re.search(r'(?ms)^smart:\n.*?(?=^\S|\Z)',text).group()
 for k,v in opts.items():
  line=f'  {k}: {str(v).lower()}\n'
  if re.search(rf'(?m)^  {re.escape(k)}:',block):block=re.sub(rf'(?m)^  {re.escape(k)}:.*\n',line,block)
  else:block=block.replace('smart:\n','smart:\n'+line,1)
 text=re.sub(r'(?ms)^smart:\n.*?(?=^\S|\Z)',lambda _:block,text);schema.write_text(text,encoding='utf-8')
 b.DLL=Path(args.dll).resolve()
 source=(OLD/'scripts/run_baseline.py').read_text(encoding='utf-8')
 source=source[source.index('class Engine:'):source.index('\ndef main():')]
 source=source.replace('for mode in ("native","4m","25m"):','for mode in ("native",):')
 source=source.replace('t.shared_data_dir=str(DLL.parent / "data").encode()',
  't.shared_data_dir=br"C:\\Program Files\\Rime\\weasel-0.17.4\\data"')
 exec(source,b.__dict__)
 path=Path(args.data);rows=[json.loads(s) for s in path.read_text(encoding='utf-8').splitlines()]
 if args.split!='all':rows=[r for r in rows if r['split']==args.split]
 if args.limit is not None:rows=rows[:args.limit]
 engine=b.Engine(user,out);records=[];before_memory=memory();started=time.perf_counter()
 set_property=engine.fn('set_property',None,C.c_size_t,C.c_char_p,C.c_char_p)
 try:
  with (out/'predictions.jsonl').open('w',encoding='utf-8',buffering=1) as f:
   for i,r in enumerate(rows,1):
    s=engine.sessions['native']
    # A complete dictionary hit can bypass the translator. Older DLLs also
    # retain the previous graph's diagnostics in session-scoped properties.
    set_property(s,b'sentence_search_metrics',b'')
    if args.diagnostic:
     for prop in (b'sentence_reference_score',b'sentence_reference_details',b'sentence_candidate_details'):
      set_property(s,prop,b'')
     set_property(s,b'sentence_diagnostic_reference',r['reference'].encode())
    v=engine.query('native',r['ziranma'])
    v['search_metrics']=json.loads(property_value(engine,s,'sentence_search_metrics') or '{}')
    if args.diagnostic:
     for field,prop in [('reference_details','sentence_reference_details'),('candidate_details','sentence_candidate_details')]:
      v[field]=json.loads(property_value(engine,s,prop) or 'null')
    full=list(dict.fromkeys(x['text'] for x in v['before'] if x['start']==0 and x['end']==len(r['ziranma'])))
    rec=dict(id=r['id'],split=r['split'],reference=r['reference'],input=r['ziranma'],full=full,**v)
    records.append(rec);f.write(json.dumps(rec,ensure_ascii=False,allow_nan=False)+'\n')
    if i%200==0:print(args.name,i,len(rows),round(time.perf_counter()-started,1),flush=True)
 finally:engine.close()
 after_memory=memory();summary={}
 for split in ['all','dev','test']:
  rs=[r for r in records if split=='all' or r['split']==split]
  if not rs:continue
  ms=sorted(r['initial_ms'] for r in rs)
  summary[split]=dict(n=len(rs),top1=sum(r['reference']==(r['full'] or [''])[0] for r in rs),
   top5=sum(r['reference'] in r['full'][:5] for r in rs),oracle=sum(r['reference'] in r['full'] for r in rs),
   edits=sum(distance(r['reference'],(r['full'] or [''])[0]) for r in rs),chars=sum(len(r['reference']) for r in rs),
   p50_ms=ms[len(ms)//2],p95_ms=ms[min(len(ms)-1,int(len(ms)*.95))],max_candidates=max(len(r['full']) for r in rs),
   budget_exhaustions=sum(r['search_metrics'].get('budget_exhausted',False) for r in rs),
   max_queue_peak=max(r['search_metrics'].get('queue_peak',0) for r in rs))
 manifest=dict(dll=str(b.DLL),dll_sha256=sha(b.DLL),dataset=str(path),dataset_sha256=sha(path),options=opts,
  diagnostic=args.diagnostic,split=args.split,version=engine.version,summary=summary,memory_before=before_memory,memory_after=after_memory)
 (out/'summary.json').write_text(json.dumps(manifest,ensure_ascii=False,indent=2),encoding='utf-8')
 print(json.dumps({'name':args.name,'all':summary['all']},ensure_ascii=False),flush=True)
if __name__=='__main__':main()
