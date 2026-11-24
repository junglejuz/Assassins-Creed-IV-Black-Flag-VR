#pragma once
// AC4VR panel look - "Animus Data Card" (2026-11-26, JJ). Black Flag's OWN pause screen: deep teal-black glass, drifting data dust and a
// glowing hologram floor, gold corner brackets, the gold gradient selection bar, a brass compass rose as the watermark (the one
// nautical touch), one face (Bahnschrift). Widgets and layout: the shared kit (vr_panel_kit.hpp, VR_Modding/shared/).
#include "game/ac4/vr_panel_kit.hpp"

namespace ac4::panel_theme {
using namespace vrpanel;

inline void ac4_backdrop(ImDrawList* dl, ImVec2 p, ImVec2 s, double t) {
    const float floorY = p.y + s.y * .78f;
    dl->AddRectFilledMultiColor(ImVec2(p.x, floorY), ImVec2(p.x + s.x, p.y + s.y), col(kBgLow, 0), col(kBgLow, 0), col(kBgTop, 200), col(kBgTop, 200));
    // hologram floor: a soft cyan glow band and a dense field of points receding to the horizon
    dl->AddRectFilledMultiColor(ImVec2(p.x, floorY - 40), ImVec2(p.x + s.x, floorY), col(kCyan, 0), col(kCyan, 0), col(kCyan, 26), col(kCyan, 26));
    dl->AddRectFilledMultiColor(ImVec2(p.x, floorY), ImVec2(p.x + s.x, floorY + 60), col(kCyan, 26), col(kCyan, 26), col(kCyan, 0), col(kCyan, 0));
    for (uint32_t i = 0; i < 420; ++i) {
        const float u = hash01(i * 3 + 1), v = hash01(i * 3 + 2), w = hash01(i * 3 + 3);
        const float depth = v * v;                                   // more points near the horizon
        const float y = floorY + depth * (s.y - (floorY - p.y)) * .95f;
        const float drift = float(std::fmod(t * (4.0 + 10.0 * depth) + u * s.x, double(s.x)));
        const float x = p.x + drift;
        const float r = .7f + 1.8f * depth * w;
        dl->AddCircleFilled(ImVec2(x, y), r, col(kCyan, int(40 + 150 * (1 - depth) * w)), 6);
    }
    // floating dust and soft bokeh above the floor, slowly rising
    for (uint32_t i = 0; i < 140; ++i) {
        const float u = hash01(i * 7 + 11), v = hash01(i * 7 + 12), w = hash01(i * 7 + 13);
        const float y = p.y + float(std::fmod(double(v) * (floorY - p.y) - t * (3.0 + 6.0 * w) + (floorY - p.y) * 4, double(floorY - p.y)));
        const float x = p.x + u * s.x + 8.0f * std::sin(float(t) * .3f + i);
        if (i % 17 == 0) dl->AddCircleFilled(ImVec2(x, y), 14 + 22 * w, col(kCyan, 10), 24);
        else dl->AddCircleFilled(ImVec2(x, y), .8f + 1.4f * w, col(kCyan, int(30 + 90 * w)), 6);
    }
    for (int k = 0; k < 36; ++k) dl->AddCircleFilled(ImVec2(p.x + s.x * .30f, p.y + 40), 540.0f - k * 14.0f, col(kCyan, 1), 96);   // light behind the title
}

// A large hairline compass rose (watermark in the empty part of the section list): two rings, 64 ticks, eight points, N.
inline void ac4_compass(ImDrawList* dl, ImVec2 c, float r, int a) {
    dl->AddCircle(c, r, col(kGold, a), 96, 1.2f); dl->AddCircle(c, r * .93f, col(kGold, a / 2), 96, 1.0f); dl->AddCircle(c, r * .30f, col(kGold, a / 2), 48, 1.0f);
    for (int i = 0; i < 64; ++i) { const float ang = i * 6.2831853f / 64, l = (i % 8 == 0) ? .16f : (i % 2 ? .04f : .08f);
        const ImVec2 d(std::sin(ang), -std::cos(ang)); dl->AddLine(ImVec2(c.x + d.x * r * .93f, c.y + d.y * r * .93f), ImVec2(c.x + d.x * r * (.93f - l), c.y + d.y * r * (.93f - l)), col(kGold, a), 1.0f); }
    for (int i = 0; i < 8; ++i) { const float ang = i * .785398f, len = (i & 1) ? r * .48f : r * .80f, w = r * ((i & 1) ? .06f : .09f);
        const ImVec2 d(std::sin(ang), -std::cos(ang)), sd(std::cos(ang), std::sin(ang));
        const ImVec2 tri[4] = {ImVec2(c.x + d.x * len, c.y + d.y * len), ImVec2(c.x + sd.x * w, c.y + sd.y * w), c, ImVec2(c.x - sd.x * w, c.y - sd.y * w)};
        dl->AddPolyline(tri, 4, col(kGold, i == 0 ? a * 2 : a), ImDrawFlags_Closed, 1.0f);
        dl->AddLine(tri[0], c, col(kGold, a / 2), 1.0f); }
    const float fs = r * .16f; dl->AddText(F(), fs, ImVec2(c.x - text_w(fs, "N") * .5f, c.y - r - fs - 6), col(kGold, a * 2), "N");
}


inline void apply(ImGuiIO& io) {
    Look& l = L();
    const int bgTop[3]{6, 15, 18}, bgLow[3]{12, 36, 41}, card[3]{5, 14, 17}, text[3]{232, 237, 233}, dim[3]{136, 160, 160};
    const int hair[3]{150, 205, 205}, gold[3]{228, 184, 92}, goldDk[3]{150, 106, 40}, cyan[3]{104, 214, 208};
    for (int i = 0; i < 3; ++i) { l.bgTop[i] = bgTop[i]; l.bgLow[i] = bgLow[i]; l.card[i] = card[i]; l.text[i] = text[i]; l.dim[i] = dim[i];
        l.hair[i] = hair[i]; l.accent[i] = gold[i]; l.accentDk[i] = goldDk[i]; l.glow[i] = cyan[i]; }
    l.faceFile = "C:\\Windows\\Fonts\\bahnschrift.ttf"; l.displayFile = nullptr; l.corner = 22.0f; l.cardAlpha = 190;
    l.backdrop = &ac4_backdrop; l.watermark = &ac4_compass;
    vrpanel::apply(io);
}

} // namespace ac4::panel_theme
