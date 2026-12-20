// SPDX-License-Identifier: GPL-3.0-only
// GameCube touch surface. All dimensions come from AndroidTouch's live hit
// geometry. No image uploads, extra render pass or per-title input paths.
#pragma once
#include "providence_ui.hpp"

namespace eop::gc_touch {
namespace ui = nimbus::sagas::nui;

constexpr ImU32 coral = IM_COL32(255, 146, 139, 255);
constexpr ImU32 orchid = IM_COL32(202, 172, 255, 255);
constexpr ImU32 frost = IM_COL32(212, 228, 250, 255);
constexpr ImU32 slate = IM_COL32(77, 92, 127, 255);
constexpr ImU32 deep = IM_COL32(13, 19, 43, 255);
constexpr ImU32 white = IM_COL32(247, 251, 255, 255);

inline ImU32 tint(ImU32 a, ImU32 b, float f) {
    return ImGui::ColorConvertFloat4ToU32(ImLerp(ImGui::ColorConvertU32ToFloat4(a),
                                                 ImGui::ColorConvertU32ToFloat4(b), f));
}

struct Surface {
    ImDrawList& dl;
    float opacity, scale;

    ImU32 ink(ImU32 color, float strength = 1.f) const {
        return (color & ~IM_COL32_A_MASK) |
            (ImU32(255.f * std::clamp(strength * opacity, 0.f, 1.f) + .5f) << IM_COL32_A_SHIFT);
    }
    // Shade only a shape just emitted by ImGui. Its antialiased edge keeps
    // its own coverage, including on the sloped corners of the stick gate.
    void shade(int begin, ImVec2 p, float ry, ImU32 top, ImU32 bottom) {
        ImGui::ShadeVertsLinearColorGradientKeepAlpha(&dl, begin, dl.VtxBuffer.Size,
            {p.x - .22f * ry, p.y - ry}, {p.x + .22f * ry, p.y + ry}, top, bottom);
    }
    void label(ImVec2 p, const char* text, float height, float width, ImU32 color) {
        if (!text || !*text) return;
        auto* font = ui::font(ui::kBold, height);
        float size = height;
        const auto bounds = font->CalcTextSizeA(size, FLT_MAX, 0.f, text);
        if (bounds.x > width) size *= width / bounds.x;
        const auto box = font->CalcTextSizeA(size, FLT_MAX, 0.f, text);
        const ImVec2 xy{std::round(p.x - box.x * .5f), std::round(p.y - box.y * .5f)};
        if (color != art::night)
            dl.AddText(font, size, {xy.x, xy.y + scale}, ink(art::night, .85f), text);
        dl.AddText(font, size, xy, ink(color, 1.48f), text);
    }
    void arc(ImVec2 p, float r, float from, float to, ImU32 color, float line) {
        dl.PathArcTo(p, r, from * art::tau, to * art::tau, 12);
        dl.PathStroke(color, 0, line);
    }

    // A contact compresses the cap and lights the inner lip, not the
    // surrounding playfield. All alpha follows the user's opacity setting.
    void key(ImVec2 p, float rx, float ry, ImU32 accent, float down,
             const char* name, bool bright, bool shoulder = false) {
        const float r = std::min(rx, ry);
        const float relief = r * .10f * (1.f - down);
        const float w = std::max(1.f, std::min(r * .05f, scale * 1.85f));
        const bool round = rx == ry;
        auto cap = [&](float pad, float dy, ImU32 color) {
            if (round) dl.AddCircleFilled({p.x, p.y + dy}, r + pad, color, 36);
            else dl.AddRectFilled({p.x - rx - pad, p.y - ry - pad + dy},
                                  {p.x + rx + pad, p.y + ry + pad + dy}, color, r + pad);
        };
        auto edge = [&](float pad, ImU32 color, float thick) {
            if (round) dl.AddCircle(p, r + pad, color, 36, thick);
            else dl.AddRect({p.x - rx - pad, p.y - ry - pad},
                            {p.x + rx + pad, p.y + ry + pad}, color, r + pad, 0, thick);
        };
        cap(1.6f * w, relief + w, ink(art::night, .84f));
        if (down > .04f) edge(3.2f * w, ink(accent, down * .74f), 2.7f * w);
        const float base = bright ? .86f : .15f;
        const float light = base + (.98f - base) * down;
        const int begin = dl.VtxBuffer.Size;
        cap(0.f, 0.f, ink(white, (bright ? 1.18f : .99f) + .24f * down));
        shade(begin, p, ry, tint(tint(slate, accent, light), white, .14f),
                            tint(deep, accent, light * (bright ? .78f : .58f)));
        edge(0, ink(tint(accent, white, .24f + .65f * down), 1.18f), w);
        if (round) {
            arc(p, r * .88f, .55f, .89f, ink(white, .64f), w);
            arc(p, r * .89f, .075f, .37f, ink(art::night, .45f), w * 1.32f);
        } else if (rx > ry) {
            dl.AddLine({p.x - rx + r, p.y - ry + 2*w}, {p.x + rx - r, p.y - ry + 2*w},
                       ink(white, .52f), w);
        } else {
            dl.AddLine({p.x - rx + 2*w, p.y - ry + r}, {p.x - rx + 2*w, p.y + ry - r},
                       ink(white, .52f), w);
        }
        if (shoulder && name && std::strlen(name) == 1) {
            const float side = *name == 'L' ? -1.f : 1.f;
            for (int k = 0; k < 3; ++k) {
                const float x = p.x + side * (rx - r * (.45f + k * .18f));
                dl.AddLine({x - side*r*.04f,p.y - r*.18f}, {x + side*r*.04f,p.y + r*.18f},
                           ink(accent, .68f), w);
            }
            p.x -= side * .18f * r;
        }
        const float fs = round ? r * 1.04f : (name && std::strlen(name) >= 3 ? .97f : 1.28f) * r;
        label(p, name, fs, rx * 1.58f, bright || down > .65f ? art::night : white);
    }

    // The secondary face keys bend around A. A rounded tab is bent in
    // local coordinates, then rotated as a whole for the vertical key.
    void wing(ImVec2 p, float r, bool vertical, float down, const char* name) {
        const float w=std::max(1.f, .044f*r);
        auto points=[&](float pad, float drop, ImVec2* out) {
            int n=0;
            const float cap=.655f*r+pad, half=.62f*r;
            auto pt=[&](float x,float y) {
                const float bend=x/r;
                y+=r*(.19f*bend*bend-.145f-.115f*bend);
                out[n++] = vertical ? ImVec2{p.x-y,p.y+x+drop} : ImVec2{p.x+x,p.y+y+drop};
            };
            // Two long edges with round ends. Both fit the same 2.4 hit area.
            for(int sign:{1,-1}) {
                for(int i=0;i<7;++i)pt(sign*half*(i/3.5f-1.f),-sign*cap);
                for(int i=0;i<10;++i) {
                    const float theta=(i*.05f-.25f)*art::tau;
                    pt(sign*(half+cap*std::cos(theta)),sign*cap*std::sin(theta));
                }
            }
            return n;
        };
        ImVec2 contour[34];
        int n=points(w,r*.088f*(1.f-down)+w,contour);
        dl.AddConcavePolyFilled(contour,n,ink(art::night,.92f));
        if (down>.04f) {
            n=points(w*3,0.f,contour);
            dl.AddPolyline(contour,n,ink(art::mint,down*.77f),ImDrawFlags_Closed,w*2.5f);
        }
        n=points(0,0,contour);
        const int start=dl.VtxBuffer.Size;
        dl.AddConcavePolyFilled(contour,n,ink(white,1.14f+down*.18f));
        shade(start,p,r,tint(slate,art::mint,.12f+down*.88f),
                        tint(deep,art::mint,down*.62f));
        dl.AddPolyline(contour,n,ink(tint(frost,art::mint,down),1.16f),ImDrawFlags_Closed,w);
        n=points(-2*w,0.f,contour);
        dl.AddPolyline(contour+1,7,ink(white,.47f),0,w*.88f);
        label({p.x+(vertical?.092f*r:0),p.y-(vertical?0:.092f*r)},name,
              r*1.1f,r*(vertical?1.10f:1.95f),down>.67f?art::night:white);
    }

    void stick(ImVec2 p, float r, float x, float y, float down, bool camera) {
        const auto hue = camera ? art::gold : art::mint;
        const float w = std::max(1.f, r*.022f);
        const float dist = std::min(1.f, std::hypot(x, y));
        // Cut the eight directions into a translucent octagonal socket.
        const float a = .41421356f;
        constexpr int n = 8;
        const ImVec2 oct[n] = {{-a,-1},{a,-1},{1,-a},{1,a},{a,1},{-a,1},{-1,a},{-1,-a}};
        ImVec2 gate[n];
        for (int i=0; i<n; ++i) gate[i] = {p.x+oct[i].x*r*.92388f, p.y+oct[i].y*r*.92388f};
        dl.AddConvexPolyFilled(gate, n, ink(deep, .73f));
        dl.AddPolyline(gate, n, ink(art::night, 1.2f), ImDrawFlags_Closed, w * 2.85f);
        dl.AddPolyline(gate, n, ink(hue, .92f+down*.5f), ImDrawFlags_Closed, w);
        dl.AddCircle(p, r*.73f, ink(frost,.28f), 36, w*.7f);
        for (int i=0; i<n; ++i) {
            float dx = (oct[i].x + oct[(i+1)%8].x)*.5f;
            float dy = (oct[i].y + oct[(i+1)%8].y)*.5f;
            const bool aligned = x*dx - y*dy > .85f*dist && dist>.1f;
            dl.AddLine({p.x+dx*r*.78f,p.y+dy*r*.78f}, {p.x+dx*r*.91f,p.y+dy*r*.91f},
                       ink(hue, aligned ? 1.5f : i%2 ? .47f : .95f), aligned ? w*2.5f : w*1.3f);
        }
        const ImVec2 center{p.x + x*r*.56f, p.y - y*r*.56f};
        if (dist>.10f) {
            const float d = std::atan2(-y,x) / art::tau;
            arc(p, r*.81f, d-.059f, d+.059f, ink(hue,1.4f), 2.8f*w);
            dl.AddLine(p,center,ink(hue,.60f),r*.18f);
        }
        const float cap=r*(camera?.51f:.48f)*(1.f-.04f*down);
        dl.AddCircleFilled({center.x, center.y+cap*.10f},cap+w*2,ink(art::night,1.18f),32);
        const int start=dl.VtxBuffer.Size;
        dl.AddCircleFilled(center,cap,ink(white,1.30f),32);
        const auto pale = camera ? art::gold : tint(frost,art::mint,down*.67f);
        shade(start,center,cap,tint(pale,white,.32f),tint(slate,pale,camera?.58f:.16f));
        dl.AddCircle(center,cap,ink(pale,1.42f),32,1.23f*w);
        if (camera) {
            label(center,"C",cap*1.29f,cap*1.5f,art::night);
        } else {
            dl.AddCircle(center,cap*.74f,ink(deep,.48f),28,w*.86f);
            dl.AddCircle(center,cap*.55f,ink(deep,.42f),24,w*.86f);
            art::star(dl,center,cap*.32f,ink(art::night,.98f));
        }
    }

    void dpad(ImVec2 p, float r, unsigned mask) {
        const float b=.346f, c=.24f, h=.90f;
        ImVec2 arm[20]={{-c,-1},{c,-1},{b,-h},{b,-b},{h,-b},
                        {1,-c},{1,c},{h,b},{b,b},{b,h},
                        {c,1},{-c,1},{-b,h},{-b,b},{-h,b},
                        {-1,c},{-1,-c},{-h,-b},{-b,-b},{-b,-h}};
        for (auto& q:arm) q={p.x + q.x*r, p.y + q.y*r};
        const float w=std::max(1.f,r*.026f);
        const int start=dl.VtxBuffer.Size;
        dl.AddConcavePolyFilled(arm,20,ink(white,1.18f));
        shade(start,p,r,tint(slate,deep,.39f),deep);
        dl.AddPolyline(arm,20,ink(art::night,.80f),ImDrawFlags_Closed,2.8f*w);
        dl.AddPolyline(arm,20,ink(frost,1.f),ImDrawFlags_Closed,w);
        constexpr unsigned bit[4]={8,2,4,1};
        constexpr ImVec2 dir[4]={{0,-1},{1,0},{0,1},{-1,0}};
        for (int i=0; i<4; ++i) {
            const auto [x,y]=dir[i];
            auto at=[&](float length,float side) {
                return ImVec2{p.x+r*(length*x-side*y), p.y+r*(length*y+side*x)};
            };
            const bool lit=(mask&bit[i])!=0;
            if (lit) {
                const ImVec2 poly[]={at(.25f,-.30f),at(.89f,-.30f),at(.96f,-.23f),
                     at(.96f,.23f),at(.89f,.30f),at(.25f,.30f)};
                dl.AddConvexPolyFilled(poly,6,ink(art::mint,1.45f));
            }
            const ImU32 color = lit ? ink(art::night,1.5f) : ink(white,1.26f);
            dl.AddTriangleFilled(at(.84f,0),at(.60f,.154f),at(.60f,-.154f),color);
        }
        dl.AddCircleFilled(p,r*.178f,ink(art::night,.87f),20);
        dl.AddCircle(p,r*.182f,ink(frost,.54f),20,w*.7f);
    }

    void fastForward(ImVec2 p, float r, float down) {
        key(p,r*1.75f,r,art::mint,down,nullptr,false);
        const auto color = ink(down>.65f ? art::night : art::mint,1.5f);
        for (float d : {-.38f,.38f}) {
            const float x=p.x+d*r;
            dl.AddTriangleFilled({x-r*.32f,p.y-r*.42f},{x+r*.34f,p.y},{x-r*.32f,p.y+r*.42f},color);
        }
    }
};
} // namespace eop::gc_touch
