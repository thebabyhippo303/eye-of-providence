// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Shared controls for the renderer. The palette, star and eye come from
// the startup scene. All text uses the existing regular and bold faces.
#include "providence_art.hpp"
#include <imgui.h>
#include <imgui_internal.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include <cctype>
namespace nimbus::sagas::nui {
#include "nimbus_ui_font.inc"

// Controls take 0xRRGGBB, the draw list takes packed ImGui color.
constexpr unsigned rgb(ImU32 c) {
  return (((c >> IM_COL32_R_SHIFT) & 255) << 16) |
         (((c >> IM_COL32_G_SHIFT) & 255) << 8) | ((c >> IM_COL32_B_SHIFT) & 255);
}
constexpr unsigned kBg0 = rgb(eop::art::night), kGold = rgb(eop::art::gold),
                   kMint = rgb(eop::art::mint), kIvory = rgb(eop::art::ivory);
constexpr unsigned kBg1 = 0x161C3B, kDeep = 0x080D23, kSurf = 0x131B39, kSurf2 = 0x212F50,
                   kLine = 0x384468, kText = 0xF0F3FC, kText2 = 0xB8C3DF, kText3 = 0x9AA9CA;
constexpr unsigned kGreen = kMint, kRed = 0xFF978F, kInk = kBg0, kOff = 0x394665,
                   kDangerLine = 0x955D6F, kDangerText = 0xFFACAA,
                   kDim = 0x02051A, kPrimaryHot = 0xB7FFF0, kTeal = 0x52C6C2,
                   kPadA = kMint, kPadB = kRed, kPadX = 0x96C8FF, kPadY = kGold;
constexpr float kDimAlpha = .74f;
inline ImU32 C(unsigned rgb, float a = 1.f) { return IM_COL32((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255, int(std::clamp(a, 0.f, 1.f) * 255.f + 0.5f)); }
inline ImVec4 V(unsigned rgb, float a = 1.f) { return ImVec4(((rgb >> 16) & 255) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f, a); }
// --- state ------------------------------------------------------------------------------------------------------------------------
enum Face { kReg = 0, kBold = 1 };
struct Bake { float px; ImFont* f; };
struct State {
  std::vector<Bake> face[2];
  float s = 1.f;            // pixels per dp this frame
  bool touch = false;       // finger-sized targets (Android; NIMBUS_UI_TOUCH=1 lays a desktop window out the same way for stills)
  float density = 1.f;      // device pixels per Android dp (touch targets: 48 dp)
  bool pad = false;         // the last navigation input came from a controller (hint glyphs, the hint bar on touch)
  float colx = 0, colw = 0; // the content column of the page being drawn (window coordinates / width)
};
inline State& S() { static State s; return s; }
inline float U(float dp) { return dp * S().s; }
// Scale from the native framebuffer. The page layout collapses the rail
// before a large text preference would crowd the value column.
inline float pick_scale(ImVec2 display, int menu_scale_percent) {
  const float s = std::min(display.y / 540.f, display.x / 900.f) * float(std::clamp(menu_scale_percent, 50, 250)) / 100.f;
  return std::max(s, 0.6f);
}
inline float menu_scale(ImVec2 d,int percent) {
  return std::min(pick_scale(d,percent),std::min(d.x/488.f,d.y/265.f));
}
// 48 dp in pixels on a touch screen; 0 where there is no touch.
inline float min_touch() { return S().touch ? 48.f * S().density : 0.f; }

// --- fonts ------------------------------------------------------------------------------------------------------------------------
// ImGui sizes by line height. Lato has 1.2 line-height units per em.
inline constexpr float kEm = 1.2f;
inline constexpr float kSub = 12.5f, kSmall = 11.f, kMid = 13.f, kTitle = 15.f;
inline void bake(ImFontAtlas& a, Face f, float px) {
  px = float(int(px));   // AddFont truncates too
  if (px < 6.f) return;
  for (const Bake& b : S().face[f]) if (std::fabs(b.px - px) < 0.5f) return;
  static const ImWchar text[] = {0x20, 0xFF, 0x2013, 0x2014, 0x2018, 0x201D, 0x2022, 0x2022, 0x2026, 0x2026, 0};
  ImFontConfig cfg; cfg.FontDataOwnedByAtlas = false; cfg.OversampleH = 1; cfg.OversampleV = 1; cfg.PixelSnapH = true; cfg.GlyphRanges = text;
  std::snprintf(cfg.Name, sizeof cfg.Name, "Nimbus UI Sans %s %d", f == kReg ? "Regular" : "Bold", int(px));
  const unsigned char* data = f == kReg ? kNuiFontRegular : kNuiFontBold;
  const int size = int(f == kReg ? sizeof kNuiFontRegular : sizeof kNuiFontBold);
  if (ImFont* font = a.AddFontFromMemoryTTF(const_cast<unsigned char*>(data), size, px, &cfg)) S().face[f].push_back({px, font});
}
// Adds the faces for one screen size at one menu scale. Called for every size the window is likely to have (the start size, the full
// screen) BEFORE the atlas is built; other sizes draw from the nearest bake.
inline void build_fonts(ImFontAtlas& a, float s) {
  bake(a, kReg, kSub * s * kEm);
  bake(a, kBold, kSmall * s * kEm); bake(a, kBold, kMid * s * kEm); bake(a, kBold, kTitle * s * kEm);
  bake(a, kBold, 26.f * s * kEm);
}
// The bake to draw a face at px (line height): the smallest one not below it, else the largest.
inline ImFont* font(Face f, float px) {
  const auto& v = S().face[f]; ImFont* best = nullptr; float bpx = 0;
  for (const Bake& b : v) {
    const bool ok = b.px >= px - 0.75f, bok = bpx >= px - 0.75f;
    if (!best || (ok && (!bok || b.px < bpx)) || (!ok && !bok && b.px > bpx)) { best = b.f; bpx = b.px; }
  }
  return best ? best : ImGui::GetFont();
}
inline float line_px(float em_dp) { return std::max(6.f, std::round(em_dp * S().s * kEm)); }
inline float text_w_px(Face f, float px, const char* s, const char* e = nullptr) { return font(f, px)->CalcTextSizeA(px, FLT_MAX, 0.f, s, e).x; }
// Text with its capitals centred on cy. Returns the x after it.
inline float text_px(ImDrawList* dl, Face f, float px, float x, float cy, const char* s, ImU32 col, const char* e = nullptr) {
  ImFont* fo = font(f, px);
  dl->AddText(fo, px, ImVec2(std::round(x), std::round(cy - px * 0.524f)), col, s, e);
  return x + fo->CalcTextSizeA(px, FLT_MAX, 0.f, s, e).x;
}
inline float text_w(Face f, float em_dp, const char* s, const char* e = nullptr) { return text_w_px(f, line_px(em_dp), s, e); }
inline float text(ImDrawList* dl, Face f, float em_dp, float x, float cy, const char* s, ImU32 col, const char* e = nullptr) { return text_px(dl, f, line_px(em_dp), x, cy, s, col, e); }
inline void text_r(ImDrawList* dl, Face f, float em_dp, float rx, float cy, const char* s, ImU32 col) { text(dl, f, em_dp, rx - text_w(f, em_dp, s), cy, s, col); }
inline void text_c(ImDrawList* dl, Face f, float em_dp, float cx, float cy, const char* s, ImU32 col) { text(dl, f, em_dp, cx - text_w(f, em_dp, s) * 0.5f, cy, s, col); }
// Stop on a complete UTF-8 character even with a narrow value column.
inline std::string fit(Face f, float em, const char* s, float maxw) {
  if (maxw <= 0 || !s || !*s) return {};
  const float px = line_px(em);
  ImFont* face = font(f,px);
  if (face->CalcTextSizeA(px,FLT_MAX,0,s).x <= maxw) return s;
  const float room = maxw - face->CalcTextSizeA(px,FLT_MAX,0,"...").x;
  if (room <= 0.f) return {};
  const char* end = s;
  face->CalcTextSizeA(px,room,0,s,nullptr,&end);
  return std::string(s,end)+"...";
}
inline float text_fit(ImDrawList* dl, Face f, float em_dp, float x, float cy, const char* s, float maxw, ImU32 col) {
  const std::string t = fit(f, em_dp, s, maxw); return text(dl, f, em_dp, x, cy, t.c_str(), col);
}
// Spaced ASCII lettering is reserved for the fixed wordmark and section
// names. Host strings go through the UTF-8 text functions above.
inline float tracking_width(float em, float spacing, const char* s) {
  return text_w(kBold,em,s) + U(spacing)*float(std::max(0,int(std::strlen(s))-1));
}
inline float tracked(ImDrawList* dl, float em, float spacing, float x, float cy, const char* s, ImU32 color) {
  for (;*s;++s) {
    x=text(dl,kBold,em,x,cy,s,color,s+1);
    if (s[1]) x+=U(spacing);
  }
  return x;
}
// Wrapped text from a top-left corner; returns its height.
inline float wrap_h(Face f, float em_dp, const char* s, float w) { const float px = line_px(em_dp); return font(f, px)->CalcTextSizeA(px, FLT_MAX, w, s).y; }
inline float wrap(ImDrawList* dl, Face f, float em_dp, ImVec2 p, const char* s, float w, ImU32 col) {
  const float px = line_px(em_dp); ImFont* fo = font(f, px);
  dl->AddText(fo, px, ImVec2(std::round(p.x), std::round(p.y)), col, s, nullptr, w);
  return fo->CalcTextSizeA(px, FLT_MAX, w, s).y;
}
inline std::string upper(std::string s) { for (auto& c : s) c = char(std::toupper((unsigned char)c)); return s; }
// --- shapes -----------------------------------------------------------------------------------------------------------------------
inline void rr(ImDrawList* dl, ImVec2 a, ImVec2 b, float r, ImU32 col) { dl->AddRectFilled(a, b, col, r); }
// rounded rectangle with a top-to-bottom gradient
inline void rr2(ImDrawList* dl, ImVec2 a, ImVec2 b, float r, unsigned top, unsigned bot, float alpha = 1.f) {
  const int v0 = dl->VtxBuffer.Size; dl->AddRectFilled(a, b, C(top, alpha), r);
  ImGui::ShadeVertsLinearColorGradientKeepAlpha(dl, v0, dl->VtxBuffer.Size, a, ImVec2(a.x, b.y), C(top), C(bot));
}
inline void stroke(ImDrawList* dl, ImVec2 a, ImVec2 b, float r, float th, ImU32 col) { dl->AddRect(a, b, col, r, 0, std::max(1.f, th)); }
inline void dot(ImDrawList* dl, ImVec2 c, float r, unsigned rgb) { dl->AddCircleFilled(c, r * 2.2f, C(rgb, 0.18f), 20); dl->AddCircleFilled(c, r, C(rgb), 16); }

// --- icons (u_icon set and a few more, drawn with ImDrawList; s = the icon box, centred on c) ---------------------------
enum Icon { kNone, kIcDisplay, kIcGauge, kIcSpeaker, kIcPad, kIcKeys, kIcSave, kIcCode, kIcOnline, kIcInfo, kIcGrid, kIcEye, kIcSpark,
            kIcCamera, kIcPack, kIcFilm, kIcChip, kIcRestore, kIcCheck, kIcX, kIcChevron, kIcBack, kIcPlay, kIcPower, kIcList, kIcBolt,
            kIcUsers, kIcShield, kIcHand, kIcWindow, kIcSync, kIcPen, kIcLayers, kIcSun, kIcDrop, kIcClock, kIcPause, kIcTouch, kIcCopy, kIcPlus };
inline void icon(ImDrawList* dl, int k, ImVec2 c, float s, ImU32 col) {
  const float t = std::max(1.2f, s * 0.11f), h = s * 0.5f, cx = c.x, cy = c.y;
  auto P = [&](float x, float y) { return ImVec2(cx + x * h, cy + y * h); };
  auto box = [&](float x, float y, float w, float hh, float r) { dl->AddRectFilled(P(x, y), P(x + w, y + hh), col, r * h); };
  auto frame = [&](float x, float y, float w, float hh, float r, float th) { dl->AddRect(P(x, y), P(x + w, y + hh), col, r * h, 0, th); };
  auto line = [&](float x0, float y0, float x1, float y1, float th) { dl->AddLine(P(x0, y0), P(x1, y1), col, th); };
  switch (k) {
    case kIcDisplay: frame(-0.85f, -0.65f, 1.7f, 1.2f, 0.2f, t); line(-0.35f, 0.85f, 0.35f, 0.85f, t); line(0, 0.55f, 0, 0.85f, t); break;
    case kIcGauge: dl->PathArcTo(ImVec2(cx, cy + h * 0.25f), h * 0.8f, 3.14159f, 6.28318f, 20); dl->PathStroke(col, 0, t * 1.2f);
      line(0, 0.25f, 0.42f, -0.3f, t * 1.3f); dl->AddCircleFilled(ImVec2(cx, cy + h * 0.25f), t * 0.9f, col, 10); break;
    case kIcSpeaker: box(-0.85f, -0.28f, 0.4f, 0.56f, 0.05f); dl->AddTriangleFilled(P(-0.5f, -0.28f), P(0.05f, -0.75f), P(0.05f, 0.75f), col); dl->AddTriangleFilled(P(-0.5f, -0.28f), P(0.05f, 0.75f), P(-0.5f, 0.28f), col);
      dl->PathArcTo(ImVec2(cx + h * 0.1f, cy), h * 0.42f, -0.9f, 0.9f, 10); dl->PathStroke(col, 0, t); dl->PathArcTo(ImVec2(cx + h * 0.1f, cy), h * 0.78f, -0.8f, 0.8f, 12); dl->PathStroke(col, 0, t); break;
    case kIcPad: frame(-0.95f, -0.5f, 1.9f, 1.0f, 0.45f, t); dl->AddRectFilled(P(-0.66f, -0.07f), P(-0.18f, 0.07f), col); dl->AddRectFilled(P(-0.49f, -0.24f), P(-0.35f, 0.24f), col);
      dl->AddCircleFilled(P(0.38f, -0.1f), h * 0.11f, col, 10); dl->AddCircleFilled(P(0.6f, 0.12f), h * 0.11f, col, 10); break;
    case kIcKeys: frame(-0.9f, -0.55f, 1.8f, 1.1f, 0.18f, t); for (int i = 0; i < 4; i++) dl->AddCircleFilled(P(-0.54f + i * 0.36f, -0.16f), t * 0.55f, col, 8); line(-0.45f, 0.24f, 0.45f, 0.24f, t); break;
    case kIcSave: frame(-0.75f, -0.75f, 1.5f, 1.5f, 0.16f, t); box(-0.38f, -0.75f, 0.7f, 0.45f, 0.06f); box(-0.45f, 0.18f, 0.9f, 0.5f, 0.06f); break;
    case kIcCode: line(-0.35f, -0.55f, -0.85f, 0, t * 1.3f); line(-0.85f, 0, -0.35f, 0.55f, t * 1.3f); line(0.35f, -0.55f, 0.85f, 0, t * 1.3f); line(0.85f, 0, 0.35f, 0.55f, t * 1.3f); line(0.15f, -0.7f, -0.15f, 0.7f, t); break;
    case kIcOnline: for (int i = 0; i < 4; i++) { const float bh = 0.45f + i * 0.38f; dl->AddRectFilled(P(-0.85f + i * 0.46f, 0.75f - bh), P(-0.55f + i * 0.46f, 0.75f), col, h * 0.08f); } break;
    case kIcInfo: dl->AddCircle(c, h * 0.8f, col, 24, t); dl->AddRectFilled(ImVec2(cx - t * 0.6f, cy - h * 0.15f), ImVec2(cx + t * 0.6f, cy + h * 0.45f), col); dl->AddCircleFilled(ImVec2(cx, cy - h * 0.38f), t * 0.8f, col, 10); break;
    case kIcGrid: for (int i = 0; i < 4; i++) box(-0.8f + (i & 1) * 0.9f, -0.8f + (i >> 1) * 0.9f, 0.7f, 0.7f, 0.15f); break;
    case kIcEye: dl->PathArcTo(ImVec2(cx, cy + h * 0.55f), h * 1.05f, 3.14159f + 0.62f, 6.28318f - 0.62f, 16); dl->PathStroke(col, 0, t); dl->PathArcTo(ImVec2(cx, cy - h * 0.55f), h * 1.05f, 0.62f, 3.14159f - 0.62f, 16); dl->PathStroke(col, 0, t);
      dl->AddCircleFilled(c, h * 0.3f, col, 14); break;
    case kIcSpark: dl->AddQuadFilled(P(0, -0.9f), P(0.22f, 0), P(0, 0.9f), P(-0.22f, 0), col); dl->AddQuadFilled(P(-0.9f, 0), P(0, -0.22f), P(0.9f, 0), P(0, 0.22f), col); break;
    case kIcCamera: frame(-0.85f, -0.45f, 1.7f, 1.15f, 0.18f, t); box(-0.3f, -0.72f, 0.6f, 0.3f, 0.08f); dl->AddCircle(ImVec2(cx, cy + h * 0.12f), h * 0.32f, col, 16, t); dl->AddCircleFilled(ImVec2(cx, cy + h * 0.12f), h * 0.13f, col, 12); break;
    case kIcPack: frame(-0.8f, -0.7f, 1.6f, 1.4f, 0.15f, t); dl->AddTriangleFilled(P(-0.55f, 0.5f), P(-0.1f, -0.1f), P(0.3f, 0.5f), col); dl->AddTriangleFilled(P(0.05f, 0.5f), P(0.35f, 0.1f), P(0.6f, 0.5f), col); dl->AddCircleFilled(P(0.38f, -0.3f), h * 0.14f, col, 10); break;
    case kIcFilm: frame(-0.85f, -0.6f, 1.7f, 1.2f, 0.15f, t); line(-0.85f, -0.28f, 0.85f, -0.28f, t * 0.8f); line(-0.85f, 0.28f, 0.85f, 0.28f, t * 0.8f); for (int i = 0; i < 4; i++) { dl->AddRectFilled(P(-0.68f + i * 0.42f, -0.5f), P(-0.52f + i * 0.42f, -0.38f), col); dl->AddRectFilled(P(-0.68f + i * 0.42f, 0.38f), P(-0.52f + i * 0.42f, 0.5f), col); } break;
    case kIcChip: box(-0.55f, -0.55f, 1.1f, 1.1f, 0.15f); for (int i = 0; i < 3; i++) { const float o = -0.3f + i * 0.3f; line(-0.85f, o, -0.55f, o, t); line(0.55f, o, 0.85f, o, t); line(o, -0.85f, o, -0.55f, t); line(o, 0.55f, o, 0.85f, t); } break;
    case kIcRestore: dl->PathArcTo(c, h * 0.7f, -2.6f, 2.2f, 20); dl->PathStroke(col, 0, t * 1.2f); dl->AddTriangleFilled(P(-0.98f, -0.55f), P(-0.4f, -0.62f), P(-0.72f, -0.1f), col); break;
    case kIcCheck: line(-0.65f, 0.02f, -0.18f, 0.5f, t * 1.7f); line(-0.18f, 0.5f, 0.7f, -0.48f, t * 1.7f); break;
    case kIcX: line(-0.55f, -0.55f, 0.55f, 0.55f, t * 1.6f); line(0.55f, -0.55f, -0.55f, 0.55f, t * 1.6f); break;
    case kIcChevron: line(-0.2f, -0.55f, 0.3f, 0, t * 1.5f); line(0.3f, 0, -0.2f, 0.55f, t * 1.5f); break;
    case kIcBack: line(0.25f, -0.6f, -0.35f, 0, t * 1.7f); line(-0.35f, 0, 0.25f, 0.6f, t * 1.7f); break;
    case kIcPlay: dl->AddTriangleFilled(P(-0.55f, -0.75f), P(0.8f, 0), P(-0.55f, 0.75f), col); break;
    case kIcPower: dl->PathArcTo(c, h * 0.72f, -1.0f, 4.14f, 20); dl->PathStroke(col, 0, t * 1.3f); line(0, -0.95f, 0, -0.1f, t * 1.4f); break;
    case kIcList: for (int i = 0; i < 3; i++) { dl->AddCircleFilled(P(-0.65f, -0.5f + i * 0.5f), h * 0.1f, col, 8); line(-0.35f, -0.5f + i * 0.5f, 0.75f, -0.5f + i * 0.5f, t); } break;
    case kIcBolt: dl->AddTriangleFilled(P(0.2f, -0.95f), P(-0.6f, 0.15f), P(0, 0.1f), col); dl->AddTriangleFilled(P(-0.2f, 0.95f), P(0, -0.1f), P(0.6f, -0.15f), col); break;
    case kIcUsers: dl->AddCircleFilled(P(-0.3f, -0.35f), h * 0.3f, col, 14); box(-0.85f, 0.05f, 1.1f, 0.75f, 0.35f); dl->AddCircleFilled(P(0.42f, -0.28f), h * 0.24f, (col & 0x00FFFFFFu) | (ImU32(((col >> 24) & 255) * 3 / 4) << 24), 12); break;
    case kIcShield: box(-0.65f, -0.8f, 1.3f, 0.9f, 0.15f); dl->AddTriangleFilled(P(-0.65f, 0.05f), P(0.65f, 0.05f), P(0, 0.9f), col); break;
    case kIcHand: box(-0.5f, -0.2f, 1.0f, 1.0f, 0.3f); for (int i = 0; i < 4; i++) box(-0.5f + i * 0.26f, -0.8f + (i == 0 || i == 3 ? 0.15f : 0), 0.2f, 0.8f, 0.1f); break;
    case kIcWindow: frame(-0.85f, -0.7f, 1.7f, 1.4f, 0.15f, t); box(-0.85f, -0.7f, 1.7f, 0.36f, 0.12f); break;
    case kIcSync: dl->PathArcTo(c, h * 0.7f, 0.5f, 2.9f, 14); dl->PathStroke(col, 0, t * 1.2f); dl->PathArcTo(c, h * 0.7f, 3.64f, 6.04f, 14); dl->PathStroke(col, 0, t * 1.2f);
      dl->AddTriangleFilled(P(-0.95f, 0.02f), P(-0.4f, 0.1f), P(-0.78f, 0.52f), col); dl->AddTriangleFilled(P(0.95f, -0.02f), P(0.4f, -0.1f), P(0.78f, -0.52f), col); break;
    case kIcPen: line(-0.6f, 0.6f, 0.5f, -0.5f, t * 2.2f); dl->AddTriangleFilled(P(-0.85f, 0.85f), P(-0.72f, 0.4f), P(-0.4f, 0.72f), col); break;
    case kIcLayers: dl->AddQuadFilled(P(0, -0.8f), P(0.85f, -0.3f), P(0, 0.2f), P(-0.85f, -0.3f), col); line(-0.85f, 0.15f, 0, 0.62f, t); line(0, 0.62f, 0.85f, 0.15f, t); break;
    case kIcSun: dl->AddCircleFilled(c, h * 0.36f, col, 16); for (int i = 0; i < 8; i++) { const float a = i * 0.785398f; line(std::cos(a) * 0.58f, std::sin(a) * 0.58f, std::cos(a) * 0.9f, std::sin(a) * 0.9f, t); } break;
    case kIcDrop: dl->AddCircleFilled(ImVec2(cx, cy + h * 0.22f), h * 0.52f, col, 18); dl->AddTriangleFilled(P(0, -0.9f), P(0.46f, 0), P(-0.46f, 0), col); break;
    case kIcClock: dl->AddCircle(c, h * 0.8f, col, 24, t); line(0, -0.45f, 0, 0, t * 1.2f); line(0, 0, 0.35f, 0.2f, t * 1.2f); break;
    case kIcPause: box(-0.55f, -0.7f, 0.38f, 1.4f, 0.1f); box(0.17f, -0.7f, 0.38f, 1.4f, 0.1f); break;
    case kIcTouch: frame(-0.62f, -0.9f, 1.24f, 1.8f, 0.2f, t); dl->AddCircleFilled(P(0, 0.62f), h * 0.12f, col, 10); break;
    case kIcCopy: frame(-0.75f, -0.75f, 1.05f, 1.2f, 0.15f, t * 0.9f); box(-0.3f, -0.4f, 1.05f, 1.2f, 0.15f); break;
    case kIcPlus: line(-0.65f, 0, 0.65f, 0, t * 1.6f); line(0, -0.65f, 0, 0.65f, t * 1.6f); break;
    default: break;
  }
}

// Small timing labels for controls that take effect later.
inline float chip_w(const char* s) {return text_w(kBold,kSmall,s) + U(14);}
inline void chip(ImDrawList* dl,float x,float cy,const char* s,unsigned color) {
  const ImVec2 a{x,cy-U(10)}, b{x+chip_w(s),cy+U(10)};
  rr(dl,a,b,U(4),C(color,.10f));
  stroke(dl,a,b,U(4),U(.85f),C(color,.48f));
  text(dl,kBold,kSmall,x+U(7),cy,s,C(color));
}
// When a change takes effect: one place makes the wording, every row uses it.
enum When { kNow, kOnResume, kNextLaunch };
inline const char* when_text(When w) { return w == kOnResume ? "WHEN YOU RESUME" : w == kNextLaunch ? "NEXT LAUNCH" : ""; }

// --- rows -------------------------------------------------------------------------------------------------------------------------
inline bool focus_visible() { return ImGui::IsItemFocused() && ImGui::GetIO().NavVisible; }
// Draw focus inside the hit region so the child clip never hides it.
inline void focus_ring(ImDrawList* dl, ImVec2 a, ImVec2 b, float r) {
  const float pad = std::max(1.f,U(1));
  stroke(dl,{a.x+pad,a.y+pad},{b.x-pad,b.y-pad},r,U(1.65f),C(kGold));
}
struct RowGeo { ImVec2 a, b; float lx, rx, cy; bool hot, foc, pressed, vis; };
inline float row_h(bool has_sub) { return std::max(U(has_sub ? (S().touch ? 62.f : 54.f) : (S().touch ? 50.f : 43.f)), min_touch()); }
inline ImDrawList* DL() { return ImGui::GetWindowDrawList(); }
// A row surface with its icon tile; the caller draws what sits at the right (from g.rx leftwards), then row_text. The row is ONE ImGui item
// (mouse, touch, keyboard and controller focus are all ImGui's own). passive = the row is not a button (its pills are).
inline RowGeo row_begin(const char* id, int ic, bool has_sub, bool disabled = false, bool passive = false) {
  State& st = S(); RowGeo g{}; const float h = row_h(has_sub);
  ImGui::SetCursorPosX(st.colx);
  const ImVec2 p = ImGui::GetCursorScreenPos(); g.a = p; g.b = ImVec2(p.x + st.colw, p.y + h); g.cy = p.y + h * 0.5f;
  if (disabled || passive) { ImGui::Dummy(ImVec2(st.colw, h)); g.pressed = false; }
  else g.pressed = ImGui::InvisibleButton(id, ImVec2(st.colw, h), ImGuiButtonFlags_EnableNav);
  g.foc = !disabled && !passive && focus_visible(); g.hot = !disabled && !passive && (ImGui::IsItemHovered() || g.foc);
  g.vis = ImGui::IsRectVisible(g.a, g.b);
  g.lx = g.a.x + U(14); g.rx = g.b.x - U(14);
  if (!g.vis) return g;
  ImDrawList* dl = DL(); const float al = disabled ? 0.45f : 1.f;
  // Keep the controls in one reading column, with a single fine rule
  // between settings. Only hover and focus lift a row above the page.
  if (g.hot) rr(dl,g.a,g.b,U(6),C(kSurf2,.84f));
  else dl->AddLine({g.a.x,g.b.y-1.f},{g.b.x,g.b.y-1.f},C(kLine,.55f));
  if (g.foc) focus_ring(dl,g.a,g.b,U(6));
  if (ic != kNone && st.colw >= U(410)) {
    icon(dl,ic,{g.lx+U(7),g.cy},U(17),C(g.hot?kGold:kMint,al));
    g.lx+=U(29);
  }
  return g;
}
inline void row_text(const RowGeo& g, const char* label, const char* sub, bool disabled = false, unsigned label_rgb = kText) {
  if (!g.vis) return;
  ImDrawList* dl = DL(); const float al = disabled ? 0.45f : 1.f, w = std::max(0.f,g.rx-g.lx);
  if (sub && *sub) {
    text_fit(dl, kBold, kTitle, g.lx, g.cy - U(9.5f), label, w, C(label_rgb, al));
    text_fit(dl, kReg, kSub, g.lx, g.cy + U(10.5f), sub, w, C(kText2, al));
  } else text_fit(dl, kBold, kTitle, g.lx, g.cy, label, w, C(label_rgb, al));
}
// the "takes effect" chip at the right of a row; moves g.rx
inline void row_when(RowGeo& g, When w) {
  if (w == kNow) return;
  const char* t = when_text(w); const float cw = chip_w(t);
  if (g.vis) chip(DL(), g.rx - cw, g.cy, t, w == kNextLaunch ? kGold : kMint);
  g.rx -= cw + U(10);
}
// value text at the right (bold); moves g.rx
inline void row_value(RowGeo& g, const char* v, unsigned rgb = kText2, float max_frac = 0.46f) {
  const float vw = std::min(text_w(kBold, kMid, v), (g.b.x - g.a.x) * max_frac);
  if (g.vis) text_fit(DL(), kBold, kMid, g.rx - vw, g.cy, v, vw + 1.f, C(rgb));
  g.rx -= vw + U(12);
}
// Left / right on the focused row (arrows, D-pad, left stick): -1, +1 or 0. The row owns those keys while it has the focus, so they change
// the value instead of moving the focus (the 2.0 chase-camera stepper works the same way).
inline int row_step() {
  if (!ImGui::IsItemFocused()) return 0;
  const ImGuiID id = ImGui::GetItemID(); int d = 0;
  static constexpr ImGuiKey dn[] = {ImGuiKey_LeftArrow, ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadLStickLeft}, up[] = {ImGuiKey_RightArrow, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickRight};
  for (ImGuiKey k : dn) { ImGui::SetKeyOwner(k, id); if (ImGui::IsKeyPressed(k, ImGuiInputFlags_Repeat, id)) d = -1; }
  for (ImGuiKey k : up) { ImGui::SetKeyOwner(k, id); if (ImGui::IsKeyPressed(k, ImGuiInputFlags_Repeat, id)) d = 1; }
  return d;
}
// A switch row. Returns true when the value changed.
inline bool toggle_row(const char* id, int ic, const char* label, const char* sub, bool* v, When when = kNow, bool disabled = false) {
  RowGeo g = row_begin(id, ic, sub && *sub, disabled);
  if (g.pressed) *v = !*v;
  if (g.vis) {
    const float sw=U(40), sh=U(21), x=g.rx-sw, y=g.cy-sh*.5f, al=disabled?.45f:1.f;
    const float cx=x+sh*.5f+(*v?sw-sh:0.f);
    rr(DL(),{x,y},{x+sw,y+sh},sh*.5f,C(*v?kMint:kOff,al));
    DL()->AddCircleFilled({cx,g.cy},U(7.5f),C(*v?kDeep:kText2,al),20);
    if (*v) icon(DL(),kIcCheck,{cx,g.cy},U(9),C(kMint,al));
  }
  g.rx -= U(42) + U(10);
  row_when(g, when); row_text(g, label, sub, disabled);
  return g.pressed;
}
// A row that opens something or acts at once: an optional value, a chevron. Returns true when pressed.
inline bool action_row(const char* id, int ic, const char* label, const char* sub, const char* value = nullptr, bool chevron = true, bool danger = false, bool disabled = false, unsigned value_rgb = kText2) {
  RowGeo g = row_begin(id, ic, sub && *sub, disabled);
  if (chevron && !disabled) { if (g.vis) icon(DL(), kIcChevron, ImVec2(g.rx - U(6), g.cy), U(14), C(g.hot ? kGold : kText3)); g.rx -= U(20); }
  if (value && *value) row_value(g, value, value_rgb);
  row_text(g, label, sub, disabled, danger ? kDangerText : kText);
  return g.pressed;
}
// A plain information row: no action (title, sentence, a value at the right in a colour).
inline void info_row(const char* id, int ic, const char* label, const char* sub, const char* value = nullptr, unsigned value_rgb = kText2) {
  RowGeo g = row_begin(id, ic, sub && *sub, false, true);
  if (value && *value) row_value(g, value, value_rgb, 0.5f);
  row_text(g, label, sub);
}
// The list a choice row opens: a rounded card of option rows; the current one carries the mint highlight and a check.
using Items = std::vector<std::pair<int, const char*>>;
inline void popup_style_push() {
  ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, U(8)); ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, std::max(1.f, U(1)));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(U(8), U(8))); ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(U(4), U(4)));
  ImGui::PushStyleColor(ImGuiCol_PopupBg, V(kSurf, 1.f)); ImGui::PushStyleColor(ImGuiCol_Border, V(kLine, 0.9f));
}
inline void popup_style_pop() { ImGui::PopStyleColor(2); ImGui::PopStyleVar(4); }
// the value as the row shows it: the part before " - " (the list shows the whole line), in capitals as displayed in the selector
inline std::string short_value(const char* s) { std::string v = s ? s : ""; if (const auto k = v.find(" - "); k != std::string::npos) v.resize(k); return v; }
// A choice row ("Server ... AUTO / LOWEST PING" row): the value at the right; press / tap opens the list; left / right step
// through the values without opening it. Returns true when *value changed.
inline bool choice_row(const char* id, int ic, const char* label, const char* sub, const Items& items, int* value, When when = kNow, bool disabled = false) {
  const int n = int(items.size()); int cur = 0; for (int i = 0; i < n; i++) if (items[size_t(i)].first == *value) cur = i;
  RowGeo g = row_begin(id, ic, sub && *sub, disabled);
  bool changed = false; ImGui::PushID(id);
  if (!disabled) {
    const int d = row_step();
    if (d && n > 0) { const int ni = std::clamp(cur + d, 0, n - 1); if (ni != cur) { *value = items[size_t(ni)].first; cur = ni; changed = true; } }
    if (g.pressed) ImGui::OpenPopup("##choice");
  }
  if (!disabled) { if (g.vis) icon(DL(), kIcChevron, ImVec2(g.rx - U(6), g.cy), U(14), C(g.hot ? kGold : kText3)); g.rx -= U(20); }
  row_value(g, n > 0 ? short_value(items[size_t(cur)].second).c_str() : "", g.hot ? kText : kText2);
  row_when(g, when); row_text(g, label, sub, disabled);
  // the list
  float lw = U(240); for (int i = 0; i < n; i++) lw = std::max(lw, text_w(kBold, kMid, items[size_t(i)].second) + U(64));
  const float oh = std::max(U(S().touch ? 48.f : 40.f), min_touch()), disp_h = ImGui::GetIO().DisplaySize.y;
  lw = std::min(lw, ImGui::GetIO().DisplaySize.x - U(32));
  const float lh = std::min(float(n) * (oh + U(4)) + U(12), disp_h * 0.8f);
  ImGui::SetNextWindowPos(ImVec2(std::max(U(16), g.b.x - lw), std::clamp(g.b.y + U(4), U(8), std::max(U(8), disp_h - lh - U(8)))), ImGuiCond_Appearing);
  ImGui::SetNextWindowSize(ImVec2(lw, lh), ImGuiCond_Appearing);
  popup_style_push();
  if (ImGui::BeginPopup("##choice")) {
    ImDrawList* dl = ImGui::GetWindowDrawList(); const float w = ImGui::GetContentRegionAvail().x;
    for (int i = 0; i < n; i++) {
      ImGui::PushID(i); const ImVec2 p = ImGui::GetCursorScreenPos(); const ImVec2 q(p.x + w, p.y + oh);
      const bool pressed = ImGui::InvisibleButton("##o", ImVec2(w, oh), ImGuiButtonFlags_EnableNav);
      if (ImGui::IsWindowAppearing() && i == cur) { ImGui::SetKeyboardFocusHere(-1); ImGui::SetScrollHereY(0.5f); }
      const bool foc = focus_visible(), hot = ImGui::IsItemHovered() || foc, sel = i == cur;
      if (sel) rr2(dl, p, q, U(10), kMint, kTeal); else if (hot) rr(dl, p, q, U(10), C(kSurf2));
      if (foc) focus_ring(dl, p, q, U(10));
      if (sel) icon(dl, kIcCheck, ImVec2(p.x + U(18), p.y + oh * 0.5f), U(14), C(kInk));
      text_fit(dl, kBold, kMid, p.x + U(34), p.y + oh * 0.5f, items[size_t(i)].second, w - U(44), C(sel ? kInk : hot ? kText : kText2));
      if (pressed) { if (!sel) { *value = items[size_t(i)].first; changed = true; } ImGui::CloseCurrentPopup(); }
      ImGui::PopID();
    }
    ImGui::EndPopup();
  }
  popup_style_pop(); ImGui::PopID();
  return changed;
}
// A slider row: the value and a track at the right; drag the track (mouse or finger), or left / right on the focused row (key_step).
inline bool slider_row(const char* id, int ic, const char* label, const char* sub, int* v, int lo, int hi, const char* fmt = "%d", int key_step = 1, When when = kNow, bool disabled = false) {
  RowGeo g = row_begin(id, ic, sub && *sub, disabled);
  const float tw = std::min(U(185), (g.b.x - g.a.x) * 0.29f), th = U(3), x0 = g.rx - tw - U(8), x1 = g.rx - U(8);
  bool changed = false; int nv = *v;
  if (!disabled) {
    if (const int d = row_step()) nv = std::clamp(*v + d * key_step, lo, hi);
    const ImGuiIO& io = ImGui::GetIO();
    if (ImGui::IsItemActive() && io.MouseDown[0]) {   // only a press that began on the track drags it (a swipe over the row scrolls instead)
      const float cx = io.MouseClickedPos[0].x, pad = U(14);
      if (cx >= x0 - pad && cx <= x1 + pad) { const float f = std::clamp((io.MousePos.x - x0) / std::max(1.f, x1 - x0), 0.f, 1.f); nv = std::clamp(lo + int(std::lround(f * float(hi - lo))), lo, hi); }
    }
  }
  if (nv != *v) { *v = nv; changed = true; }
  if (g.vis) {
    ImDrawList* dl = DL(); const float f = hi > lo ? float(*v - lo) / float(hi - lo) : 0.f, kx = x0 + (x1 - x0) * f, al = disabled ? 0.45f : 1.f;
    rr(dl, ImVec2(x0, g.cy - th * 0.5f), ImVec2(x1, g.cy + th * 0.5f), th * 0.5f, C(kOff, al));
    if (f > .001f) rr(dl,{x0,g.cy-th*.5f},{kx,g.cy+th*.5f},th*.5f,C(kMint,al));
    dl->AddCircleFilled({kx,g.cy},U(g.hot?8.f:7.f),C(kDeep,al),20);
    dl->AddCircle({kx,g.cy},U(g.hot?7.5f:6.5f),C(kMint,al),20,std::max(1.f,U(1.4f)));
    eop::art::star(*dl,{kx,g.cy},U(4.5f),C(kIvory,al));
  }
  g.rx = x0 - U(14);
  char val[48]; std::snprintf(val, sizeof val, fmt, *v); row_value(g, val, g.hot ? kText : kText2, 0.2f);
  row_when(g, when); row_text(g, label, sub, disabled);
  return changed;
}
// A stepper row "LABEL   < n >": activate (tap, click, A / Enter) = the next value, wrapping; left / right step without wrapping.
inline bool stepper_row(const char* id, int ic, const char* label, const char* sub, int* v, int lo, int hi, When when = kNow) {
  RowGeo g = row_begin(id, ic, sub && *sub);
  int nv = std::clamp(*v, lo, hi);
  if (g.pressed) nv = nv >= hi ? lo : nv + 1;
  if (const int d = row_step()) nv = std::clamp(nv + d, lo, hi);
  const bool changed = nv != *v; *v = nv;
  if (g.vis) {
    ImDrawList* dl = DL(); char b[16]; std::snprintf(b, sizeof b, "%d", *v); const float bw = U(28), vw = U(34), x = g.rx - bw * 2 - vw;
    icon(dl, kIcBack, ImVec2(x + bw * 0.5f, g.cy), U(14), C(*v > lo ? kGold : kText3)); text_c(dl, kBold, kTitle, x + bw + vw * 0.5f, g.cy, b, C(kText));
    icon(dl, kIcChevron, ImVec2(x + bw * 1.5f + vw, g.cy), U(14), C(*v < hi ? kGold : kText3));
  }
  g.rx -= U(28) * 2 + U(34) + U(10);
  row_when(g, when); row_text(g, label, sub);
  return changed;
}
// Back to where the next row starts after a row whose buttons were placed inside it (no second item spacing; the zero-size item tells
// ImGui the cursor was moved on purpose).
inline void after_row(ImVec2 after) {
  ImGui::SetCursorScreenPos(after); ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0)); ImGui::Dummy(ImVec2(0, 0)); ImGui::PopStyleVar();
}
// A row with small pill buttons at the right (a key binding, a controller binding, a clear button ...). Returns the index of the pill that
// was pressed this frame, or -1. A pill is a separate ImGui item (focus, click, tap). pill.active = drawn as the waiting (mint) one.
struct Pill { const char* text; bool active = false; bool small = false; bool enabled = true; float width_dp = 0.f; };   // width_dp: a fixed width (columns that line up)
inline int pill_row(const char* id, int ic, const char* label, const char* sub, const Pill* pills, int n, bool label_dim = false) {
  ImGui::PushID(id);
  RowGeo g = row_begin("##row", ic, sub && *sub, false, true);
  const ImVec2 after = ImGui::GetCursorScreenPos();
  int pressed = -1; float x = g.rx;
  const float ph = std::max(U(S().touch ? 36.f : 30.f), std::min(min_touch(), row_h(sub && *sub) - U(8)));
  for (int i = n - 1; i >= 0; i--) {
    const Pill& p = pills[i]; const char* t = p.text && *p.text ? p.text : "-";
    const float w = p.small ? ph : p.width_dp > 0.f ? U(p.width_dp) : std::max(U(64), text_w(kBold, kMid, t) + U(24)); x -= w;
    ImGui::SetCursorScreenPos(ImVec2(x, g.cy - ph * 0.5f)); ImGui::PushID(i);
    const bool hit = p.enabled && ImGui::InvisibleButton("##p", ImVec2(w, ph), ImGuiButtonFlags_EnableNav);
    if (!p.enabled) ImGui::Dummy(ImVec2(w, ph));
    const bool foc = p.enabled && focus_visible(), hot = p.enabled && (ImGui::IsItemHovered() || foc);
    if (g.vis) {
      ImDrawList* dl = DL(); const ImVec2 a(x, g.cy - ph * 0.5f), b(x + w, g.cy + ph * 0.5f);
      if (p.active) rr2(dl, a, b, U(5), kMint, kTeal); else { rr(dl, a, b, U(5), C(hot ? kSurf2 : kBg0, 0.95f)); stroke(dl, a, b, U(5), U(1), C(hot ? kGold : kLine, 0.9f)); }
      if (foc) focus_ring(dl,a,b,U(5));
      if (p.small) icon(dl, kIcX, ImVec2(x + w * 0.5f, g.cy), U(11), C(p.enabled ? (hot ? kText : kText2) : kText3));
      else { const std::string ft = fit(kBold, kMid, t, w - U(16)); text_c(dl, kBold, kMid, x + w * 0.5f, g.cy, ft.c_str(), C(p.active ? kInk : p.enabled ? (hot ? kText : kText2) : kText3)); }
    }
    if (hit) pressed = i;
    ImGui::PopID(); x -= U(6);
  }
  g.rx = x - U(6);
  row_text(g, label, sub, false, label_dim ? kText2 : kText);
  after_row(after);
  ImGui::PopID();
  return pressed;
}
// A row of choices shown side by side (a segmented control: ports 1-4, face-button modes ...). Returns the index pressed or -1.
inline int segment_row(const char* id, int ic, const char* label, const char* sub, const char* const* names, int n, int selected) {
  ImGui::PushID(id);
  RowGeo g = row_begin("##row", ic, sub && *sub, false, true);
  const ImVec2 after = ImGui::GetCursorScreenPos();
  const float ph = std::max(U(S().touch ? 36.f : 30.f), std::min(min_touch(), row_h(sub && *sub) - U(8)));
  int pressed = -1; float x = g.rx;
  for (int i = n - 1; i >= 0; i--) {
    const float w = std::max(U(48), text_w(kBold, kMid, names[i]) + U(24)); x -= w;
    ImGui::SetCursorScreenPos(ImVec2(x, g.cy - ph * 0.5f)); ImGui::PushID(i);
    if (ImGui::InvisibleButton("##s", ImVec2(w, ph), ImGuiButtonFlags_EnableNav)) pressed = i;
    const bool foc = focus_visible(), hot = ImGui::IsItemHovered() || foc, sel = i == selected;
    if (g.vis) {
      ImDrawList* dl = DL(); const ImVec2 a(x, g.cy - ph * 0.5f), b(x + w, g.cy + ph * 0.5f);
      if (sel) rr2(dl, a, b, U(5), kMint, kTeal); else { rr(dl, a, b, U(5), C(hot ? kSurf2 : kBg0, 0.95f)); stroke(dl, a, b, U(5), U(1), C(hot ? kGold : kLine, 0.9f)); }
      if (foc) focus_ring(dl,a,b,U(5));
      text_c(dl, kBold, kMid, x + w * 0.5f, g.cy, names[i], C(sel ? kInk : hot ? kText : kText2));
    }
    ImGui::PopID(); x -= U(6);
  }
  g.rx = x - U(6);
  row_text(g, label, sub);
  after_row(after);
  ImGui::PopID();
  return pressed;
}

// --- other blocks -----------------------------------------------------------------------------------------------------------------
// The same four-point star that travels along a startup progress bar.
inline void head(const char* label, const char* right = nullptr) {
  State& st = S(); ImGui::SetCursorPosX(st.colx);
  const ImVec2 p=ImGui::GetCursorScreenPos();
  const float h=U(32), cy=p.y+U(17), end=p.x+st.colw;
  if (ImGui::IsRectVisible(p,{end,p.y+h})) {
    const float w=right&&*right ? text_w(kReg,kSub,right)+U(12) : 0.f;
    const float room=st.colw-U(24);
    const float spacing=tracking_width(kSmall,1.4f,label)<room ? 1.4f : 0.f;
    eop::art::star(*DL(),{p.x+U(6),cy},U(6),C(kGold));
    const std::string title=fit(kBold,kSmall,label,room);
    const float x=tracked(DL(),kSmall,spacing,p.x+U(20),cy,title.c_str(),C(kGold))+U(12);
    const bool show=w>0 && x+w<end;
    if (x<end-(show?w:0)) DL()->AddLine({x,cy},{end-(show?w:0),cy},C(kGold,.28f));
    if (show) text_r(DL(),kReg,kSub,end,cy,right,C(kText2));
  }
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,ImVec2(0,0));
  ImGui::Dummy({st.colw,h}); ImGui::PopStyleVar();
}
// plain explanatory text: regular, wrapped to the column
inline void note(const char* s, unsigned rgb = kText2) {
  if (!s || !*s) return;
  State& st = S(); ImGui::SetCursorPosX(st.colx); const ImVec2 p = ImGui::GetCursorScreenPos(); const float w = st.colw - U(8);
  const float h = wrap_h(kReg, kSub, s, w);
  if (ImGui::IsRectVisible(p, ImVec2(p.x + st.colw, p.y + h + U(6)))) wrap(DL(), kReg, kSub, ImVec2(p.x + U(4), p.y + U(2)), s, w, C(rgb));
  ImGui::Dummy(ImVec2(st.colw, h + U(4)));
}
inline void note(const std::string& s, unsigned rgb = kText2) { note(s.c_str(), rgb); }
// a card of "label   value" lines
struct Stat { const char* label; std::string value; unsigned rgb = kText; };
inline void stat_card(const Stat* rows, int n) {
  State& st = S(); if (n <= 0) return; ImGui::SetCursorPosX(st.colx); const ImVec2 p = ImGui::GetCursorScreenPos();
  const float lh = U(26), vx = st.colw * 0.36f, vw = st.colw - vx - U(12); float h = U(14);
  float hs[24]; n = std::min(n, 24);
  for (int i = 0; i < n; i++) { const float wh = wrap_h(kBold, kSub, rows[i].value.c_str(), vw); hs[i] = std::max(lh, wh + U(9)); h += hs[i]; }
  if (ImGui::IsRectVisible(p, ImVec2(p.x + st.colw, p.y + h))) {
    ImDrawList* dl = DL(); rr(dl, p, ImVec2(p.x + st.colw, p.y + h), U(6), C(kSurf, 0.9f)); float y = p.y + U(7);
    for (int i = 0; i < n; i++) {
      text_fit(dl, kReg, kSub, p.x + U(12), y + lh * 0.5f, rows[i].label, vx - U(18), C(kText2));
      wrap(dl, kBold, kSub, ImVec2(p.x + vx, y + lh * 0.5f - line_px(kSub) * 0.524f), rows[i].value.c_str(), vw, C(rows[i].rgb));
      y += hs[i];
    }
  }
  ImGui::Dummy(ImVec2(st.colw, h));
}
// a button: primary = the mint gradient with dark text; else a surface with an outline (danger: red outline)
inline bool button(const char* id, const char* label, ImVec2 size, bool primary, int ic = kNone, bool danger = false, bool disabled = false) {
  size.y = std::max(size.y, min_touch());
  const ImVec2 p = ImGui::GetCursorScreenPos(), q(p.x + size.x, p.y + size.y);
  bool pressed = false;
  if (disabled) ImGui::Dummy(size); else pressed = ImGui::InvisibleButton(id, size, ImGuiButtonFlags_EnableNav);
  const bool foc = !disabled && focus_visible(), hot = !disabled && (ImGui::IsItemHovered() || foc); ImDrawList* dl = DL(); const float al = disabled ? 0.45f : 1.f;
  if (primary) rr2(dl, p, q, U(6), disabled ? kSurf2 : hot ? kPrimaryHot : kMint, disabled ? kSurf2 : kTeal);
  else { rr(dl, p, q, U(6), C(hot ? kSurf2 : kSurf, 0.92f)); stroke(dl, p, q, U(6), U(1), C(danger ? kDangerLine : kLine, 0.9f)); }
  if (foc) focus_ring(dl, p, q, U(6));
  const unsigned fg = primary && !disabled ? kInk : danger ? kDangerText : kText;
  const float em = text_w(kBold,kMid,label) <= size.x-U(8) ? kMid : kSmall;
  const bool symbol=ic && text_w(kBold,em,label)+U(36)<=size.x;
  const auto title=fit(kBold,em,label,size.x-U(6)-(symbol ? U(22) : 0));
  const float tw=text_w(kBold,em,title.c_str())+(symbol ? U(22) : 0);
  float x=p.x+(size.x-tw)*.5f; const float cy=p.y+size.y*.5f;
  if (symbol) { icon(dl,ic,{x+U(7),cy},U(15),C(fg,al)); x+=U(22); }
  text(dl,kBold,em,x,cy,title.c_str(),C(fg,al));
  return pressed;
}
// up to four buttons side by side across the content column (launcher: non-wide buttons share a line). Returns the index pressed or -1.
struct Btn { const char* id; const char* label; bool primary = false; int ic = kNone; bool danger = false; bool disabled = false; };
inline int button_line(const Btn* b, int n) {
  State& st = S(); const float gap = U(8), w = (st.colw - gap * float(n - 1)) / float(n), h = U(50); int pressed = -1;
  for (int i = 0; i < n; i++) { ImGui::SetCursorPosX(st.colx + float(i) * (w + gap)); if (button(b[i].id, b[i].label, ImVec2(w, h), b[i].primary, b[i].ic, b[i].danger, b[i].disabled)) pressed = i; if (i + 1 < n) ImGui::SameLine(0, 0); }
  return pressed;
}
inline void gap(float dp) { ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0)); ImGui::Dummy(ImVec2(1, U(dp))); ImGui::PopStyleVar(); }
// a text field (UE_FIELD: a caption above, a dark well with an mint outline when active)
inline bool text_field(const char* id, const char* caption, char* buf, size_t cap, const char* hint = nullptr, float lines = 0.f) {
  State& st = S(); ImGui::SetCursorPosX(st.colx);
  if (caption && *caption) { const ImVec2 p = ImGui::GetCursorScreenPos(); text(DL(), kBold, kSmall, p.x + U(4), p.y + U(8), caption, C(kText3)); ImGui::Dummy(ImVec2(st.colw, U(16))); ImGui::SetCursorPosX(st.colx); }
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, U(10)); ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, std::max(1.f, U(1.5f))); ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(U(12), U(10)));
  ImGui::PushStyleColor(ImGuiCol_FrameBg, V(kDeep, 0.95f)); ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, V(kDeep, 0.95f)); ImGui::PushStyleColor(ImGuiCol_FrameBgActive, V(kDeep, 1.f));
  ImGui::PushStyleColor(ImGuiCol_Border, V(kLine)); ImGui::PushStyleColor(ImGuiCol_Text, V(kGold)); ImGui::PushStyleColor(ImGuiCol_TextDisabled, V(kText3)); ImGui::PushStyleColor(ImGuiCol_TextSelectedBg, V(kTeal, 0.35f));
  ImGui::PushFont(font(kBold, line_px(kMid)));
  bool changed;
  if (lines > 0.f) changed = ImGui::InputTextMultiline(id, buf, cap, ImVec2(st.colw, line_px(kMid) * lines + U(20)));
  else { ImGui::SetNextItemWidth(st.colw); changed = hint && *hint ? ImGui::InputTextWithHint(id, hint, buf, cap) : ImGui::InputText(id, buf, cap); }
  if (ImGui::IsItemActive()) stroke(DL(), ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), U(10), U(1.5f), C(kTeal));
  ImGui::PopFont(); ImGui::PopStyleColor(7); ImGui::PopStyleVar(3);
  return changed;
}

// --- the hint bar's glyphs: generic letters in the four pad colours, or a key cap -----------------------------------
inline float hint(ImDrawList* dl, float x, float cy, const char* pad, const char* key, const char* what) {
  const float h = U(20); const bool use_pad = S().pad; const char* g = use_pad ? pad : key;
  if (use_pad && std::strlen(pad) == 1) {
    const unsigned c = pad[0] == 'A' ? kPadA : pad[0] == 'B' ? kPadB : pad[0] == 'X' ? kPadX : kPadY;
    dl->AddCircleFilled(ImVec2(x + h * 0.5f, cy), h * 0.5f, C(c), 20); text_c(dl, kBold, kSmall, x + h * 0.5f, cy, pad, C(0x0A0A14u)); x += h + U(6);
  } else {
    const float w = text_w(kBold, kSmall, g) + U(12);
    rr(dl, ImVec2(x, cy - h * 0.5f), ImVec2(x + w, cy + h * 0.5f), U(5), C(kSurf2)); stroke(dl, ImVec2(x, cy - h * 0.5f), ImVec2(x + w, cy + h * 0.5f), U(5), U(1), C(kLine));
    text(dl, kBold, kSmall, x + U(6), cy, g, C(kText)); x += w + U(6);
  }
  return text(dl, kReg, kSub, x, cy, what, C(kText2)) + U(16);
}
// Transient notices fit between the touch controls even for long messages.
inline void toast(ImDrawList* dl, const char* s, ImVec2 display, float alpha) {
  if (!s || !*s || alpha<=0.f) return;
  const float pad=U(16), symbol=U(28);
  const float maxw=std::min(display.x-U(16),std::max(U(240),display.x*.56f));
  const float tw=std::max(1.f,std::min(text_w(kBold,kMid,s),maxw-2*pad-symbol));
  const float th=wrap_h(kBold,kMid,s,tw+1.f), h=std::max(U(38),th+U(18)), w=tw+2*pad+symbol;
  const float x=(display.x-w)*.5f, y=std::max(U(12),display.y*.045f);
  rr(dl,{x,y},{x+w,y+h},U(7),C(kBg0,.97f*alpha));
  stroke(dl,{x,y},{x+w,y+h},U(7),U(1),C(kGold,.74f*alpha));
  eop::art::seal(*dl,{x+pad+U(8),y+h*.5f},U(11),alpha);
  const float px=line_px(kMid);
  dl->AddText(font(kBold,px),px,{std::round(x+pad+symbol),std::round(y+(h-th)*.5f)},C(kText,alpha),s,nullptr,tw+1.f);
}
// Keep the artwork and controls in separate regions. At large type sizes
// the rail becomes an icon strip, with the full page title still visible.
struct MenuLayout {
  float rail, hero, tab, top, bottom, inset;
  bool icons;
};
inline MenuLayout layout(ImVec2 d, int pages) {
  const bool icons=d.x<U(735);
  const float rail=icons ? U(66) : std::min(U(226),d.x*.262f);
  const float footer=S().touch && !S().pad ? 0 : U(35);
  const float header=std::max(U(76),min_touch()+U(18));
  const float avail=d.y-footer-U(14);
  const float ideal=icons ? U(54) : std::min(U(200),rail*.85f);
  const float smallest=icons ? U(48) : U(105);
  const float hero=std::clamp(avail-pages*std::max(U(35),min_touch()),smallest,ideal);
  const float tab=std::max(min_touch(),std::clamp((avail-hero)/pages,U(32),U(48)));
  return {rail,hero,tab,header,footer,icons?U(12):U(26),icons};
}

inline void panorama(ImDrawList* dl, ImVec2 d, const MenuLayout& l) {
  // Cover the previous frame completely even when the host continues playing.
  const float w=l.rail,h=l.hero,x=w*.5f,t=float(ImGui::GetTime());
  dl->AddRectFilledMultiColor({0,0},d,C(kBg1),C(kBg0),C(kDeep),C(kBg0));
  dl->AddRectFilled({0,0},{w,d.y},C(kBg0));
  dl->PushClipRect({0,0},{w,h},true);
  if (!l.icons) {
    const float horizon=(h-U(23))*.77f;
    eop::art::lake(*dl,{w,h},horizon,t);
    eop::art::eye(*dl,{x,horizon*.638f},std::min(horizon/239.f,w/335.f),t);
    constexpr char title[]="EYE OF PROVIDENCE";
    const float size=w>=U(211)?13.f:11.5f;
    const float tracking=std::clamp((w-U(28)-text_w(kBold,size,title))/16,0.f,U(1.9f))/S().s;
    const float x0=(w-tracking_width(size,tracking,title))*.5f;
    tracked(dl,size,tracking,x0,h-U(13),title,C(kIvory));
  } else {
    eop::art::seal(*dl,{x,h*.55f},std::min(w,h)*.39f);
  }
  dl->PopClipRect();
  dl->AddLine({w,.5f},{w,d.y},C(kLine,.85f));
}

}  // namespace nimbus::sagas::nui
