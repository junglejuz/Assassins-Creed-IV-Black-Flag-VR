// AC4VR panel layout - "Animus Data Card" (2026-11-26 redesign, JJ). Five sections a player uses (VIEW / PICTURE / HUD & MENUS /
// LOOK / HELP) and a quiet TESTS item at the foot of the list. Labels say what the player sees (memory panel-labels-plain).
#include "game/ac4/ac4_panel_ui.hpp"
#include "game/ac4/ac4_panel_theme.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace ac4::panel {
namespace th = ::ac4::panel_theme;
namespace {
const char* kTabs[] = {"VIEW", "PICTURE", "HUD & MENUS", "LOOK", "HELP", "TESTS"};
constexpr int kTabCount = 6, kQuietFrom = 5;
const char* kDlssNames[] = {"DLAA", "Ultra Quality", "Quality", "Balanced", "Performance"};
int g_tab = 0; bool g_focus = true;
void focus_next() { if (g_focus) { th::request_focus(); g_focus = false; } }   // FOCUSFIX: the next control claims the cursor
void section_window(PanelApi& a);   // VIEW's 3D-screen block (below)

void section_view(PanelApi& a) {
    th::begin_card(th::card_w(), th::card_h(), "SECTION 01", "View", "3D, where straight ahead is, and your size in the world.");
    bool v = a.on3d(); focus_next();
    if (th::toggle_row("##3d", "3D in the headset", "Off: the game shows as a flat screen in front of you.", &v)) a.set_on3d(v);
    if (th::button_row("##rc", "Re-centre", "Look straight ahead, then press.", "Re-centre")) { a.recentre(); std::snprintf(a.note(), 160, "VIEW RE-CENTRED"); }
    bool lvl = a.level_horizon();
    if (th::toggle_row("##lvl", "Keep the horizon level", "Your head does the looking up and down; the game camera's tilt is ignored.", &lvl)) a.set_level_horizon(lvl);
    bool l3 = a.load_3d();
    if (th::toggle_row("##l3", "Loading room in 3D", "Off: loading shows as a floating screen.", &l3)) a.set_load_3d(l3);
    int ws = int(a.world_scale() * 100 + .5f);
    if (th::slider_row("##ws", "Your size in the world", "Higher: you are bigger and the world looks smaller.", &ws, 50, 200, "%d %%")) a.set_world_scale(ws * .01f);
    th::group("CAMERA POSITION");
    static const char* names[6] = {"Left / right", "Down / up", "Back / forward", "Look down / up", "Turn left / right", "Tilt left / right"};
    for (int i = 0; i < 6; ++i) {
        const bool pos = i < 3; int v2 = int(std::lround(pos ? a.cam_offset(i) * 100 : a.cam_offset(i)));
        char id[16]; std::snprintf(id, sizeof id, "##co%d", i);
        if (th::slider_row(id, names[i], nullptr, &v2, pos ? -400 : -90, pos ? 400 : 90, pos ? "%d cm" : "%d\xC2\xB0")) a.set_cam_offset(i, pos ? v2 * .01f : float(v2));
    }
    if (th::button_row("##cr", "Camera back to normal", "Moves and turns are saved for the next start.", "Reset")) { for (int i = 0; i < 6; ++i) a.set_cam_offset(i, 0.f); std::snprintf(a.note(), 160, "CAMERA RESET"); }
    section_window(a);
}

void section_picture(PanelApi& a) {
    th::begin_card(th::card_w(), th::card_h(), "SECTION 02", "Picture", "Sharpness, smoothness, and how hard your PC works.");
    const int now = a.dlss_now(), next = a.dlss_next(); int pct = a.no_dlss_percent();
    bool dl = next > 0; focus_next();
    if (th::toggle_row("##dlss", "NVIDIA DLSS", "A sharper picture for less work. Changes apply at the next start.", &dl)) { a.store_picture(dl ? a.dlss_last() : 0, pct); std::snprintf(a.note(), 160, "DLSS %s FROM THE NEXT START", dl ? "ON" : "OFF"); }
    if (dl) {
        char subs[5][32]; const char* sp[5];
        for (int q = 1; q <= 5; ++q) { unsigned w, h; a.picture_for(q, pct, w, h); std::snprintf(subs[q - 1], 32, "%u x %u", w, h); sp[q - 1] = subs[q - 1]; }
        int sel = std::clamp(next, 1, 5) - 1;
        if (th::choice_row("##dq", "DLSS mode", "Left: sharpest. Right: most pictures per second. Applies at the next start.", kDlssNames, sp, 5, &sel)) { a.store_picture(sel + 1, pct); std::snprintf(a.note(), 160, "DLSS %s FROM THE NEXT START", kDlssNames[sel]); }
        static const int ids[]{0, 13, 11, 5}; static const char* mn[]{"Automatic", "Sharpest", "Sharp", "Fastest"}; static const char* ms[]{"recommended", "model M", "model K", "model E"};
        int cur = 0; for (int i = 0; i < 4; ++i) if (a.dlss_preset() == ids[i]) cur = i;
        const int forced = a.driver_preset();
        if (th::choice_row("##dm", "DLSS model", forced > 0 ? "Your NVIDIA driver forces a model for every game, so this is ignored." : "Changes at once.", mn, ms, 4, &cur)) a.set_dlss_preset(ids[cur]);
    } else {
        unsigned nw, nh; a.picture_for(0, pct, nw, nh); char d[96]; std::snprintf(d, sizeof d, "%u x %u. Bigger is sharper and slower. Next start.", nw, nh);
        if (th::slider_row("##pct", "Resolution", d, &pct, 40, 120, "%d %%")) { a.set_no_dlss_percent(pct); a.store_picture(0, pct); }
    }
    th::group("HOW THE 3D IS MADE");
    int eyes = a.afw() ? 1 : 0; static const char* en[]{"Both eyes drawn", "AFW"}; static const char* es[]{"best picture", "one eye rebuilt, about twice the frames"};
    if (th::choice_row("##eyes", "Eye pictures", eyes ? "AFW: the other eye is rebuilt from the drawn picture and its depth; edges of near objects can smear." : "The game draws both eyes for every moment.", en, es, 2, &eyes)) a.set_afw(eyes == 1);
    if (eyes == 1) { int m = std::clamp(a.afw_mode(), 1, 3) - 1; static const char* wn[]{"This frame", "Last frame", "Both"};
        if (th::choice_row("##afwm", "AFW rebuilds from", "Which picture AFW uses to make the other eye.", wn, nullptr, 3, &m)) a.set_afw_mode(m + 1); }
    int lens = a.lens_mode() == 2 ? 0 : 1; static const char* ln[]{"Angled eyes", "Shifted lens"}; static const char* ls[]{"draws a little extra", "about 15 % fewer pixels"};
    if (th::choice_row("##lens", "Eye lens", "Shifted is faster. Menus always use angled eyes.", ln, ls, 2, &lens)) a.set_lens_mode(lens == 0 ? 2 : 1);
    th::group("PROCESSOR");
    bool pin = a.cpu_pin(); unsigned cores = 0; const int kind = a.cpu_pin_kind(&cores);
    char pd[200];
    if (kind == 1) std::snprintf(pd, sizeof pd, "This PC: %u cores with the large game cache (AMD X3D). Best for AMD Ryzen X3D chips with two core groups: about 15-20 %% faster in our tests.", cores);
    else if (kind == 2) std::snprintf(pd, sizeof pd, "This PC: %u performance cores (Intel). May help a little; not tested yet. If you see stutter, turn it off.", cores);
    else std::snprintf(pd, sizeof pd, "This PC's cores are all alike, so this changes nothing here.");
    if (th::toggle_row("##pin", "Fastest processor cores", pd, &pin)) { a.set_cpu_pin(pin); std::snprintf(a.note(), 160, "PROCESSOR CORES %s", pin ? "CHOSEN BY THE MOD" : "CHOSEN BY WINDOWS"); }
    th::group("NOW");
    unsigned ow, oh, rw, rh; a.headset_size(ow, oh); a.render_size(rw, rh); char t[64];
    std::snprintf(t, sizeof t, "%u x %u", ow, oh); th::info_row("Headset picture", t);
    std::snprintf(t, sizeof t, "%u x %u%s", rw, rh, now ? "  (DLSS)" : ""); th::info_row("Game draws", t);
    if (const unsigned pps = a.pairs_per_second()) { std::snprintf(t, sizeof t, "%u per second", pps); th::info_row("3D pictures", t); }
}

void section_hud(PanelApi& a) {
    th::begin_card(th::card_w(), th::card_h(), "SECTION 03", "HUD & Menus", "Where the map, health and mission text float, and how menus show.");
    float d = 2.5f, w = 1.6f, up = 0.f; a.hud(d, w, up);
    int size = int(w * 100 + .5f); focus_next();
    if (th::slider_row("##hw", "Width", nullptr, &size, 40, 1200, "%d cm")) a.set_hud(d, size * .01f, up);
    if (th::slider_row("##hd", "Distance", "The pause screen and map float at this distance too.", &d, .8f, 8.f, "%.1f m")) a.set_hud(d, w, up);
    int h = int(up * 100 + (up < 0 ? -.5f : .5f));
    if (th::slider_row("##hh", "Height", nullptr, &h, -100, 100, "%d cm")) a.set_hud(d, w, h * .01f);
    int lo = int(a.hud_lower() * 100 + (a.hud_lower() < 0 ? -.5f : .5f));
    if (th::slider_row("##hl", "Lower the minimap", "Moves only the minimap and the icons at the bottom right; the rest of the HUD stays.", &lo, -150, 150, "%d cm")) a.set_hud_lower(lo * .01f);
    th::note("The HUD hangs in the room in front of where you last re-centred.");
    th::group("PAUSE SCREEN AND MAP");
    int cz = int(std::lround(a.menu_zoom() * 100));
    if (th::slider_row("##cz", "Pause screen size", "How big the pause screen's panel looks. It floats at the HUD distance.", &cz, 100, 300, "%d %%")) a.set_menu_zoom(cz * .01f);
    th::group("FLAT SCREENS");
    int m = a.menu_screen() == 2 ? 1 : 0; static const char* mn[]{"Floating screen", "Fill the view"}; static const char* ms[]{"a screen in the room", "the whole view"};
    if (th::choice_row("##ms", "Videos and flat menus", nullptr, mn, ms, 2, &m)) a.set_menu_screen(m + 1);
}

void section_window(PanelApi& a) {   // WINDOW (3D-TV mode) block, drawn at the end of VIEW
    th::group("PLAY ON A 3D SCREEN");
    bool on = a.window_on(); float d = 3.f, w = 4.3f; a.window_size(d, w);
    if (th::toggle_row("##win", "Play on a big 3D screen", "The game in 3D on a screen in the room, like a 3D TV. Turning your head looks around the room; the camera moves with the stick.", &on)) a.set_window(on, d, w);
    if (on) {
        int dc = int(std::lround(d * 100)), wc = int(std::lround(w * 100));
        // ImGui moves a slider by 1 % of its range per D-pad press: these ranges give 5 cm steps (JJ: "smaller increments").
        if (th::slider_row("##wd", "Screen distance", nullptr, &dc, 100, 600, "%d cm")) a.set_window(true, dc * .01f, w);
        if (th::slider_row("##ww", "Screen width", nullptr, &wc, 150, 650, "%d cm")) a.set_window(true, d, wc * .01f);
    }
}

void section_look(PanelApi& a) {
    th::begin_card(th::card_w(), th::card_h(), "SECTION 04", "Look", "Fixes for things that look wrong in VR.");
    bool flare = a.removed(0), drops = a.removed(1); focus_next();
    if (th::toggle_row("##fl", "Remove lens flares", "Bright streaks painted as if filmed through a camera; they never sit at one depth.", &flare)) a.set_removed(0, flare);
    if (th::toggle_row("##dr", "Remove raindrops on the lens", "Rain still falls in the world; only the drops stuck to the camera go.", &drops)) a.set_removed(1, drops);
    int tm = int(std::lround((a.turn_margin() - 1.f) * 100));
    if (th::slider_row("##tm", "People at the edge of view", "Angled eyes only. Draws a little wider so people at the outer edge keep moving; wider is slightly softer.", &tm, 0, 40, "+%d %%")) a.set_turn_margin(1.f + tm * .01f);
    th::group("BEST GAME SETTINGS FOR VR");
    th::info_row("Vertical sync", "Off"); th::info_row("Anti-aliasing", "Off or FXAA"); th::info_row("Motion blur, depth of field", "Off");
    th::note("Set these in the game's own options; the headset sets the pace and DLSS smooths the edges.");
}

void section_help(PanelApi& a) {
    th::begin_card(th::card_w(), th::card_h(), "SECTION 05", "Help", "Pictures for Claude when something looks wrong.");
    focus_next();
    if (th::button_row("##cap", "Save eye pictures", "Both eyes, the HUD and the settings, into the captures folder.", "Save")) { a.save_pictures(); std::snprintf(a.note(), 160, "PICTURES SAVED"); }
    if (th::button_row("##his", "Save the last few seconds", "For something that just happened and is gone.", "Save")) { a.save_history(); std::snprintf(a.note(), 160, "LAST SECONDS SAVED"); }
    th::group("CONTROLS");
    th::info_row("Open or close this panel", "Both thumbsticks  /  F10");
    th::info_row("Next or previous section", "LB  RB");
    th::info_row("Move  /  choose  /  back", "D-pad  /  A  /  B");
    th::info_row("Change a slider", "D-pad left or right");
    th::group("VERSION");
    th::info_row("Build", a.build_id());
}

void section_tests(PanelApi& a) {
    th::begin_card(th::card_w(), th::card_h(), "TESTS", "Tests", "Only when Claude asks.");
    focus_next();
    th::info_row("Rendering", a.rendering_status());
    ImGui::Dummy(ImVec2(0, 8));
    ImGui::PushFont(th::F(), th::kDesc);
    a.draw_tests();
    ImGui::PopFont();
}
} // namespace

int section_count() { return kTabCount; }

void draw(PanelApi& a, int tabStep, int tabRequest) {
    if (tabStep) { g_tab = (g_tab + tabStep + kTabCount) % kTabCount; g_focus = true; }
    if (tabRequest >= 0) { g_tab = tabRequest % kTabCount; g_focus = true; }
    const int now = a.dlss_now(); const unsigned pps = a.pairs_per_second();
    char perSec[32]; std::snprintf(perSec, sizeof perSec, "%u PER SECOND", pps);
    static const char* kChip[] = {"DLAA", "DLSS ULTRA QUALITY", "DLSS QUALITY", "DLSS BALANCED", "DLSS PERFORMANCE"};
    char dlss[32]; std::snprintf(dlss, sizeof dlss, "%s", now >= 1 && now <= 5 ? kChip[now - 1] : "NO DLSS");
    th::Chip chips[3] = {{a.on3d() ? "3D ON" : "3D OFF", a.on3d()}, {dlss, now > 0}, {perSec, pps > 0}};
    bool changed = false;
    th::begin("ASSASSIN'S CREED IV  \xC2\xB7  VR SETTINGS", "BLACK FLAG VR", chips, pps ? 3 : 2, kTabs, kTabCount, kQuietFrom, g_tab, changed, a.time());
    if (changed) g_focus = true;
    switch (g_tab) {
    case 0: section_view(a); break;
    case 1: section_picture(a); break;
    case 2: section_hud(a); break;
    case 3: section_look(a); break;
    case 4: section_help(a); break;
    default: section_tests(a); break;
    }
    th::end(a.note());
}

} // namespace ac4::panel
