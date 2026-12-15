#!/usr/bin/env python3
# Copyright (c) 2026 The Nimbus Project.
# SPDX-License-Identifier: GPL-3.0-only
# Nimbus 2.0 stutter regression gate, level a2 (GS lane): no pipeline-creation site may bypass the counter.
#
# Every call that can create a GPU pipeline in the shared renderer must be visible to nimbus/pipeline_events.hpp (the
# "[pipes] MID-GAME ..." report, the zero-miss gate and the session JSON). This scan finds every such call in the
# renderer sources and fails when one is neither wrapped by the counter on its own statement (a `pipes::` call on the
# call's own statement: timed / Scope / created) nor annotated with a reason on the line or the line before:
#     // pipes-counted-by: <the counting caller and why>
# The annotation is for builders that are only ever reached through a counted caller (the aurora pipeline cache's
# build_counted). A new site that is neither fails the gate, so a creation cannot hide.
#
# AOT: the same rule for SHADER MODULES. Every CreateShaderModule call must go through
# nimbus::pipes::timed_module on its own statement (the boot lock aborts on a creation after boot; a call that bypasses the wrapper
# could compile during play unseen). No annotation escape for shader modules.
#
#   pipeline_sites.py [RENDERER_BASE_DIR] [--list]      exit 0 = every site counted, 1 = uncounted sites (listed), 2 = usage
import os, re, sys

CALLS = re.compile(r'\b(?:CreateRenderPipeline(?:Async)?|CreateComputePipeline(?:Async)?|wgpuDeviceCreate(?:Render|Compute)Pipeline(?:Async)?'
                   r'|ImGui_ImplWGPU_NewFrame|ImGui_ImplWGPU_CreateDeviceObjects)\s*\(')
EXTS = ('.cpp', '.cc', '.c', '.hpp', '.h', '.inl')
SKIP_DIRS = {'build', 'extern', 'third_party', '.git', 'tests'}
# The counter's own header documents the call in comments; the scan ignores comment-only lines anywhere.
COUNTED = re.compile(r'pipes::(?:timed\s*\(|Scope\b|created\s*\()')   # a counting call, not pipes::now_ns()
MODULE_CALLS = re.compile(r'\b(?:CreateShaderModule|wgpuDeviceCreateShaderModule)\s*\(')   # AOT: shader modules
MODULE_COUNTED = re.compile(r'pipes::timed_module\s*\(')
COMMENT = re.compile(r'^\s*(//|\*|/\*)')

def scan(base, calls=CALLS, counted=COUNTED, annotation='pipes-counted-by:'):
    found, bad = [], []
    for root, dirs, files in os.walk(base):
        dirs[:] = sorted(d for d in dirs if d not in SKIP_DIRS and not d.startswith('build'))
        for f in sorted(files):
            if not f.endswith(EXTS) or '.bak' in f: continue
            p = os.path.join(root, f)
            try: lines = open(p, encoding='utf-8', errors='replace').read().split('\n')
            except OSError: continue
            for i, l in enumerate(lines):
                if not calls.search(l) or COMMENT.match(l): continue
                code = l.split('//')[0]
                if not calls.search(code): continue   # only mentioned in a trailing comment
                # the call's own statement: this line plus earlier lines that continue it (no ';', '{' or '}' at their end), up to 3; code only
                # (a comment naming pipes::created is not a count, and a counted call on the previous statement does not cover this one)
                j = i
                while j > 0 and i - j < 3:
                    pc = lines[j - 1].split('//')[0].rstrip()
                    if not pc or pc.endswith((';', '{', '}')): break
                    j -= 1
                ctx = '\n'.join(x.split('//')[0] for x in lines[j:i + 1])
                prev = lines[i - 1] if i else ''
                why = 'counter' if counted.search(ctx) else 'annotated' if (annotation and (annotation in l or annotation in prev)) else None
                rel = os.path.relpath(p, base)
                found.append((rel, i + 1, why))
                if why is None: bad.append((rel, i + 1, l.strip()[:160]))
    return found, bad

def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    base = args[0] if args else os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..')
    if not os.path.isdir(base): print(f'usage: {sys.argv[0]} [RENDERER_BASE_DIR] [--list]'); return 2
    found, bad = scan(base)
    mfound, mbad = scan(base, MODULE_CALLS, MODULE_COUNTED, None)   # AOT: shader modules, wrapper only
    if '--list' in sys.argv:
        for rel, n, why in found: print(f'{why or "UNCOUNTED":9s} {rel}:{n}')
        for rel, n, why in mfound: print(f'{"module" if why else "UNROUTED":9s} {rel}:{n}')
    n_c = sum(1 for _, _, w in found if w == 'counter'); n_a = sum(1 for _, _, w in found if w == 'annotated')
    if bad:
        print(f'STUTTER GATE FAIL (pipeline sites): {len(bad)} pipeline-creation call(s) bypass the counter (nimbus/pipeline_events.hpp):')
        for rel, n, l in bad: print(f'  {rel}:{n}: {l}')
        print('Wrap the call in nimbus::pipes::timed/Scope/created, or, if a counted caller is the only way in, add "// pipes-counted-by: <caller>".')
        return 1
    if mbad:
        print(f'STUTTER GATE FAIL (shader-module sites): {len(mbad)} CreateShaderModule call(s) bypass the boot lock (nimbus/pipeline_events.hpp):')
        for rel, n, l in mbad: print(f'  {rel}:{n}: {l}')
        print('Wrap the call: nimbus::pipes::timed_module(front, "label", [&] { return dev.CreateShaderModule(&md); }). There is no annotation escape.')
        return 1
    print(f'STUTTER GATE PASS (shader-module sites): {len(mfound)} creation calls, all through nimbus::pipes::timed_module')
    print(f'STUTTER GATE PASS (pipeline sites): {len(found)} creation calls, {n_c} counted at the call, {n_a} reached only through a counted caller')
    return 0

if __name__ == '__main__': sys.exit(main())
