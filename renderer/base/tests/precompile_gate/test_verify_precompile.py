#!/usr/bin/env python3
# Copyright (c) 2026 The Nimbus Project.
# SPDX-License-Identifier: GPL-3.0-only
# the AOT precompile gate's own tests for the per-game PS2 flags (Change #1).
#   1. A game's kGameGs21 flags are part of the PS2 boot fingerprint: flipping one changes the PS2 key (every PS2 record goes stale)
#      and, for SLPS25499, its own key too. Before 2.4 a flag such as kGs21NativeRows changed a game's boot set (no stencil) while
#      every fingerprint stayed the same, so the gate passed a stale record.
#   2. SLPS25499's record is checked against its OWN declared counts (gs_yyh_rows.hpp: 284 pipelines, 4 shader modules with
#      kGs21NativeRows); the record it had before (275 / 5) fails.
#   3. The other four PS2 games keep the shared reference counts (gs_precompile.hpp kBootPipelines / kBootShaderModules: 93 / 5).
# Offline: reads this tree, writes only to a temporary folder.   python3 -I test_verify_precompile.py [RENDERER_BASE_DIR]
from pathlib import Path
import os, re, shutil, sys, tempfile, unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import verify_precompile as vp   # noqa: E402
sys.path.insert(0, os.path.join(HERE, '..', 'stutter_gate'))
import fingerprint as fpmod   # noqa: E402

BASE = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 and os.path.isdir(sys.argv[1]) else os.path.abspath(os.path.join(HERE, '..', '..'))
PRECOMPILE = 'graphics/gscore/include/gscore/gs_precompile.hpp'
OTHER_PS2 = ('SLUS21842', 'SLUS21442', 'SLUS21678', 'SLES55605')


def copy_fingerprint_inputs(dst):
    """The files tests/stutter_gate/fingerprint.py reads, copied into dst (so a test may edit one)."""
    rels = {rel for items in fpmod.FILES.values() for rel, _ in items}
    rels |= {rel for rel, _ in fpmod.AURORA_VERSIONS.values()}
    rels |= {'graphics/gecore/include/gecore/ge_bleach_rows.hpp', 'graphics/gscore/include/gscore/gs_yyh_rows.hpp', PRECOMPILE}   # (the flag table always: a test edits it)
    for rel in rels:
        os.makedirs(os.path.dirname(os.path.join(dst, rel)), exist_ok=True)
        shutil.copyfile(os.path.join(BASE, rel), os.path.join(dst, rel))


def edit_game_flags(base, gid, change):
    p = Path(base) / PRECOMPILE
    text = p.read_text(encoding='utf-8')
    line = re.search(r'^\s*\{"' + gid + r'", uint32_t\([^\n]*$', text, re.M)
    assert line, f'{gid}: no kGameGs21 row'
    new = change(line.group(0)); assert new != line.group(0), f'{gid}: the edit changed nothing'
    p.write_text(text.replace(line.group(0), new), encoding='utf-8')


class GameFlagsInFingerprint(unittest.TestCase):
    def keys(self, base):
        fp = fpmod.fingerprints(base)
        return vp.console_fingerprint(fp, 'PS2'), vp.console_fingerprint(fp, 'SLPS25499')

    def test_yyh_flag_flip_stales_ps2_and_yyh(self):
        with tempfile.TemporaryDirectory() as d:
            copy_fingerprint_inputs(d); ps2, yyh = self.keys(d)
            self.assertEqual((ps2, yyh), self.keys(BASE), 'the copied inputs give the tree\'s own fingerprints')
            edit_game_flags(d, 'SLPS25499', lambda l: l.replace(' | kGs21NativeRows', '') if 'kGs21NativeRows' in l else l.replace('kGs21Merge', 'kGs21Merge | kGs21NativeRows', 1))
            ps2b, yyhb = self.keys(d)
            self.assertNotEqual(ps2, ps2b, 'flipping kGs21NativeRows for SLPS25499 changes the PS2 key')
            self.assertNotEqual(yyh, yyhb, 'and SLPS25499\'s own key (it contains the PS2 key)')

    def test_other_game_flag_flip_stales_ps2(self):
        with tempfile.TemporaryDirectory() as d:
            copy_fingerprint_inputs(d); ps2, _ = self.keys(d)
            edit_game_flags(d, 'SLES55605', lambda l: l.replace(' | kGs22NativeGlow', ''))
            self.assertNotEqual(ps2, self.keys(d)[0], 'flipping a flag of another PS2 game (UN5 kGs22NativeGlow) changes the PS2 key')

    def test_comment_outside_region_keeps_fingerprint(self):
        with tempfile.TemporaryDirectory() as d:
            copy_fingerprint_inputs(d); before = self.keys(d)
            with (Path(d) / PRECOMPILE).open('a', encoding='utf-8') as f:
                f.write('\n// a comment after the table region\n')
            self.assertEqual(before, self.keys(d), 'text outside the gscore-gs21 region does not move the fingerprint')


class PerGameCounts(unittest.TestCase):
    def setUp(self):
        self.states = {k: vp.console_state(BASE, k) for k in vp.CONSOLES}

    def test_yyh_declares_its_own_counts(self):
        self.assertEqual(vp.declared_counts(BASE, self.states, 'SLPS25499', 'PS2'), (284, 4))

    def test_wrong_yyh_count_fails(self):
        want = vp.declared_counts(BASE, self.states, 'SLPS25499', 'PS2')
        for rec in ((275, 5), (284, 5), (275, 4)):   # the pre-Change #1 record, and each count alone wrong
            self.assertNotEqual(rec, want, f'a SLPS25499 record with {rec} must fail the count check')

    def test_other_ps2_games_keep_shared_counts(self):
        shared = (self.states['PS2'].get('pipelines'), self.states['PS2'].get('modules'))
        self.assertEqual(shared, (93, 5), 'the shared PS2 reference set is unchanged')
        for gid in OTHER_PS2:
            self.assertEqual(vp.declared_counts(BASE, self.states, gid, 'PS2'), shared, gid)


if __name__ == '__main__':
    unittest.main(argv=[sys.argv[0]], verbosity=2)
