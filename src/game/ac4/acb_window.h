#pragma once
namespace bvr::acb {
// The eye render size the engine is told (GetWindowRect of its window) and the back buffer size. False until known.
bool render_size(unsigned& w, unsigned& h);
// 2026-11-20 (panel: DLSS + resolution in real time): the game re-reads its window size every frame and rebuilds its targets,
// so a new eye render size applies live. The headset images stay at the size fixed at launch (output_size).
bool set_render_size(unsigned w, unsigned h);
bool output_size(unsigned& w, unsigned& h);
// WINLIVE (2026-11-28): live picture-size change for the fast 3D screen. render_size() reports what the engine ACTUALLY draws at
// (changes when its ResizeBuffers succeeds); live_resize() tells the engine a new size and nudges it (method bits 1 refit window,
// 2 post WM_SIZE, 4 post WM_EXITSIZEMOVE).
bool live_resize(unsigned w, unsigned h, unsigned method);
bool live_pending();
bool full_size(unsigned& w, unsigned& h);
void set_full_size(unsigned w, unsigned h);   // DLSSLIVE: the normal gameplay picture size follows a live DLSS mode change (else live_tick puts the old size back)
bool fast_size(unsigned& rw, unsigned& rh, unsigned& sw, unsigned& sh);
void live_status();
void live_tick(bool gameplay3d);          // Present thread, every frame (gameplay3d = a stereo gameplay frame, no menu / load)
bool live_command(const char* args);      // `aa window size W H [m] | full [m] | fast [m] | arm | method N | live on|off | menufull on|off | hud screen|quad | status`
void window_screen_changed(bool on);
bool window_game_view();                  // WINDOWVIEW: the 3D screen shows the game's own view (not the true-window angle)      // the 3D screen was switched on / off
}
