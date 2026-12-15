#!/usr/bin/env python3
# Copyright (c) 2026 The Nimbus Project.
# SPDX-License-Identifier: GPL-3.0-only
"""Check optional Nimbus warm-up profiles against recorded pipeline counts.

The standalone library has no required roster. The explicit release check
validates only entries in profiles/nimbus_profiles.hpp. Fingerprint generation
does not require a recorded session.
"""
from pathlib import Path
import hashlib, json, os, re, subprocess, sys

CONSOLES = {  # console: (header, namespace tail, source roots that must define build_boot_set, registry enum name)
    'GC': ('graphics/gxcore/include/nimbus/gxcore/precompile.hpp', 'gxcore::precompile', ['graphics/gxcore', 'graphics/aurora/lib/gfx'], 'GameCube'),
    'GBA': ('native/sagas/agb_precompile.hpp', 'sagas::agb::precompile', ['native/sagas'], 'GBA'),
    'PSP': ('graphics/gecore/include/gecore/ge_precompile.hpp', 'gecore::precompile', ['graphics/gecore/src', 'native/sagas'], 'PSP'),
    'PS2': ('graphics/gscore/include/gscore/gs_precompile.hpp', 'gscore::precompile', ['graphics/gscore/src', 'native/sagas'], 'PS2'),
}

# Hardware used to capture the bundled reference records.
RECORD_ADAPTERS = ('Intel(R) Arc(tm) Graphics (MTL)', 'NVIDIA GeForce RTX 5070')

def record_adapter_ok(adapter):
    return isinstance(adapter, str) and adapter in RECORD_ADAPTERS

# The fingerprint.py entries a console's boot record depends on (an entry fingerprint.py does not have yet counts as null).
CONSOLE_FP = {'GC': ['gxcore', 'aurora_config_versions'], 'GBA': ['agb'], 'PSP': ['gecore'], 'PS2': ['gscore']}

def read(p):
    try: return Path(p).read_text(encoding='utf-8', errors='replace')
    except OSError: return None

def strip_comments(s):
    s = re.sub(r'/\*.*?\*/', '', s, flags=re.S)
    return '\n'.join(l.split('//')[0] for l in s.split('\n'))

def console_state(base, key):
    header, ns, roots, _ = CONSOLES[key]
    src = read(os.path.join(base, header))
    st = {'header': header, 'problems': []}
    if src is None: st['problems'].append(f'{header} is missing'); return st
    code = strip_comments(src)
    m = re.search(r'kBootSetImplemented\s*=\s*(true|false)', code)
    p = re.search(r'kBootPipelines\s*=\s*(\d+)', code)
    q = re.search(r'kBootShaderModules\s*=\s*(\d+)', code)
    st['implemented'] = bool(m and m.group(1) == 'true')
    st['pipelines'] = int(p.group(1)) if p else 0
    st['modules'] = int(q.group(1)) if q else 0
    if not st['implemented']: st['problems'].append(f'{header}: kBootSetImplemented is false (no boot precompile implementation)')
    if st['pipelines'] == 0: st['problems'].append(f'{header}: kBootPipelines is 0 (stub / empty table)')
    if st['modules'] == 0: st['problems'].append(f'{header}: kBootShaderModules is 0 (stub / empty table)')
    # a DEFINITION of build_boot_set in the core's sources: `... precompile::build_boot_set(void* x) {` or inside the namespace
    defined = False
    for r in roots:
        for root, dirs, files in os.walk(os.path.join(base, r)):
            dirs[:] = [d for d in dirs if d not in ('build', 'extern', 'tests')]
            for f in files:
                if not f.endswith(('.cpp', '.cc', '.hpp', '.h', '.inc')) or '.bak' in f: continue
                c = read(os.path.join(root, f))
                if not c or 'build_boot_set' not in c: continue
                c = strip_comments(c)
                tail = ns.split('::')[0]
                if re.search(r'\bbuild_boot_set\s*\(\s*void\s*\*\s*\w*\s*\)\s*\{', c) and tail in c: defined = True
    st['defined'] = defined
    if not defined: st['problems'].append(f'no definition of {ns}::build_boot_set in {", ".join(roots)} (declared only)')
    return st

def ps2_game_choices(base):
    """gscore/gs_precompile.hpp kGameChoices: {game id: stencil rule name as the boot record spells it}; None = the table is not there"""
    src = read(os.path.join(base, CONSOLES['PS2'][0]))
    if src is None: return None
    m = re.search(r'kGameChoices\[\]\s*=\s*\{(.*?)\n\};', strip_comments(src), re.S)
    if not m: return None
    names = {'Keep': 'keep', 'Live': 'live', 'LiveBuffer': 'live-buffer'}
    return {g: names.get(r) for g, r in re.findall(r'\{\s*"([A-Z0-9]+)"\s*,\s*StencilRule::(\w+)\s*\}', m.group(1))}

def registry_rows(base):
    src = read(os.path.join(base, 'profiles/nimbus_profiles.hpp'))
    if src is None: return None
    code = strip_comments(src)
    return re.findall(r'\{\s*"([A-Za-z0-9_-]+)"\s*,\s*"[^"]*"\s*,\s*Console::(\w+)\s*\}', code)

def fingerprints(base):
    fp = os.path.join(base, 'tests', 'stutter_gate', 'fingerprint.py')
    try:
        out = subprocess.run([sys.executable, fp, base], capture_output=True, text=True, timeout=120)
        if out.returncode != 0: return None
        return json.loads(out.stdout)
    except Exception:
        return None

PER_GAME_FP = {'NPHG00087': 'PSP', 'SLPS25499': 'PS2'}   # a game whose own rows have their own fingerprint key (fingerprint.py): its console's + that key
def console_fingerprint(fp, key):   # the boot record stores this value as "fingerprint"
    if fp is None: return None
    if key in PER_GAME_FP:   # 2.3 NPHG00087 (Bleach); 2.4 SLPS25499 (gscore/gs_yyh_rows.hpp)
        return hashlib.sha256((console_fingerprint(fp, PER_GAME_FP[key]) + ':' + fp[key]).encode()).hexdigest()
    return hashlib.sha256(json.dumps({k: fp.get(k) for k in CONSOLE_FP[key]}, sort_keys=True).encode()).hexdigest()

def dawn_identity(d, memo):
    """sha256 of the Dawn library inside the package folder d (the cache keys of every pipeline depend on the Dawn build); memo: a small
    file remembering (path, size, mtime) -> sha256 so the 40 to 60 MB library is not hashed again on every build"""
    libs = []
    for root, _, files in os.walk(d):
        libs += [os.path.join(root, f) for f in files if f in ('libwebgpu_dawn.a', 'libwebgpu_dawn.so', 'webgpu_dawn.dll')]
    if not libs: return None
    lib = sorted(libs)[0]; st = os.stat(lib); tag = f'{lib}|{st.st_size}|{st.st_mtime_ns}'
    try:
        m = json.loads(read(memo) or '{}')
        if m.get('tag') == tag and len(m.get('sha256', '')) == 64: return m['sha256']
    except ValueError: pass
    h = hashlib.sha256()
    with open(lib, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''): h.update(b)
    try:
        with open(memo, 'w') as f: json.dump({'tag': tag, 'sha256': h.hexdigest()}, f)
    except OSError: pass
    return h.hexdigest()

def emit_header(base, path, dawn_dir):
    """the boot-set fingerprint of THIS renderer build as a C header: every console's key fingerprint + the Dawn library. The renderer
    writes it into the first-open marker (precompiled.json) and compares it: another renderer or Dawn build = the pass is due again."""
    fp = fingerprints(base)
    if fp is None: print('the key fingerprint of the tree could not be computed (tests/stutter_gate/fingerprint.py)'); return 1
    dawn = dawn_identity(dawn_dir, path + '.dawn.json') if dawn_dir else None
    if dawn_dir and dawn is None: print(f'no Dawn library found under {dawn_dir}'); return 1
    parts = {k: console_fingerprint(fp, k) for k in sorted(CONSOLE_FP)}; parts['dawn'] = dawn or ''
    v = hashlib.sha256(json.dumps(parts, sort_keys=True).encode()).hexdigest()
    text = ('// Generated by tests/precompile_gate/verify_precompile.py --emit-header at build time. Do not edit.\n'
            '// sha256 over the key fingerprints of the four consoles\' boot sets and the Dawn library this renderer is linked with.\n'
            '#pragma once\n#define NIMBUS_BOOT_SET_FINGERPRINT "' + v + '"\n')
    text += '#define NIMBUS_BLEACH_BOOT_FINGERPRINT "' + console_fingerprint(fp,'NPHG00087') + '"\n'
    text += '#define NIMBUS_YYH_BOOT_FINGERPRINT "' + console_fingerprint(fp,'SLPS25499') + '"\n'   # 2.4
    if read(path) != text:
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'w') as f: f.write(text)
    return 0

def declared_counts(base, states, gid, key):
    """(pipelines, shader modules) a game's boot record must carry: its console's reference set, or the game's own declared set."""
    st = states[key]; want_pipelines = st.get('pipelines'); want_modules = st.get('modules')
    if key == 'PSP' and gid in ('NPJH50107','NPHG00087'):   # FASTROWS (3.7): per-game exact-row pipelines (ge_precompile.hpp kBootPipelinesNPJH50107)
        m61 = re.search(rf'kBootPipelines{gid}\s*=\s*(\d+)', read(os.path.join(base, states['PSP']['header'])) or '')
        want_pipelines = int(m61.group(1)) if m61 else -1
    if key == 'PS2' and gid == 'SLPS25499':   # 2.4: its own set (rowset 3), declared in gscore/gs_yyh_rows.hpp
        yyh = read(os.path.join(base, 'graphics/gscore/include/gscore/gs_yyh_rows.hpp')) or ''
        m24 = re.search(r'kBootPipelinesSLPS25499\s*=\s*(\d+)', yyh)
        want_pipelines = int(m24.group(1)) if m24 else -1
        m24m = re.search(r'kBootShaderModulesSLPS25499\s*=\s*(\d+)', yyh)   # 2.4: its own module count (Change #1: no stencil)
        want_modules = int(m24m.group(1)) if m24m else -1
    return want_pipelines, want_modules

def main():
    args = sys.argv[1:]
    if len(args) >= 3 and args[1] == '--emit-header' and os.path.isdir(args[0]):
        dawn = args[4] if len(args) == 5 and args[3] == '--dawn-dir' else None
        return emit_header(os.path.abspath(args[0]), os.path.abspath(args[2]), dawn)
    if len(args) == 3 and args[1] == '--fingerprint' and args[2] in (*CONSOLE_FP, *PER_GAME_FP) and os.path.isdir(args[0]):
        v = console_fingerprint(fingerprints(os.path.abspath(args[0])), args[2])
        if v is None: print('the key fingerprint of the tree could not be computed (tests/stutter_gate/fingerprint.py)'); return 1
        print(v); return 0
    if len(args) != 1 or not os.path.isdir(args[0]): print('usage: verify_precompile.py RENDERER_BASE_DIR'); return 2
    base = os.path.abspath(args[0])
    fails = []
    rows = registry_rows(base)
    if rows is None:
        print('AOT PRECOMPILE GATE FAIL: profiles/nimbus_profiles.hpp is missing'); return 1
    if not rows:
        print("No optional startup profiles found in profiles/nimbus_profiles.hpp")
        return 1
    ids = [r[0] for r in rows]
    if len(ids) != len(set(ids)):
        fails.append("duplicate profile ID")
    enum_to_key = {v[3]: k for k, v in CONSOLES.items()}
    states = {k: console_state(base, k) for k in CONSOLES}
    fp_now = fingerprints(base)
    checked = 0
    exempt_ids = []
    for gid, enum in rows:
        key = enum_to_key.get(enum)
        if key is None: fails.append(f'{gid}: unknown console {enum}'); continue
        if key == "GC" and not states[key].get("implemented"):
            exempt_ids.append(gid)
            continue
        checked += 1
        st = states[key]
        for p in st['problems']: fails.append(f'{gid} ({key}): {p}')
        rec_path = os.path.join(base, 'precompile', gid, 'boot-set.json')
        rec = read(rec_path)
        if rec is None:
            fails.append(f'{gid} ({key}): no verified boot record precompile/{gid}/boot-set.json'); continue
        try: r = json.loads(rec)
        except ValueError: fails.append(f'{gid} ({key}): precompile/{gid}/boot-set.json is not valid JSON'); continue
        if r.get('format') != 'nimbus.boot-set.v1' or r.get('game') != gid or r.get('console') != key: fails.append(f'{gid} ({key}): boot record has the wrong format, console or profile ID')
        if not record_adapter_ok(r.get('adapter')):
            fails.append(f'{gid} ({key}): boot record was made on {r.get("adapter")!r}, outside the reference adapter list ({" / ".join(RECORD_ADAPTERS)})')
        want_pipelines, want_modules = declared_counts(base, states, gid, key)
        if r.get('pipelines') != want_pipelines or r.get('shader_modules') != want_modules or not r.get('pipelines'):
            fails.append(f'{gid} ({key}): boot record counts ({r.get("pipelines")} pipelines, {r.get("shader_modules")} modules) differ from the declared ({want_pipelines}, {want_modules})')
        if r.get('locked') is not True or r.get('creations_after_lock') != 0:
            fails.append(f'{gid} ({key}): boot record does not show the lock with zero creations after it')
        if key == 'PS2':   # the game's own choices are data in its boot set (per game, no global default)
            ch = ps2_game_choices(base)
            if ch is None or not ch.get(gid): fails.append(f'{gid} (PS2): no explicit reference stencil choice in gscore/gs_precompile.hpp')
            elif r.get('stencil_rule') != ch[gid]: fails.append(f'{gid} (PS2): boot record stencil_rule {r.get("stencil_rule")!r} is not the game\'s choice in kGameChoices ({ch[gid]!r})')
        if fp_now is None: fails.append(f'{gid} ({key}): the key fingerprint of the tree could not be computed (tests/stutter_gate/fingerprint.py)')
        elif r.get('fingerprint') != console_fingerprint(fp_now, gid if gid in PER_GAME_FP else key): fails.append(f'{gid} ({key}): boot record is STALE (its key fingerprint is not the tree\'s for this console)')
    if fails:
        print(f'AOT PRECOMPILE GATE FAIL: {len(fails)} problem(s); every locked game needs a complete boot precompile set:')
        for f in fails: print('  ' + f)
        return 1
    if exempt_ids:
        print(f"On-demand GX profiles: {', '.join(exempt_ids)}")
    print(f"Verified {checked} optional startup records for {len(rows)} listed profiles")
    return 0

if __name__ == '__main__': sys.exit(main())
