#pragma once
// AC4VR panel layout (2026-11-26 redesign, "Animus Data Card"). The layout talks to the game only through PanelApi, so the same code
// draws the in-headset panel (ac4_adapter.cpp) and the offline preview (tools/panel_preview, PNG per section without the game).
#include <cstdint>

namespace ac4::panel {

struct PanelApi {
    virtual ~PanelApi() = default;
    // status line
    virtual bool on3d() = 0; virtual void set_on3d(bool) = 0; virtual unsigned pairs_per_second() = 0;
    // VIEW
    virtual void recentre() = 0;
    virtual bool level_horizon() = 0; virtual void set_level_horizon(bool) = 0;
    virtual bool head_aim() = 0; virtual void set_head_aim(bool) = 0;
    virtual bool load_3d() = 0; virtual void set_load_3d(bool) = 0;
    virtual float world_scale() = 0; virtual void set_world_scale(float) = 0;
    virtual float cam_offset(int axis) = 0; virtual void set_cam_offset(int axis, float) = 0;
    // PICTURE
    virtual int dlss_now() = 0; virtual int dlss_next() = 0; virtual int dlss_last() = 0;
    virtual void store_picture(int mode, int pct) = 0;   // mode 0 = no DLSS
    virtual bool picture_live() { return false; }   // DLSSLIVE: the last store_picture is being applied live
    virtual void picture_for(int mode, int pct, unsigned& w, unsigned& h) = 0;
    virtual void headset_size(unsigned& w, unsigned& h) = 0; virtual void render_size(unsigned& w, unsigned& h) = 0;
    virtual int no_dlss_percent() = 0; virtual void set_no_dlss_percent(int) = 0;
    virtual int dlss_preset() = 0; virtual void set_dlss_preset(int) = 0; virtual int driver_preset() = 0;
    virtual bool afw() = 0; virtual void set_afw(bool) = 0; virtual int afw_mode() = 0; virtual void set_afw_mode(int) = 0;
    virtual int lens_mode() = 0; virtual void set_lens_mode(int) = 0;
    // OFXR Bridge frame generation (2026-11-27): allowed from the next start; state 0 kept out now, 1 allowed but not running, 2 running
    virtual bool ofxr_allowed() { return false; } virtual void set_ofxr_allowed(bool) {} virtual int ofxr_state() { return 0; }
    virtual bool cpu_pin() = 0; virtual void set_cpu_pin(bool) = 0; virtual int cpu_pin_kind(unsigned* cores) = 0;
    // HUD & MENUS
    virtual void hud(float& dist, float& width, float& up) = 0; virtual void set_hud(float dist, float width, float up) = 0;
    virtual float hud_lower() = 0; virtual void set_hud_lower(float) = 0;
    virtual int menu_screen() = 0; virtual void set_menu_screen(int) = 0;   // 1 floating screen, 2 fill the view
    // 2026-11-25 (JJ): pause / map card size (MENUZOOM) and the 3D-TV mode (WINDOW). Defaults keep the offline preview building.
    virtual float menu_zoom() { return 1.25f; } virtual void set_menu_zoom(float) {}
    virtual bool window_on() { return false; } virtual void window_size(float& dist, float& width) { dist = 3.f; width = 4.3f; }
    virtual void set_window(bool, float, float) {}
    virtual bool window_game_view() { return true; } virtual void set_window_game_view(bool) {}   // WINDOWVIEW (2026-11-29)
    virtual bool window_head_move() { return false; } virtual void set_window_head_move(bool) {}   // WINDOWLEAN (2026-12-05)
    // LOOK
    virtual bool removed(int kind) = 0; virtual void set_removed(int kind, bool) = 0;   // 0 lens flares, 1 raindrops
    virtual float turn_margin() = 0; virtual void set_turn_margin(float) = 0;
    // HELP
    virtual void save_pictures() = 0; virtual void save_history() = 0; virtual const char* build_id() = 0;
    // TESTS (the game's own diagnostic widgets)
    virtual const char* rendering_status() = 0; virtual void draw_tests() = 0;
    // a short confirmation line in the footer ("saved: ...")
    virtual char* note() = 0;
    virtual double time() = 0;
};

// Draws the whole panel. tabStep: +1 / -1 from the shoulder buttons (0 = none); tabRequest >= 0 jumps to a section.
void draw(PanelApi& api, int tabStep, int tabRequest);
int section_count();

} // namespace ac4::panel
