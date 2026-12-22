#!/usr/bin/env python3
# Copyright (c) 2026 The Nimbus Project.
# SPDX-License-Identifier: GPL-3.0-only
"""Check a reviewed selector snapshot without regenerating or blessing it."""
from pathlib import Path
import hashlib,json
P=Path(__file__).resolve().parent
ROOT=Path(__file__).resolve().parents[2]/'src'
def audit_matches(data,expected):return hashlib.sha256(data).hexdigest()==expected

def main():
 snapshot=json.loads((P/'wgsl-selector-inventory.json').read_text());checks=0
 for name,expected in snapshot['sources'].items():
  data=(ROOT/name).read_bytes();assert audit_matches(data,expected),('STALE selector review',name);checks+=1
  assert not audit_matches(data+b'\n// changed state branch\n',expected);checks+=1
  assert not audit_matches(data.replace(b'var<uniform>',b'var<uniform> /* changed selector wiring */',1),expected);checks+=1
  assert not audit_matches(data.replace(b'if (',b'if (true || ',1),expected);checks+=1
 assert snapshot['shape_words']==32 and snapshot['shape_hex_digits']==32*8 and snapshot['identity_bytes']==16;checks+=1
 accesses=snapshot['uniform_accesses'];assert len(accesses)==120;checks+=1
 for access in accesses:
  assert access['classification'] in {'selector','numeric','mixed','development-debug-selector'};checks+=1
  assert access['contract'] and access['lines'];checks+=1
 # Every state-driven current draw selector has an explicit reviewed mapping.
 names={x['access'] for x in accesses if x['classification'] in {'selector','mixed','development-debug-selector'}}
 wanted={'u.flags.x','u.flags.y','u.flags.z','u.flags.w','u.lights','u.envmap.x','u.envmap.y','u.envmap.z','u.atest.x','u.ctest.x','u.rmw.x','u.rmw.w','u.rmw2.x','u.rmw2.y','u.extra.w','u.rtrect.zw','u.misc.w','b.r.z','sp.bit','sp.psm','r.tgt.z','r.tgt.w','r.tgt2.z','r.tgt2.w','r.tex.z','r.tex.w','r.tex2.z','r.tex2.w','r.cmode.x','r.cmode.y','r.cmode.z','r.cmode.w','L.p0.x','L.p2.x'}
 assert wanted<=names,sorted(wanted-names);checks+=len(wanted)
 result={'checks':checks,'failures':0,'source_uniform_accesses':len(accesses),'conditional_lines':len(snapshot['uniform_condition_lines']),'scope':'Reviewed source inventory only; no integrated shader/coverage proof'}
 print(json.dumps(result,indent=2))
if __name__=='__main__':main()