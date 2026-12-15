// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Touch HUD composition for the racing profile.
// INCLUDE FRAGMENT: included once, by ge_renderer.cpp, inside namespace nimbus::gecore after Target, Cmd and GeLook. Not a public header.
//
// With touch HUD active, match the main picture's 2D draws after its last
// 3D draw. Side passes and unrecognized overlays can appear between HUD draws.
//   keep  drawn as today;
//   hide  not encoded (the finished scene under it shows: the HUD is drawn after the scene);
//   move  its 2D vertices are changed in the CPU vertex array before the upload: x' = x*scale + dx, y' = y*scale + dy (PSP pixels). Same pipeline,
//         uniforms, textures and scissor.
// A draw whose texture is in no rule (the glow composite, untextured, anything unrecognised) is KEPT in place: fail visible, never fail hidden.
// Off: plan() returns at once, hidden() is false: nothing changes. No pipeline, uniform, sampler or key is created or changed in any case.
struct GeTouchHud {
  bool active = false; size_t tail0 = 0, tail_n = 0; std::vector<uint8_t> act;   // this frame: per closing-run draw: 0 keep, 1 hide, 2 move
  uint64_t frames = 0, hidden_draws = 0, moved_draws = 0, kept_draws = 0, unknown_draws = 0;
  // the group of a draw (-1 = no rule: keep)
  static int group_of(const GeTouchHudParams& P, const Cmd& c, const std::vector<GeVertex>& verts, const std::vector<uint32_t>& indices) {
    if (!c.tsig) return -1;
    const GeHudRule* address_match = nullptr;
    const GeHudRule* content_match = nullptr;
    for (unsigned k = 0; k < P.nrules; k++) {
      const GeHudRule& r = P.rules[k];
      const uint64_t signature = ge_hud_sig(r.addr, r.psm, r.w, r.h, r.bufw);
      if (signature == c.tsig) address_match = &r;
      // Static art can move when the race loads a different number of cars.
      if (r.texels && r.texels == c.hud_texels && uint32_t(signature) == uint32_t(c.tsig)) {
        content_match = &r;
        break;
      }
    }
    const GeHudRule* r = content_match ? content_match : address_match;
    if (!r) return -1;
    if (!r->alt_x) return r->group;
    float x0 = 1e9f, x1 = -1e9f;
    for (uint32_t j = c.first; j < c.first + c.count && j < indices.size(); j++) {
      const float x = verts[indices[j]].pos[0];
      x0 = std::min(x0, x);
      x1 = std::max(x1, x);
    }
    return (x1 >= x0 && (x0 + x1) * 0.5f >= float(r->alt_x)) ? r->alt_group : r->group;
  }
  // before the frame's vertices are uploaded
  void plan(const GeTouchHudParams& P, Target* shown, const std::vector<Cmd>& cmds, std::vector<GeVertex>& verts, const std::vector<uint32_t>& indices) {
    active = false; act.clear(); tail0 = tail_n = 0;
    if (!P.on || !P.rules || !P.nrules) return;
    if (!shown || shown->w < kPspW || shown->h < kPspH || shown->exact) return;
    size_t i = cmds.size();
    while (i > 0) {
      const Cmd& c = cmds[i - 1];
      if (c.kind == Cmd::Draw && c.tgt == shown && !c.thr) break;
      i--;
    }
    if (!i || i == cmds.size()) return;
    tail0 = i; tail_n = cmds.size() - i; act.assign(tail_n, 0); active = true; frames++;
    static const bool all = [] { const char* e = std::getenv("GECORE_TOUCHHUD_ALL"); return e && e[0] == '1'; }();   // dev proof only: hide every textured draw of the run (the glow composite stays)
    std::vector<uint8_t> done;
    for (size_t k = 0; k < tail_n; k++) {
      const Cmd& c = cmds[tail0 + k];
      if (c.kind != Cmd::Draw || c.tgt != shown || !c.thr || c.snap_src) continue;
      if (all && c.tsig) { act[k] = 1; hidden_draws++; continue; }
      const int g = group_of(P, c, verts, indices);
      if (g < 0 || unsigned(g) >= kGeHudGroups) { if (c.tsig) unknown_draws++; kept_draws++; continue; }
      const uint8_t m = P.mode[g];
      if (m == 1) { act[k] = 1; hidden_draws++; continue; }
      if (m != 2) { kept_draws++; continue; }
      act[k] = 2; moved_draws++;
      if (done.empty()) done.assign(verts.size(), 0);
      const float s = P.scale[g], dx = P.dx[g], dy = P.dy[g];
      for (uint32_t j = c.first; j < c.first + c.count && j < indices.size(); j++) { const uint32_t vi = indices[j]; if (vi >= verts.size() || done[vi]) continue; done[vi] = 1;
        GeVertex& v = verts[vi]; v.pos[0] = v.pos[0] * s + dx; v.pos[1] = v.pos[1] * s + dy; }
    }
  }
  bool hidden(size_t i) const { return active && i >= tail0 && i - tail0 < tail_n && act[i - tail0] == 1; }
};
