#!/usr/bin/env python3
# Copyright (c) 2026 The Nimbus Project.
# SPDX-License-Identifier: GPL-3.0-only
# Nimbus 2.0 stutter regression gate, level c (GS lane): what a pipeline manifest depends on, as hashes of the renderer sources.
#
# A game's manifest (initial_pipeline_cache.db rows, gecore.bin keys, gscore.bin ids) is only valid for the shader sources and
# pipeline-key layouts it was harvested with. This module computes, from a renderer/base tree:
#   gecore  sha256 of the GE uber shader, the key/register header and its state-to-key code (ge_regs.cpp), the marked key-description region of ge_renderer.cpp,
#           and (2.2 FASTROWS) the per-game exact-row tables and row-key code (ge_fast_rows*.hpp) with the marked row-build region of ge_renderer.cpp:
# row pipelines are boot pipelines, so a row change must stale the boot-set fingerprint or the first-open pass never re-runs
#           for it and a first start compiles them (found 2026-11-16 on d59: GvG stored 28 after an update whose pass predated the row fix)
#   gscore  sha256 of the GS shader header, the boot set definition (gs_boot.hpp) and the marked key-layout / description regions of gs_hw.cpp
#           and (2.4) the per-game flag table kGameGs21 (gs_precompile.hpp, region gscore-gs21): a flag such as kGs21NativeRows changes the set
#   agb     sha256 of the GBA layers' shader sources and their pipeline file
#   aurora  the config version of every cached pipeline type (the renderer drops rows whose version differs: those would be misses)
# Regions are marked in the sources with comment lines "STUTTER-FP-BEGIN <name>" / "STUTTER-FP-END <name>"; a missing or unbalanced
# marker is an error (the gate must not silently hash nothing).
# Per-profile code sections sit between STUTTER-FP-SKIP-BEGIN and STUTTER-FP-SKIP-END
# markers. They are excluded from the shared key and hashed separately. For example,
# SLPS25499 includes its own rows and the matching splices marked yyh-rows.
#   fingerprint.py [RENDERER_BASE_DIR]   prints the fingerprints as JSON
from pathlib import Path
import hashlib, json, os, re, sys

FILES = {
    'gecore': [('graphics/gecore/src/ge_shader.hpp', None), ('graphics/gecore/include/gecore/ge_regs.hpp', None), ('graphics/gecore/src/ge_regs.cpp', None),
               ('graphics/gecore/src/ge_renderer.cpp', 'gecore-key'),
               ('graphics/gecore/include/gecore/ge_fast_rows.hpp', None), ('graphics/gecore/include/gecore/ge_fast_rows_data.hpp', None),
               ('graphics/gecore/src/ge_renderer.cpp', 'gecore-rows')],
    'gscore': [('graphics/gscore/src/gs_hw_wgsl.hpp', None), ('graphics/gscore/include/gscore/gs_boot.hpp', None), ('graphics/gscore/src/gs_hw.cpp', 'gscore-key'),
               ('graphics/gscore/include/gscore/gs_precompile.hpp', 'gscore-gs21')],   # 2.4: the per-game flag table (kGameGs21) decides each game's boot set
    # AOT step 6: the GBA layers (their two shader sources and the file that builds their four pipelines)
    'agb': [('native/sagas/agb_compositor_shader.h', None), ('native/sagas/agb_native_layers_shader.h', None), ('native/sagas/agb_native_layers.cpp', None)],
}
# aurora ShaderType values (gfx/common.hpp) -> the constant holding that type's config version
AURORA_VERSIONS = {0: ('graphics/aurora/lib/gfx/clear.hpp', 'ClearPipelineConfigVersion'),
                   1: ('graphics/aurora/lib/gx/pipeline.hpp', 'GXPipelineConfigVersion'),
                   3: ('graphics/aurora/lib/gfx/gxcore_draw.hpp', 'GXCorePipelineConfigVersion'),
                   4: ('graphics/aurora/lib/gfx/tex_copy_conv.hpp', 'CopyFilterPipelineConfigVersion')}

class FpError(Exception): pass

def region(text, name, path):
    b = [m.end() for m in re.finditer(r'STUTTER-FP-BEGIN ' + re.escape(name) + r'\b[^\n]*\n', text)]
    e = [m.start() for m in re.finditer(r'[^\n]*STUTTER-FP-END ' + re.escape(name) + r'\b', text)]
    if not b or len(b) != len(e): raise FpError(f'{path}: marker STUTTER-FP-BEGIN/END {name}: {len(b)} begin, {len(e)} end')
    parts = []
    for x, y in zip(b, e):
        if y < x: raise FpError(f'{path}: STUTTER-FP-END {name} before its BEGIN')
        parts.append(text[x:y])
    return ''.join(parts)

SKIP = re.compile(r'[^\n]*STUTTER-FP-SKIP-BEGIN ([\w-]+)\b[^\n]*\n(.*?)[^\n]*STUTTER-FP-SKIP-END \1\b[^\n]*\n', re.S)
def skipped(text, path):   # (text without the marked splices, {splice name: [their text]})
    found = {}
    def cut(m): found.setdefault(m.group(1), []).append(m.group(0)); return ''
    out = SKIP.sub(cut, text)
    if 'STUTTER-FP-SKIP-' in out: raise FpError(f'{path}: an unbalanced STUTTER-FP-SKIP marker')
    return out, found

def fingerprints(base):
    out = {}; splices = {}
    for front, items in FILES.items():
        h = hashlib.sha256()
        for rel, name in items:
            p = os.path.join(base, rel)
            if not os.path.isfile(p): raise FpError(f'{rel}: missing')
            t = Path(p).read_text(encoding='utf-8', errors='replace')
            t, found = skipped(t, rel)
            for k, v in found.items(): splices.setdefault(k, []).extend((rel, x) for x in v)
            h.update(rel.encode() + b'\0' + (region(t, name, rel) if name else t).encode() + b'\0')
        out[front] = h.hexdigest()[:16]
    with open(os.path.join(base,'graphics/gecore/include/gecore/ge_bleach_rows.hpp'),'rb') as f:
        out['NPHG00087'] = hashlib.sha256(f.read()).hexdigest()
    h = hashlib.sha256()   # 2.4: SLPS25499 = its rows header + every yyh-rows splice (file name and text), so changing either stales only its records
    with open(os.path.join(base, 'graphics/gscore/include/gscore/gs_yyh_rows.hpp'), 'rb') as f: h.update(f.read())
    if not splices.get('yyh-rows'): raise FpError('graphics/gscore/include/gscore/gs_boot.hpp: no yyh-rows splice (the rows header would hash alone)')
    for rel, x in splices['yyh-rows']: h.update(b'\0' + rel.encode() + b'\0' + x.encode())
    out['SLPS25499'] = h.hexdigest()
    av = {}
    for st, (rel, const) in AURORA_VERSIONS.items():
        t = (Path(base) / rel).read_text(encoding='utf-8', errors='replace')
        m = re.search(r'\b' + const + r'\s*=\s*(\d+)', t)
        if not m: raise FpError(f'{rel}: {const} not found')
        av[str(st)] = int(m.group(1))
    out['aurora_config_versions'] = av
    return out

if __name__ == '__main__':
    base = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..')
    try: print(json.dumps(fingerprints(base), indent=1, sort_keys=True))
    except FpError as e: print(f'STUTTER GATE FAIL (fingerprint): {e}'); sys.exit(1)
