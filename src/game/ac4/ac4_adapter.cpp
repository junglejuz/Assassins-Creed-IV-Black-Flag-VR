// AC4VR game adapter: installs the Black Flag modules, runs the per-Present work (stereo bookkeeping, captures, the 5 s status
// heartbeat) and routes `aa ...` commands from %LOCALAPPDATA%\AC4VR\command.txt. Structure from ACBVR's adapter (Asylum
// lineage); the D3D9 bridge parts are gone - Black Flag renders D3D11 itself and the core Present hook sees its frames.
#include "game/igame_adapter.h"
#include <atomic>
#include "game/ac4/scene.h"
#include "game/ac4/native_stereo.h"
#include "game/ac4/dlss.h"
#include "game/ac4/afw.h"
#include "game/ac4/ac4_bootwatch.h"
#include "game/ac4/window.h"
#include "game/ac4/acb_window.h"
#include "game/ac4/ac4_panel_theme.hpp"
#include "game/ac4/ac4_panel_ui.hpp"
#include "game/ac4/ac4_hud.h"
#include "game/ac4/ac4_fx.h"
#include "game/ac4/acb_perf.h"
#include "game/ac4/ac4_occ.h"
#include "game/ac4/ac4_tasks.h"
#include "game/ac4/ac4_bulk.h"
#include "core/ui/overlay.h"
#include "core/input/xinput_bridge.h"
#include "core/framework/command.h"
#include "core/util/log.h"
#include "core/gfx/gfx_hud.h"
#include "core/gfx/stereo_history.h"
#include "core/vr/openxr_runtime.h"
#include "bvr_version.h"
#include <algorithm>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <imgui.h>
#include <cstring>
#include <cwchar>
#include <cstdio>

namespace bvr::aa::scene {
namespace {
bool captureRequested = false;
bool testOptions = false;
int tabRequest = -1;   // `aa panel tab N` (captures of each panel section without keys)
void capture(IDXGISwapChain* sc) {
    using Microsoft::WRL::ComPtr;
    captureRequested = false;
    wchar_t root[MAX_PATH], dir[MAX_PATH], file[MAX_PATH];
    swprintf_s(root, L"%s\\captures", log::data_dir()); CreateDirectoryW(root, nullptr);
    SYSTEMTIME now{}; GetLocalTime(&now);
    swprintf_s(dir, L"%s\\C_%04u%02u%02u_%02u%02u%02u_%03u", root, now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
    if (!CreateDirectoryW(dir, nullptr)) { BVR_LOG("[ac4 capture] directory failed %lu", GetLastError()); return; }
    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx; ComPtr<ID3D11Texture2D> image;
    if (FAILED(sc->GetDevice(IID_PPV_ARGS(&dev))) || FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&image)))) return;
    dev->GetImmediateContext(&ctx); D3D11_TEXTURE2D_DESC d{}; image->GetDesc(&d);
    swprintf_s(file, L"%s\\game_frame.bmp", dir);
    const bool saved = gfx_hud::save_texture_bmp(ctx.Get(), image.Get(), file);
    if (auto* hudTex = bvr::ac4::hud::sheet_texture()) { swprintf_s(file, L"%s\\hud_sheet.bmp", dir); gfx_hud::save_texture_bmp(ctx.Get(), hudTex, file); swprintf_s(file, L"%s\\hud_sheet.rgba", dir); bvr::ac4::hud::save_raw(ctx.Get(), file); }
    swprintf_s(file, L"%s\\status.txt", dir); FILE* f = nullptr;
    if (_wfopen_s(&f, file, L"wt") == 0 && f) {
        char dl[512]{}; dlss::status_line(dl, sizeof dl);
        fprintf(f, "AC4VR %s\npresentEye=%d completedPairs=%u\nrendering=%s\nsource=%ux%u format=%u saved=%u\ndlss=%s\nworldScale=%.3f\n",
            BVR_BUILD_ID, native::present_eye(), native::completed_pairs(), native::rendering_status(), d.Width, d.Height, d.Format, saved, dl, native::world_scale());
        fclose(f);
    }
    bvr::ac4::fx::dump_hud_pieces(dir);   // MKRING
    vr::save_eye_pictures(dir);
    BVR_LOG("[ac4 capture] source %ux%u saved=%u; eye pair capture armed in %ls", d.Width, d.Height, saved, dir);
}
void ac4_panel(bool);
} // namespace

bool install() {
    bvr::ac4::bootwatch::install();   // BOOTWATCH: records what the game waits in on a slow (~23 s) start
    command::enable_present_pump();
    window::install();
    overlay::set_custom_panel([](ImGuiIO& io) { ::ac4::panel_theme::apply(io); }, &ac4_panel);
    native::install();
    bvr::ac4::hud::install();
    bvr::ac4::fx::install();
    bvr::ac4::occ::install();
    bvr::ac4::tasks::install();
    bvr::ac4::bulk::install();
    dlss::init_settings();
    afw::install(); vr::set_eye_synth_hook(&afw::synth);   // AFW (JJ 2026-11-23): starts off every launch; panel 3D or `aa afw on`
    {   // HUDSAVE: the HUD's saved width / distance / height (text read: GetPrivateProfileInt returns 0 for negative values)
        wchar_t ini[MAX_PATH]; swprintf_s(ini, L"%s\\ac4vr.ini", log::data_dir());
        auto cm = [&](const wchar_t* k, int& out) { wchar_t t[16]{}; GetPrivateProfileStringW(L"AC4VR", k, L"", t, 16, ini); if (!t[0]) return false; out = _wtoi(t); return true; };
        float d = 2.5f, w = 1.6f, up = 0.f; vr::get_hud_quad(&d, &w, &up); int v = 0; bool any = false;
        if (cm(L"HudWidthCm", v) && v >= 40 && v <= 1200) { w = v * .01f; any = true; }
        if (cm(L"HudDistanceCm", v) && v >= 80 && v <= 800) { d = v * .01f; any = true; }
        if (cm(L"HudHeightCm", v) && v >= -100 && v <= 100) { up = v * .01f; any = true; }
        if (cm(L"HudLowerCm", v) && v >= -150 && v <= 150) vr::set_hud_lower(v * .01f);
        if (any) { vr::set_hud_quad(d, w, up); BVR_LOG("[ac4 hud] saved HUD: width %.2f m, distance %.2f m, height %.2f m", w, d, up); }
    }
    input::set_enabled(true);
    vr::set_screen_room(true);
    // The inherited cinematic fallback (letterbox / screen-only sampling) took the dark Animus pause backdrop for a movie and
    // dropped the pause menu to a flat screen without its UI (2026-11-21). AC4 marks stereo vs flat frames from the engine.
    vr::handle_cine_command("off");
    vr::set_flat_preview(1);
    BVR_LOG("[ac4] adapter installed (%s)", BVR_BUILD_ID);
    return true;
}
// LOADHUNT (2026-11-24, JJ: "there's still a dirt layer that's attached to my face during the loading screen"): `aa loadhunt` arms the
// next load: every 0.5 s one candidate group (JJ: "record faster") of post passes is hidden (skipset, always with the bokeh composite B365D147), a capture is
// taken, then the next group. Captures in order: g0 (base) .. g5. Restores RemovePasses' B365D147 at the end.
const char* kHunt[] = {"B365D147", "B365D147,8B638A0C,D8B4F2D7,45B492D3,847FD524,6F3EB55F", "B365D147,0892E371,67902B3D,3EA1BE6B",
                       "B365D147,6344D147,6856639E,5B7C59DB,DF686244", "B365D147,B1625A54,35BCAA61", "B365D147,82FBD0A6"};
int huntStep = -2; ULONGLONG huntNext = 0; bool huntSwitch = false;
void loadhunt_tick() {
    if (huntStep == -2 || !native::loading()) { if (huntStep >= 0 && !native::loading()) { bvr::ac4::fx::command("skipset B365D147"); BVR_LOG("[ac4 loadhunt] load ended at group %d - restored", huntStep); huntStep = -2; } return; }
    const ULONGLONG now = GetTickCount64(); const int n = int(sizeof kHunt / sizeof *kHunt);
    if (huntStep == -1) { huntStep = 0; huntNext = now + 300; huntSwitch = true; }
    if (huntSwitch && !captureRequested) { if (huntStep >= n) { bvr::ac4::fx::command("skipset B365D147"); BVR_LOG("[ac4 loadhunt] done - restored"); huntStep = -2; return; }
        char c[160]; sprintf_s(c, "skipset %s", kHunt[huntStep]); bvr::ac4::fx::command(c); BVR_LOG("[ac4 loadhunt] group %d: %s", huntStep, kHunt[huntStep]); huntSwitch = false; huntNext = now + 500; return; }
    if (!huntSwitch && now >= huntNext) { captureRequested = true; ++huntStep; huntSwitch = true; }
}
void on_present_inner(IDXGISwapChain* sc);
void on_present(IDXGISwapChain* sc) {   // PERF: the ledger's "present" span = our Present work (the game's desktop Present follows it)
    const int pe = native::present_eye(); ::bvr::acb::perf::present_enter(pe); on_present_inner(sc); ::bvr::acb::perf::present_exit(pe);
}
// DLSSLIVE (2026-12-01, JJ: "Can quality presets be changed live, or do they still need restarts?"): a DLSS mode picked in the panel
// resizes the game's picture LIVE through WINLIVE (acb_window live_resize, method 3 = refit window + WM_SIZE; 6/6 worked on 11-29) and
// switches DLSS to the new mode only once the engine really draws the new size (no frame of a mode with the wrong input size).
// Not live (next start, as before): DLSS on/off, a session that started without DLSS, the big 3D screen (it owns the picture size).
// `aa dlss live <mode>` = the same from command.txt. Timeout 6 s -> stays at the old mode/size, choice kept for the next start.
std::atomic<int> liveDlssWant{0}; unsigned liveDlssW{}, liveDlssH{}; ULONGLONG liveDlssAt{};
void live_dlss_tick() {
    const int want = liveDlssWant.load(); if (!want) return;
    unsigned w = 0, h = 0; ::bvr::acb::render_size(w, h);
    if (w == liveDlssW && h == liveDlssH) { liveDlssWant = 0; dlss::set_mode(want);
        BVR_LOG("[ac4 dlsslive] the engine draws %ux%u - DLSS now mode %d (%llu ms after the request)", w, h, want, GetTickCount64() - liveDlssAt); return; }
    if (GetTickCount64() - liveDlssAt > 6000) { liveDlssWant = 0;
        BVR_LOG("[ac4 dlsslive] FAILED: the engine still draws %ux%u (asked %ux%u) after 6 s - DLSS stays at mode %d; the choice applies at the next start", w, h, liveDlssW, liveDlssH, dlss::mode()); }
}
void on_present_inner(IDXGISwapChain* sc) {
    bvr::ac4::bootwatch::note_present();
    bvr::ac4::hud::on_present(sc);
    bvr::ac4::occ::on_present(sc);
    native::on_present(sc);
    bvr::acb::live_tick(native::present_eye() != 0 && !native::menu_now() && !native::loading());   // WINLIVE
    live_dlss_tick();   // DLSSLIVE
    const auto now = GetTickCount64();
    static ULONGLONG next = 0;
    static bool wasF2{}; const SHORT keyF2 = GetAsyncKeyState(VK_F2); const bool f2 = (keyF2 & 0x8000) != 0;
    if ((f2 && !wasF2) || (keyF2 & 1)) { DWORD fg{}; GetWindowThreadProcessId(GetForegroundWindow(), &fg); if (fg == GetCurrentProcessId()) captureRequested = true; } wasF2 = f2;
    if (now >= next) { next = now + 5000; native::status(); bvr::ac4::hud::status(); bvr::ac4::fx::status(); bvr::ac4::occ::status(); bvr::ac4::tasks::status(); dlss::status(); window::status(); afw::command("status"); ::bvr::acb::perf::status(); }
    // Capture on a LEFT (or flat) frame so the saved eyes belong to one pair.
    if (bvr::ac4::fx::auto_capture_due()) { captureRequested = true; BVR_LOG("[ac4 mkauto] capture"); }   // MKAUTO v2
    if (native::load_capture_due()) { captureRequested = true; bvr::ac4::fx::command("trace 4"); native::status(); dlss::status(); }   // LOADREC
    loadhunt_tick();
    if (captureRequested && native::present_eye() <= 0) capture(sc);
}
void draw_ui() { native::draw_ui(); window::draw_ui(); }
void install_render_anchors() {}
void render_anchor_status() {}
bool ordinary_render_seen() { return true; }
bool test_options() { return testOptions; }

namespace {
void store_picture(int mode, int pct); bool live_dlss(int mode);   // DLSSLIVE (defined below)
bool handle_command(const char* args) {
    if (!_stricmp(args, "capture")) captureRequested = true;
    else if (!_stricmp(args, "capture history")) stereo_history::request_save();
    else if (!_stricmp(args, "recenter")) { vr::recenter_panel(); native::recenter(); }
    else if (!_stricmp(args, "native on")) native::select(true);
    else if (!_stricmp(args, "native off")) native::select(false);
    else if (!_strnicmp(args, "dlss mode ", 10)) dlss::set_mode(atoi(args + 10));
    else if (!_strnicmp(args, "dlss live ", 10)) { const int m = atoi(args + 10); store_picture(m, 100); live_dlss(m); }   // DLSSLIVE
    else if (!_strnicmp(args, "dlss preset ", 12)) dlss::set_preset(atoi(args + 12));
    else if (!_stricmp(args, "dlss reset")) dlss::reset();
    else if (!_strnicmp(args, "dlss jitter ", 12)) dlss::set_jitter_scale(float(atof(args + 12)));   // JITSCALE (tremble test, not saved)
    else if (!_strnicmp(args, "dlss mvcheck", 12)) dlss::mvcheck(args[12] ? atoi(args + 12) : 6);   // MVCHECK (SHIPMV-2)
    else if (!_stricmp(args, "dlss overlap on") || !_stricmp(args, "dlss overlap off")) dlss::set_overlap(!_stricmp(args, "dlss overlap on"), false);   // DLSSOVERLAP A/B (not saved)
    else if (!_stricmp(args, "loadhunt")) { huntStep = -1; BVR_LOG("[ac4 loadhunt] armed for the next load (%d groups)", int(sizeof kHunt / sizeof *kHunt)); return true; }
    else if (!_strnicmp(args, "perf", 4) || !_strnicmp(args, "prof", 4)) return ::bvr::acb::perf::command(args);   // PERF ledger / profiler
    else if (!_strnicmp(args, "ac4 ", 4)) return native::command(args + 4);
    else if (!_strnicmp(args, "window ", 7)) return bvr::acb::live_command(args + 7);   // WINLIVE
    else if (!_strnicmp(args, "afw ", 4)) return afw::command(args + 4);
    else if (!_strnicmp(args, "hud ", 4)) return bvr::ac4::hud::command(args + 4);
    else if (!_strnicmp(args, "fx ", 3)) return bvr::ac4::fx::command(args + 3);
    else if (!_strnicmp(args, "occ ", 4)) return bvr::ac4::occ::command(args + 4);
    else if (!_strnicmp(args, "bulk ", 5)) return bvr::ac4::bulk::command(args + 5);
    else if (!_strnicmp(args, "tasks ", 6)) return bvr::ac4::tasks::command(args + 6);
    else if (!_strnicmp(args, "panel tab ", 10)) tabRequest = atoi(args + 10);
    else if (!_stricmp(args, "preview full")) vr::set_flat_preview(2);
    else if (!_stricmp(args, "preview fit")) vr::set_flat_preview(1);
    else if (!_stricmp(args, "preview window")) { vr::set_flat_preview(0); vr::recenter_panel(); }
    else return false;
    return true;
}
// The themed panel "Jackdaw 1715" (ac4_panel_theme.hpp), laid out as ACBVR's panel (VIEW / 3D / PICTURE / HUD / LOOK /
// FOR CLAUDE / TESTS). Labels say what the player SEES (memory panel-labels-plain-no-bad-switches); tests sit in TESTS.
namespace th = ::ac4::panel_theme;
char panelNote[160]{};
wchar_t panelIni[MAX_PATH]{};
const wchar_t* panel_ini() { if (!panelIni[0]) swprintf_s(panelIni, L"%s\\ac4vr.ini", log::data_dir()); return panelIni; }
int ini_int(const wchar_t* k, int d) { return int(GetPrivateProfileIntW(L"AC4VR", k, d, panel_ini())); }
void ini_set(const wchar_t* k, int v) { wchar_t t[16]; swprintf_s(t, L"%d", v); WritePrivateProfileStringW(L"AC4VR", k, t, panel_ini()); }
void launch_ini_set(const wchar_t* k, unsigned v) {
    wchar_t ini[MAX_PATH]; GetModuleFileNameW(nullptr, ini, MAX_PATH); if (auto* sl = wcsrchr(ini, L'\\')) sl[1] = 0;
    wcscat_s(ini, L"ac4vr\\launch.ini"); wchar_t t[16]; swprintf_s(t, L"%u", v); WritePrivateProfileStringW(L"AC4VR", k, t, ini);
}
// DLSS modes (1 DLAA .. 5 Performance) and the share of the headset size each draws.
const char* kDlssNames[] = {"DLAA", "Ultra Quality", "Quality", "Balanced", "Performance"};
const float kDlssFraction[] = {1.f, .77f, 2.f / 3.f, .58f, .5f};
void headset_size(unsigned& w, unsigned& h) { if (!bvr::acb::output_size(w, h)) { w = 1632; h = 1760; } }
void picture_for(int mode, int pct, unsigned& w, unsigned& h) {
    unsigned ow, oh; headset_size(ow, oh); const float f = mode >= 1 && mode <= 5 ? kDlssFraction[mode - 1] : pct * .01f;
    w = unsigned(ow * f) & ~1u; h = unsigned(oh * f) & ~1u;
}
// AC4's picture size cannot change mid-game yet (the engine's device reset is not mapped): store the choice for the next start.
void store_picture(int mode, int pct) {
    unsigned ow, oh, w, h; headset_size(ow, oh); picture_for(mode, pct, w, h);
    ini_set(L"DLSSMode", mode); launch_ini_set(L"RenderW", w); launch_ini_set(L"RenderH", h);
    launch_ini_set(L"OutputW", mode ? ow : 0); launch_ini_set(L"OutputH", mode ? oh : 0);
    BVR_LOG("[ac4 panel] picture for next start: DLSS mode %d, %ux%u -> headset %ux%u", mode, w, h, ow, oh);
}
// DLSSLIVE: true = the new mode is being applied live (see live_dlss_tick); false = it applies at the next start.
bool live_dlss(int mode) {
    if (mode < 1 || mode > 5) return false;
    if (!dlss::mode()) { BVR_LOG("[ac4 dlsslive] this session started without DLSS - mode %d at the next start", mode); return false; }
    if (vr::window_mode()) { BVR_LOG("[ac4 dlsslive] the 3D screen owns the picture size - mode %d at the next start", mode); return false; }
    unsigned w, h; picture_for(mode, 100, w, h); w &= ~1u; h &= ~1u;
    liveDlssW = w; liveDlssH = h; liveDlssAt = GetTickCount64();
    ::bvr::acb::set_full_size(w, h);   /* first log 02:25: live_tick restored the old full size 20 ms after the resize */
    if (!::bvr::acb::live_resize(w, h, 3)) { BVR_LOG("[ac4 dlsslive] live resize refused (%ux%u)", w, h); return false; }
    liveDlssWant = mode; BVR_LOG("[ac4 dlsslive] mode %d: asking the engine for %ux%u", mode, w, h); return true;
}
// The panel (2026-11-26 redesign "Animus Data Card"): layout in ac4_panel_ui.cpp, drawn through this game-side PanelApi.
struct GamePanel final : ::ac4::panel::PanelApi {
    bool on3d() override { return native::selected(); } void set_on3d(bool v) override { native::select(v); }
    unsigned pairs_per_second() override { return native::pairs_per_second(); }
    void recentre() override { vr::recenter_panel(); native::recenter(); }
    bool head_aim() override { return native::head_aim(); } void set_head_aim(bool v) override { native::set_head_aim(v); }
    bool level_horizon() override { return native::level_horizon(); } void set_level_horizon(bool v) override { native::set_level_horizon(v); }
    bool load_3d() override { return native::load_3d(); } void set_load_3d(bool v) override { native::set_load_3d(v); }
    float world_scale() override { return native::world_scale(); } void set_world_scale(float v) override { native::set_world_scale(v); }
    float cam_offset(int a) override { return native::cam_offset(a); } void set_cam_offset(int a, float v) override { native::set_cam_offset(a, v); }
    int dlss_now() override { return dlss::mode(); }
    int dlss_next() override { return std::clamp(ini_int(L"DLSSMode", dlss::mode()), 0, 5); }
    int dlss_last() override { return std::clamp(ini_int(L"DLSSLastMode", 3), 1, 5); }
    void store_picture(int m, int p) override { if (m) ini_set(L"DLSSLastMode", m); scene::store_picture(m, p); lastLive = m && dlss::mode() && live_dlss(m); }
    bool picture_live() override { return lastLive; } bool lastLive = false;
    void picture_for(int m, int p, unsigned& w, unsigned& h) override { scene::picture_for(m, p, w, h); }
    void headset_size(unsigned& w, unsigned& h) override { scene::headset_size(w, h); }
    void render_size(unsigned& w, unsigned& h) override { w = h = 0; bvr::acb::render_size(w, h); }
    int no_dlss_percent() override { return std::clamp(ini_int(L"NoDLSSPercent", 100), 40, 120); } void set_no_dlss_percent(int v) override { ini_set(L"NoDLSSPercent", v); }
    int dlss_preset() override { return dlss::preset(); } void set_dlss_preset(int v) override { dlss::set_preset(v); } int driver_preset() override { return dlss::driver_preset(); }
    bool afw() override { return afw::on(); } void set_afw(bool v) override { afw::set_on(v); }
    int afw_mode() override { return afw::mode(); } void set_afw_mode(int v) override { char c[16]; sprintf_s(c, "mode %d", v); afw::command(c); }
    int lens_mode() override { return native::lens_mode(); } void set_lens_mode(int v) override { native::set_lens_mode(v); }
    bool ofxr_allowed() override { return native::ofxr_allowed(); } void set_ofxr_allowed(bool v) override { native::set_ofxr_allowed(v); }
    int ofxr_state() override { return native::ofxr_loaded() ? 2 : native::ofxr_allowed_at_start() ? 1 : 0; }
    bool cpu_pin() override { return native::cpu_pin(); } void set_cpu_pin(bool v) override { native::set_cpu_pin(v); } int cpu_pin_kind(unsigned* c) override { return native::cpu_pin_kind(c); }
    void hud(float& d, float& w, float& u) override { vr::get_hud_quad(&d, &w, &u); }
    void set_hud(float d, float w, float u) override { vr::set_hud_quad(d, w, u); ini_set(L"HudWidthCm", int(w * 100 + .5f)); ini_set(L"HudDistanceCm", int(d * 100 + .5f)); ini_set(L"HudHeightCm", int(std::lround(u * 100))); }
    float hud_lower() override { return vr::hud_lower(); } void set_hud_lower(float v) override { vr::set_hud_lower(v); ini_set(L"HudLowerCm", int(std::lround(v * 100))); }
    int menu_screen() override { return vr::flat_preview(); } void set_menu_screen(int v) override { vr::set_flat_preview(v); }
    bool removed(int k) override { return bvr::ac4::fx::removed(k); } void set_removed(int k, bool v) override { bvr::ac4::fx::set_removed(k, v); }
    float menu_zoom() override { return native::menu_zoom(); } void set_menu_zoom(float z) override { native::set_menu_zoom(z); }
    bool window_on() override { return vr::window_mode(); } void window_size(float& d, float& w) override { vr::window_size(&d, &w); }
    void set_window(bool on, float d, float w) override { char c[64]; std::snprintf(c, sizeof c, "window %s %.2f %.2f", on ? "on" : "off", d, w); native::command(c); }
    bool window_game_view() override { return bvr::acb::window_game_view(); }
    void set_window_game_view(bool v) override { bvr::acb::live_command(v ? "view 71.5 0" : "view 0 0"); }
    bool window_head_move() override { return vr::window_head_move(); }
    void set_window_head_move(bool v) override { bvr::acb::live_command(v ? "headmove on" : "headmove off"); }
    float turn_margin() override { return native::turn_margin(); } void set_turn_margin(float v) override { native::set_turn_margin(v); }
    void save_pictures() override { captureRequested = true; } void save_history() override { stereo_history::request_save(); }
    const char* build_id() override { return BVR_BUILD_ID; }
    const char* rendering_status() override { return native::rendering_status(); }
    void draw_tests() override { native::draw_ui(); dlss::draw_ui(); }
    char* note() override { return panelNote; }
    double time() override { return ImGui::GetTime(); }
};
void ac4_panel(bool) {
    static GamePanel api;
    const int step = overlay::take_tab_step();   // LB / RB, LT / RT, Page Up / Down
    const int req = tabRequest; tabRequest = -1;
    ::ac4::panel::draw(api, step, req);
}
} // namespace
} // namespace bvr::aa::scene

namespace bvr::aa {
class Ac4Adapter final : public game::IGameAdapter {
public:
    uint32_t capabilities() const override { return 0; }
    bool init(const pattern_scan::ProcessImage&) override { return scene::install(); }
    void setFov(float) override {}
    void drawDebugUi() override { scene::draw_ui(); }
    bool handleCommand(const char* cmd, const char* args) override {
        if (_stricmp(cmd, "aa")) return false;
        if (scene::handle_command(args)) return true;
        if (_stricmp(args, "status")) return false;
        native::status(); return true;
    }
};
game::IGameAdapter* create_adapter() { static Ac4Adapter a; return &a; }
}
