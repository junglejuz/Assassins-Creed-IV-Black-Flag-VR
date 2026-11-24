#pragma once
// ACBVR panel theme - "Roma 1500" (JJ 2026-11-20: "The VR panel should be customized the way that AC Unity and Origins one is").
// Ported from ACUVR's panel_theme.hpp (same functions and layout, so the panels behave alike). Direction: a Brotherhood
// dossier in Rome by night - charcoal ground, bone-white text, Animus ice blue for focus, ASSASSIN RED for "on", aged gold for
// titles and rules. Signature: each section tab carries a red diamond in a gold ring at its left (an Animus data shard); the
// chosen tab's diamond is filled. No game logos or marks. Names kept from the ACUVR file (kVerdigris = the "on" colour etc.)
// so the panel code ports unchanged.
#include <imgui.h>
#include <cmath>
#include <cstdarg>
#include <cstdlib>
#include <cstdio>
#include <cstring>

namespace acb::panel_theme {

// palette (names are what they are in the theme)
inline ImU32 rgba(int r, int g, int b, int a = 255) { return IM_COL32(r, g, b, a); }
inline ImVec4 v4(int r, int g, int b, float a = 1.0f) { return ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, a); }
constexpr int kInk[3]       {21, 20, 22};     // #151416 charcoal ground
constexpr int kField[3]     {38, 36, 38};     // #262426 fields
constexpr int kSlate[3]     {70, 104, 122};   // #46687A Animus ice: focus / hover
constexpr int kVerdigris[3] {196, 52, 56};    // #C43438 Assassin red: "on"
constexpr int kBrass[3]     {186, 150, 92};   // #BA965C aged gold: titles, rules
constexpr int kParchment[3] {234, 229, 218};  // #EAE5DA bone-white text
constexpr int kStone[3]     {146, 140, 130};  // #928C82 hints
constexpr int kSeal[3]      {168, 30, 36};    // #A81E24 the diamond

struct Fonts { ImFont* body = nullptr; ImFont* display = nullptr; ImFont* note = nullptr; };
inline Fonts& fonts() { static Fonts f; return f; }
constexpr float kBody = 25.0f, kDisplay = 30.0f, kTitle = 44.0f, kSmall = 20.0f;

inline void apply(ImGuiIO& io) {
    Fonts& f = fonts();
    // Georgia Bold (an 18th-century style serif) for display, Segoe UI Semibold for reading, Bahnschrift for hints.
    f.body    = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\seguisb.ttf", kBody);
    f.display = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\georgiab.ttf", kDisplay);
    if (!f.display) f.display = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\palab.ttf", kDisplay);
    f.note    = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\bahnschrift.ttf", kSmall);
    if (!f.body) f.body = io.Fonts->AddFontDefault();
    if (!f.display) f.display = f.body;
    if (!f.note) f.note = f.body;
    io.FontDefault = f.body;

    ImGuiStyle& st = ImGui::GetStyle();
    ImGui::StyleColorsDark();
    st.FontSizeBase = kBody;
    st.WindowPadding = ImVec2(28, 24);
    st.FramePadding = ImVec2(14, 9);
    st.ItemSpacing = ImVec2(14, 14);
    st.ItemInnerSpacing = ImVec2(12, 8);
    st.GrabMinSize = 26;
    st.ScrollbarSize = 18;
    st.WindowRounding = 0; st.ChildRounding = 4; st.FrameRounding = 3; st.GrabRounding = 3; st.PopupRounding = 4;
    st.ScrollbarRounding = 4;
    st.WindowBorderSize = 0; st.ChildBorderSize = 0; st.FrameBorderSize = 1;
    ImVec4* c = st.Colors;
    c[ImGuiCol_Text]                 = v4(kParchment[0], kParchment[1], kParchment[2]);
    c[ImGuiCol_TextDisabled]         = v4(kStone[0], kStone[1], kStone[2]);
    c[ImGuiCol_WindowBg]             = v4(kInk[0], kInk[1], kInk[2]);
    c[ImGuiCol_ChildBg]              = v4(0, 0, 0, 0.0f);
    c[ImGuiCol_Border]               = v4(kBrass[0], kBrass[1], kBrass[2], 0.28f);
    c[ImGuiCol_FrameBg]              = v4(kField[0], kField[1], kField[2]);
    c[ImGuiCol_FrameBgHovered]       = v4(kSlate[0], kSlate[1], kSlate[2], 0.60f);
    c[ImGuiCol_FrameBgActive]        = v4(kSlate[0], kSlate[1], kSlate[2], 0.90f);
    c[ImGuiCol_CheckMark]            = v4(kVerdigris[0], kVerdigris[1], kVerdigris[2]);
    c[ImGuiCol_SliderGrab]           = v4(kBrass[0], kBrass[1], kBrass[2]);
    c[ImGuiCol_SliderGrabActive]     = v4(kParchment[0], kParchment[1], kParchment[2]);
    c[ImGuiCol_Button]               = v4(kField[0], kField[1], kField[2]);
    c[ImGuiCol_ButtonHovered]        = v4(kSlate[0], kSlate[1], kSlate[2], 0.80f);
    c[ImGuiCol_ButtonActive]         = v4(kVerdigris[0], kVerdigris[1], kVerdigris[2], 0.85f);
    c[ImGuiCol_Header]               = v4(kSlate[0], kSlate[1], kSlate[2], 0.45f);
    c[ImGuiCol_HeaderHovered]        = v4(kSlate[0], kSlate[1], kSlate[2], 0.70f);
    c[ImGuiCol_HeaderActive]         = v4(kSlate[0], kSlate[1], kSlate[2], 0.90f);
    c[ImGuiCol_Separator]            = v4(kBrass[0], kBrass[1], kBrass[2], 0.30f);
    c[ImGuiCol_ScrollbarBg]          = v4(0, 0, 0, 0.0f);
    c[ImGuiCol_ScrollbarGrab]        = v4(kStone[0], kStone[1], kStone[2], 0.55f);
    c[ImGuiCol_ScrollbarGrabHovered] = v4(kBrass[0], kBrass[1], kBrass[2], 0.70f);
    c[ImGuiCol_ScrollbarGrabActive]  = v4(kBrass[0], kBrass[1], kBrass[2]);
    c[ImGuiCol_NavCursor]            = v4(kBrass[0], kBrass[1], kBrass[2]);
}

// Letter-spaced text (display face) at a position; returns the width drawn.
inline float spaced(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, ImU32 col, const char* s, float track) {
    float x = pos.x;
    char one[5]{};
    for (const char* p = s; *p; ) {
        const int n = (static_cast<unsigned char>(*p) < 0x80) ? 1 : (static_cast<unsigned char>(*p) < 0xE0 ? 2 : 3);
        std::memcpy(one, p, n); one[n] = 0;
        dl->AddText(font, size, ImVec2(x, pos.y), col, one);
        x += font->CalcTextSizeA(size, 1e9f, 0.0f, one).x + track;
        p += n;
    }
    return x - pos.x - track;
}
inline float spaced_width(ImFont* font, float size, const char* s, float track) {
    float w = 0; int n = 0; char one[5]{};
    for (const char* p = s; *p; ++n) {
        const int k = (static_cast<unsigned char>(*p) < 0x80) ? 1 : (static_cast<unsigned char>(*p) < 0xE0 ? 2 : 3);
        std::memcpy(one, p, k); one[k] = 0; w += font->CalcTextSizeA(size, 1e9f, 0.0f, one).x; p += k;
    }
    return w + track * (n > 0 ? n - 1 : 0);
}

// The emblem: a gold ring around a red diamond (an Animus data shard). Chosen: the diamond filled red with a gold edge and a
// small bone highlight; otherwise only its outline, faint.
inline void wax_seal(ImDrawList* dl, ImVec2 c, float r, bool pressed, bool hot) {
    dl->AddCircle(c, r * 0.95f, pressed ? rgba(kBrass[0], kBrass[1], kBrass[2]) : rgba(kBrass[0], kBrass[1], kBrass[2], hot ? 170 : 90), 28, 1.8f);
    const float d = r * 0.62f;
    const ImVec2 q[4] = {ImVec2(c.x, c.y - d), ImVec2(c.x + d * 0.72f, c.y), ImVec2(c.x, c.y + d), ImVec2(c.x - d * 0.72f, c.y)};
    if (pressed) {
        dl->AddConvexPolyFilled(q, 4, rgba(kSeal[0], kSeal[1], kSeal[2]));
        dl->AddPolyline(q, 4, rgba(kBrass[0], kBrass[1], kBrass[2]), ImDrawFlags_Closed, 1.4f);
        dl->AddLine(ImVec2(c.x - d * 0.25f, c.y - d * 0.35f), ImVec2(c.x, c.y - d * 0.7f), rgba(kParchment[0], kParchment[1], kParchment[2], 160), 1.4f);
    } else {
        dl->AddConvexPolyFilled(q, 4, rgba(kSeal[0], kSeal[1], kSeal[2], hot ? 120 : 45));
        dl->AddPolyline(q, 4, rgba(kParchment[0], kParchment[1], kParchment[2], hot ? 150 : 70), ImDrawFlags_Closed, 1.2f);
    }
}

// The signature: a parchment label tab with a wax seal at its left; the chosen tab's seal is pressed.
inline bool cartouche(const char* id, const char* label, bool chosen, ImVec2 size) {
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton(id, size);
    const bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float seal_r = size.y * 0.36f;
    const ImVec2 a(p.x + seal_r, p.y + 4), b(p.x + size.x, p.y + size.y - 4);
    // the label: parchment when chosen, a dark field otherwise; a clipped corner at the right (a cut ribbon)
    const float cut = 14.0f;
    ImVec2 band[5] = {a, ImVec2(b.x - cut, a.y), ImVec2(b.x, (a.y + b.y) * 0.5f), ImVec2(b.x - cut, b.y), ImVec2(a.x, b.y)};
    dl->AddConvexPolyFilled(band, 5, chosen ? rgba(kParchment[0], kParchment[1], kParchment[2])
                                            : hot ? rgba(kSlate[0], kSlate[1], kSlate[2], 170) : rgba(kField[0], kField[1], kField[2]));
    dl->AddPolyline(band, 5, chosen ? rgba(kBrass[0], kBrass[1], kBrass[2]) : rgba(kBrass[0], kBrass[1], kBrass[2], hot ? 220 : 90),
                    ImDrawFlags_Closed, chosen ? 2.0f : 1.2f);
    wax_seal(dl, ImVec2(p.x + seal_r + 4, p.y + size.y * 0.5f), seal_r, chosen, hot);
    ImFont* f = fonts().display;
    const float fs = 21.0f, track = 2.4f;
    const float tx = p.x + seal_r * 2.0f + 18;
    spaced(dl, f, fs, ImVec2(tx, p.y + (size.y - fs) * 0.5f - 1),
           chosen ? rgba(kInk[0], kInk[1], kInk[2]) : rgba(kParchment[0], kParchment[1], kParchment[2], hot ? 255 : 210), label, track);
    return pressed;
}

// Section title: letter-spaced brass display face over a double rule (a printed broadsheet's head rule).
inline void section_title(const char* title, const char* line) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    spaced(dl, fonts().display, kDisplay, p, rgba(kBrass[0], kBrass[1], kBrass[2]), title, 4.0f);
    const float y = p.y + kDisplay + 10;
    dl->AddLine(ImVec2(p.x, y), ImVec2(p.x + w, y), rgba(kBrass[0], kBrass[1], kBrass[2], 120), 1.6f);
    dl->AddLine(ImVec2(p.x, y + 4), ImVec2(p.x + w, y + 4), rgba(kBrass[0], kBrass[1], kBrass[2], 50), 1.0f);
    ImGui::Dummy(ImVec2(w, kDisplay + 22));
    if (line && *line) { ImGui::PushFont(fonts().note, kSmall); ImGui::TextColored(v4(kStone[0], kStone[1], kStone[2]), "%s", line); ImGui::PopFont(); }
}

// Small group label inside a section.
inline void group(const char* label) {
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::PushFont(fonts().note, kSmall);
    ImGui::TextColored(v4(kBrass[0], kBrass[1], kBrass[2], 0.9f), "%s", label);
    ImGui::PopFont();
}

// A hint line under a control.
inline void hint(const char* fmt, ...) {
    char buf[256]; va_list ap; va_start(ap, fmt); std::vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    ImGui::PushFont(fonts().note, kSmall);
    ImGui::TextColored(v4(kStone[0], kStone[1], kStone[2]), "%s", buf);
    ImGui::PopFont();
}

// Status pill: verdigris when on, stone outline when off.
inline void pill(const char* text, bool on) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImFont* f = fonts().note;
    const ImVec2 ts = f->CalcTextSizeA(kSmall, 1e9f, 0.0f, text);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImVec2 s(ts.x + 28, kSmall + 12);
    if (on) dl->AddRectFilled(p, ImVec2(p.x + s.x, p.y + s.y), rgba(kVerdigris[0], kVerdigris[1], kVerdigris[2], 60), 4.0f);
    dl->AddRect(p, ImVec2(p.x + s.x, p.y + s.y), on ? rgba(kVerdigris[0], kVerdigris[1], kVerdigris[2]) : rgba(kStone[0], kStone[1], kStone[2], 160), 4.0f, 0, 1.5f);
    dl->AddCircleFilled(ImVec2(p.x + 12, p.y + s.y * 0.5f), 4.0f, on ? rgba(kVerdigris[0], kVerdigris[1], kVerdigris[2]) : rgba(kStone[0], kStone[1], kStone[2]));
    dl->AddText(f, kSmall, ImVec2(p.x + 21, p.y + 6), on ? rgba(kParchment[0], kParchment[1], kParchment[2]) : rgba(kStone[0], kStone[1], kStone[2]), text);
    ImGui::Dummy(s);
}

// The frame: night ink with a faint slate glow from below, a double brass border with corner rosettes, the title band.
inline void backdrop(const char* title, const char* sub) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetWindowPos(), s = ImGui::GetWindowSize();
    dl->AddRectFilledMultiColor(p, ImVec2(p.x + s.x, p.y + s.y), rgba(kInk[0], kInk[1], kInk[2]), rgba(kInk[0], kInk[1], kInk[2]),
                                rgba(38, 30, 32), rgba(38, 30, 32));
    dl->AddRect(ImVec2(p.x + 10, p.y + 10), ImVec2(p.x + s.x - 10, p.y + s.y - 10), rgba(kBrass[0], kBrass[1], kBrass[2], 110), 0.0f, 0, 1.2f);
    dl->AddRect(ImVec2(p.x + 15, p.y + 15), ImVec2(p.x + s.x - 15, p.y + s.y - 15), rgba(kBrass[0], kBrass[1], kBrass[2], 45), 0.0f, 0, 1.0f);
    const ImVec2 corners[4] = {ImVec2(p.x + 15, p.y + 15), ImVec2(p.x + s.x - 15, p.y + 15), ImVec2(p.x + 15, p.y + s.y - 15), ImVec2(p.x + s.x - 15, p.y + s.y - 15)};
    for (const ImVec2& c : corners) {   // small brass rosettes
        dl->AddCircleFilled(c, 5.0f, rgba(kBrass[0], kBrass[1], kBrass[2]));
        dl->AddCircle(c, 9.0f, rgba(kBrass[0], kBrass[1], kBrass[2], 120), 16, 1.0f);
    }
    // title band: a small pressed seal, then the title
    const float tx = p.x + 32, ty = p.y + 26;
    wax_seal(dl, ImVec2(tx + 20, ty + kTitle * 0.5f + 2), 19.0f, true, false);
    const float tw = spaced(dl, fonts().display, kTitle, ImVec2(tx + 52, ty), rgba(kBrass[0], kBrass[1], kBrass[2]), title, 7.0f);
    if (sub) spaced(dl, fonts().note, kSmall, ImVec2(tx + 52 + tw + 18, ty + kTitle - kSmall - 6), rgba(kStone[0], kStone[1], kStone[2]), sub, 3.0f);
    const float ly = ty + kTitle + 14;
    dl->AddLine(ImVec2(p.x + 32, ly), ImVec2(p.x + s.x - 32, ly), rgba(kBrass[0], kBrass[1], kBrass[2], 130), 1.6f);
    dl->AddLine(ImVec2(p.x + 32, ly + 4), ImVec2(p.x + s.x - 32, ly + 4), rgba(kBrass[0], kBrass[1], kBrass[2], 50), 1.0f);
}

// Whole-panel layout: title band, the seal rail on the left, the chosen section on the right, a note line at the foot.
// begin() returns the tab to draw; call end() after the section's widgets.
constexpr float kRailW = 260.0f, kTabH = 60.0f, kHeadH = 112.0f, kFootH = 54.0f;
inline int begin(const char* title, const char* sub, const char* const* tabs, int count, int& tab) {
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
    ImGui::Begin("AC4VR", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground);
    backdrop(title, sub);
    ImGui::SetCursorPos(ImVec2(32, kHeadH));
    const float h = ImGui::GetIO().DisplaySize.y - kHeadH - kFootH;
    // NAVFLAT (ACOVR, JJ 2026-11-19): both boxes flattened into the panel window so the D-pad reaches tabs and settings.
    ImGui::BeginChild("rail", ImVec2(kRailW, h), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoScrollbar);
    for (int i = 0; i < count; ++i) {
        char id[32]; std::snprintf(id, sizeof id, "##tab%d", i);
        if (cartouche(id, tabs[i], tab == i, ImVec2(kRailW - 8, kTabH))) tab = i;
        ImGui::Dummy(ImVec2(0, 2));
    }
    ImGui::EndChild();
    ImGui::SameLine(0, 28);
    ImGui::BeginChild("section", ImVec2(ImGui::GetIO().DisplaySize.x - kRailW - 32 - 28 - 32, h), ImGuiChildFlags_NavFlattened);
    return tab;
}
inline void end(const char* note) {
    ImGui::EndChild();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetWindowPos(), s = ImGui::GetWindowSize();
    const float y = p.y + s.y - kFootH + 4;
    dl->AddLine(ImVec2(p.x + 32, y), ImVec2(p.x + s.x - 32, y), rgba(kBrass[0], kBrass[1], kBrass[2], 70), 1.0f);
    if (note && *note) dl->AddText(fonts().note, kSmall, ImVec2(p.x + 34, y + 12), rgba(kStone[0], kStone[1], kStone[2]), note);
    ImGui::End();
}

} // namespace acb::panel_theme
