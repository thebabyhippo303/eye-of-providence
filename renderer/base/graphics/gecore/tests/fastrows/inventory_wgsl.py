# Copyright (c) 2026 The Nimbus Project.
# SPDX-License-Identifier: GPL-3.0-only
from pathlib import Path
import re,json,hashlib
p=Path(__file__).resolve().parent;root=Path(__file__).resolve().parents[2]/'src'
known={
'u':set('world view proj texm bones vp_scale vp_center tgt uvparam texinfo rtrect mat_amb mat_dif mat_spe mat_emi amb_light lpos ldir latt lspot lamb ldif lspe fog fog_color env fix misc atest ctest flags lights envmap rmw rmw2 extra'.split()),
'r':set('tgt tgt2 tex tex2 cmode ink xtra clut'.split()),'sp':{'bit','psm'},'b':{'o','r'},'L':set('rect p0 p1 p2 inset p3'.split()),'rect':{'xy','zw'}}
selectors={('u','flags'):'draw words1-4/all feature flags,bone count,tfn,projection source',('u','lights'):'draw words5-8/light enable,type,computation',('u','envmap'):'draw words9-11/env indices,CMAT'}
scalar={('u','atest','x'):'draw word12/alpha comparison function',('u','ctest','x'):'draw word13/colour comparison function',('u','rmw','x'):'draw word14/factor,op,logic,keep selectors',('u','rmw2','y'):'draw word15/targetPSM',('u','extra','w'):'draw word16/all alpha,projection,shadow,style,padded-filter mode bits',('u','rmw','w'):'draw word21/protectedRGBbits',('u','rmw2','x'):'draw word22/protectedAlphabits',('r','tgt','z'):'reinterpret targetPSM',('r','tgt','w'):'reinterpret targetscale',('r','tgt2','z'):'reinterpret outscale',('r','tgt2','w'):'reinterpret scenescale/stroke enabled',('r','tex','z'):'reinterpret sourcePSM',('r','tex','w'):'reinterpret swizzle',('r','tex2','z'):'reinterpret CLUTentrycount',('r','tex2','w'):'reinterpret CLUTPSM'}
rx=re.compile(r'\b(u|r|sp|b|L|rect)\.([A-Za-z_]\w*)(?:\.([xyzwrgba]{1,4}))?')
rows={};conditions=[];sources={}
for name in ['ge_shader.hpp','ge_look_wgsl.hpp']:
 f=root/name;text=f.read_text();sources[name]=hashlib.sha256(f.read_bytes()).hexdigest()
 module=None
 for lineno,line in enumerate(text.splitlines(),1):
  declaration=re.search(r'const char\* (k\w+) = R',line)
  if declaration:module=declaration.group(1)
  allowed={'kGeWgsl':{'u'},'kGeDualWgsl':{'u'},'kGeReinterpretWgsl':{'r'},'kGeStencilSyncWgsl':{'sp'},'kGeScaleBlitWgsl':{'b'},'kGeBlitWgsl':{'rect'},'kGeLookWgsl':{'L'}}.get(module,set())
  line=line.split('//',1)[0]
  matches=[m for m in rx.finditer(line) if m.group(1) in allowed]
  if matches and any(x in line for x in ['if ','if(','switch ','select(','for ']):conditions.append({'file':name,'line':lineno,'code':line.strip()})
  for m in matches:
   owner,member,component=m.groups();assert member in known[owner],('UNREVIEWED UNIFORM',name,lineno,m.group())
   mode='numeric';rule='per-draw numeric/data value; preserve current math'
   if (owner,member) in selectors:mode='selector';rule=selectors[(owner,member)]
   if (owner,member,component) in scalar:mode='selector';rule=scalar[(owner,member,component)]
   if owner=='sp':mode='selector';rule='sync full bit/format exact family'
   if owner=='r' and member=='cmode':mode='selector';rule='reinterpret complete addressing/guest/aligned/stroke/ink word'
   if owner=='u' and member=='rtrect' and component=='zw':mode='mixed';rule='sign bits are draw word18/wrap; magnitude remains numeric'
   if owner=='u' and member=='misc' and component=='w':mode='development-debug-selector';rule='actual pipeline DBG and draw word20 debugclass; no debug row qualifies product coverage'
   if owner=='L' and member=='p0' and component=='x':mode='mixed';rule='fold bloom positive/disabled selector; numeric strength retained'
   if owner=='L' and member=='p2' and component=='x':mode='mixed';rule='fold speed enabled/disabled selector; numeric strength and pixel threshold retained'
   if owner=='u' and member=='extra' and component=='y':rule='the scale; in shade() also a run-time test (finer than 1x) before inside_piece(), folded in no row'
   if owner=='b' and member=='r' and component=='z':mode='selector';rule='scale blit of a kept copy: the middle of each new pixel; read at run time, its program has no rows'
   key=(name,m.group());item=rows.setdefault(key,{'file':name,'access':m.group(),'classification':mode,'contract':rule,'lines':[]});item['lines'].append(lineno)
out={'status':'SOURCE AUDIT ONLY. No shader folding or coverage pass claimed. Any source hash change requires renewed selector review.','sources':sources,'shape_words':32,'shape_hex_digits':256,'identity_bytes':16,'uniform_accesses':list(rows.values()),'uniform_condition_lines':conditions,'external_actual_binding_selectors':['texture route: only actual ready resident pack bound =>3','native sampler key','physical routewrap sign bits','actual Main/Dual/RMW/alpha/utility program and finalized key','physical adapter/device capabilities and class','postlook bloom/speed positivity derived from finalized UBO'],'numeric_predicates_preserved':['actual pixel alpha/colour/depth comparison result','light ndl/distance and geometric normal nonzero','coordinate bounds/clip/CLUT index bounds','per-pixel AA contrast, speed mask and inset membership','sampled alpha/UV debug display (development only)','marks of a 2D piece, only finer than 1x (inside_piece)'],'review_limit':'The inventory covers current source reads; integrated override wiring and compiler folding still require CPU/GPU differential tests.'}
(p/'wgsl-selector-inventory.json').write_text(json.dumps(out,indent=2)+'\n');print('inventoried',len(rows),'uniform accesses and',len(conditions),'conditional source lines; no compilation')