// ACBVR: Batman Asylum's UE3-specific modules reduced to inert stubs (same headers, so the kept bridge / HUD / DLSS / AFW
// code links unchanged). Each returns "not handled" so the generic path runs. Brotherhood versions replace these one by one.
#include "game/asylum/markers9.h"
#include "game/asylum/transitions9.h"
#include "game/asylum/billboard9.h"
#include "game/asylum/first_person.h"
#include "game/asylum/menu_state.h"
#include "game/asylum/startup.h"
#include "game/asylum/scene.h"
#include "game/asylum/native_stereo.h"
#include "core/vr/openxr_runtime.h"
#include <cstdio>

// markers9: replaced by src/game/acb/acb_markers.cpp (R13)

namespace bvr::aa::transitions9 {
bool inspect_ui(IDirect3DDevice9*, const Draw&, std::vector<UiVertex>&, std::vector<unsigned>&) { return false; }
bool install(IDirect3DDevice9*) { return true; }
void vertex_created(IDirect3DVertexShader9*) {}
void begin_eye(int, uint32_t) {}
void reset() {}
IDirect3DSurface9* sheet() { return nullptr; }
uint32_t generation() { return 0; }
float fade_alpha(uint32_t) { return 0.f; }
void fallback(IDirect3DSurface9*) {}
void status() {}
void status_line(char* out, size_t n) { if (out && n) snprintf(out, n, "transitions: not used"); }
void draw_ui() {}
bool fixture(IDirect3DDevice9*, const wchar_t*, bool (*)(IDirect3DSurface9*)) { return true; }
Scope::Scope(IDirect3DDevice9* d, const Draw&, bool, bool) : device(d) {}
Scope::~Scope() {}
}

namespace bvr::aa::billboard9 {
bool install(IDirect3DDevice9*) { return true; }
void publish(uint32_t, const float*, const float*, const float[3], menu_state::Mode) {}
void begin_render(uint32_t, bool) {}
void invalidate_shader() {}
void reset() {}
bool enabled() { return false; }
void set_enabled(bool, bool) {}
void draw_ui() {}
void status() {}
void status_line(char* out, unsigned n) { if (out && n) snprintf(out, n, "particles: engine native"); }
Scope::Scope(IDirect3DDevice9* d, bool) : device(d) {}
Scope::~Scope() {}
bool fixture(IDirect3DDevice9*, const wchar_t*) { return true; }
}

namespace bvr::aa::first_person {
void install(uintptr_t, const wchar_t*) {}
void update(void*, const char*) {}
void begin_frame(bool, const menu_state::Observation&, uint32_t) {}
bool apply(float[4][4], float, const vr::HeadPose&) { return false; }
bool clamp_eye(float[3], float) { return false; }
void status_line(char* out, size_t n) { if (out && n) snprintf(out, n, "first person: off"); }
void note_hud(uint32_t, bool, bool) {}
bool save_trace(const wchar_t*) { return false; }
bool on() { return false; }
void set_on(bool) {}
void toggle() {}
void draw_ui() {}
void draw_camera_ui() {}
bool command(const char*) { return false; }
}

namespace bvr::aa::menu_state {
Observation observe() { return {}; }
bool install(uintptr_t) { return true; }
Mode current() { return Mode::unknown; }
Mode from_engine(uintptr_t) { return Mode::unknown; }
bool fixture() { return true; }
}

namespace bvr::aa::startup {
bool install() { return true; }
bool logo_active() { return false; }
}

namespace bvr::aa::scene {
void install_render_anchors() {}
void render_anchor_status() {}
bool ordinary_render_seen() { return native::completed_pairs() > 0; }
}
