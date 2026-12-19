"""Bind successful builds/tests and dataset validation to the exact payload."""
import hashlib,json,subprocess,sys
from pathlib import Path
R=Path(__file__).resolve().parents[1]
W=R/'build/sentence-release'
def sha(p):return hashlib.sha256(p.read_bytes()).hexdigest()
def inputs():
 paths=set()
 helper=R/'output/WeaselLanguageProfile.ps1'
 assert sha(helper)==sha(R/'WeaselSetup/WeaselLanguageProfile.ps1'),'Stale language profile helper'
 paths.add(helper)
 for root in [R,R/'librime']:
  names=subprocess.check_output(['git','ls-files','--cached','--others','--exclude-standard'],cwd=root,text=True).splitlines()
  paths.update(root/p for p in names if (root/p).is_file())
 # Vendored plugins and generated public headers are ignored by upstream Git.
 paths.update(p for p in (R/'librime/plugins').rglob('*') if p.is_file() and
              p.suffix in ['.h','.hpp','.c','.cc','.cpp','.txt','.cmake'])
 paths.update((R/'include').glob('rime*.h'))
 paths.update(p for p in (R/'output').rglob('*') if p.is_file() and
              'archives' not in p.relative_to(R/'output').parts and
              p.suffix.lower() in ['.dll','.exe','.yaml','.txt','.bat','.crt','.json','.ocd2','.ocd','.gram','.nsi'])
 return {str(p.relative_to(R)):sha(p) for p in sorted(paths)}
def main():
 manifest=W/'tested-payload.json'
 if sys.argv[1]=='seal':
  for arch in ['x64','Win32']:
   for kind in ['test-run','async-run']:
    assert '100% tests passed' in (W/f'{kind}-{arch}.log').read_text(encoding='utf-8',errors='replace')
  manifest.write_text(json.dumps(dict(files=inputs()),indent=2),encoding='utf-8')
 elif sys.argv[1]=='check':
  assert json.loads(manifest.read_text())['files']==inputs(),'Source/payload changed after tests'
  data=json.loads((W/'dataset-validation.json').read_text())
  assert data['dll_sha256']==sha(R/'output/rime.dll')
  assert all(data[k] for k in ['default1000_exact','confirmation500_exact','legacy200_exact','single200_exact','invalid_config_safe','diagnostic_profile_merged'])
  assert all(data['live_resources_unchanged'].values())
  assert all(data['preexisting_frontend_sources_preserved'].values())
 else:raise ValueError('expected seal/check')
 print('PAYLOAD',sys.argv[1],'PASSED',flush=True)
if __name__=='__main__':main()
