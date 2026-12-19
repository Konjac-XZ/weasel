"""Isolated release checks against frozen artifacts, no live profile writes."""
import hashlib,json,subprocess,sys
from pathlib import Path
R=Path(__file__).resolve().parents[1]
W=R/'build/sentence-release'
E=Path('D:/Experiments/librime-sentence-search')
DLL=R/'output/rime.dll'
OLD=Path('D:/Datasets/ime-long-sentence-1000/results/baseline-20261023')
def sha(p):return hashlib.sha256(p.read_bytes()).hexdigest()
def rows(p):return [json.loads(s) for s in p.read_text(encoding='utf-8').splitlines()]
def run(name,dll=DLL,extra=()):
 subprocess.run([sys.executable,str(R/'test/TestSentenceSearch/evaluate.py'),'--name',name,'--dll',str(dll),'--split','all',*extra],check=True)
 return rows(W/'results'/name/'predictions.jsonl')
def compare(a,b):
 assert len(a)==len(b)
 for x,y in zip(a,b):
  assert x['id']==y['id']
  for k in ['before','after','initial_menu','full']:assert x[k]==y[k],(x['id'],k)
def main():
 default=run('release-default1000')
 compare(rows(E/'performance2/results/final-rebuilt/predictions.jsonl'),default)
 confirmation=run('release-confirmation500',extra=['--data',str(E/'round2/confirmation/data/dataset.jsonl')])
 compare(rows(E/'round2/results/final-confirmation-score/predictions.jsonl'),confirmation)
 # Use the known original DLL in a fresh isolated session. No service/UI calls.
 olddll=Path('C:/Program Files/Rime/weasel-0.17.4/rime.dll')
 for mode in ['legacy','single']:
  values={'sentence_packed_search':False} if mode=='legacy' else {'max_sentences':1}
  (W/f'{mode}.json').write_text(json.dumps(values),encoding='utf-8')
  opts=['--options-file',str(W/f'{mode}.json'),'--split','dev']
  compare(run(f'release-{mode}',extra=opts),run(f'original-{mode}',olddll,opts))
 for field in ['sentence_entry_scale','sentence_grammar_scale','sentence_word_bonus',
               'sentence_cutoff_threshold','sentence_diversity','sentence_diversity_window']:
  opts=W/'invalid.json';opts.write_text(json.dumps({field:'nan'}),encoding='utf-8')
  compare(default[:10],run('invalid-'+field,extra=['--options-file',str(opts),'--limit','10']))
 profile=W/'diagnostic.json';profile.write_text(json.dumps({'sentence_profile':True}),encoding='utf-8')
 diag=run('release-diagnostic',extra=['--options-file',str(profile),'--split','dev','--diagnostic'])
 assert all({'word_graph_ms','poet_call_ms','table_query_ms'}<=x['search_metrics'].keys() for x in diag)
 env=json.loads((OLD/'environment.json').read_text(encoding='utf-8'))
 unchanged={p:sha(Path(p))==v for p,v in env['source_files'].items()}
 assert all(unchanged.values()),unchanged
 existing=json.loads((W/'preexisting-source.json').read_text())
 preserved={p:sha(R/p)==v for p,v in existing.items()}
 assert all(preserved.values()),preserved
 result=dict(dll_sha256=sha(DLL),default1000_exact=True,confirmation500_exact=True,
  legacy200_exact=True,single200_exact=True,invalid_config_safe=True,
  diagnostic_profile_merged=True,live_resources_unchanged=unchanged,
  preexisting_frontend_sources_preserved=preserved)
 (W/'dataset-validation.json').write_text(json.dumps(result,ensure_ascii=False,indent=2),encoding='utf-8')
 print('RELEASE DATASET VALIDATION PASSED',flush=True)
if __name__=='__main__':main()
