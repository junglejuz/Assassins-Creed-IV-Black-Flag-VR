#pragma once
#include "stereo_math.h"
#include <cstdint>
struct IDXGISwapChain;
namespace bvr::aa::native {
struct Camera {math::M view{},projection{};float angles[4]{},crop[4]{1,1,0,0};float jitterX{},jitterY{},unitsPerMetre{90.f};uint32_t generation{},width{},height{},inputWidth{},inputHeight{};int eye{};bool valid{},centred{},afw{},headHud{};float renderTan[2]{};}; // ACBVR: renderTan = the frustum half-tangents the engine actually rendered (0 = the enclosure of angles)
bool camera(Camera&);
bool head_hud(uint32_t generation);
bool afw_present();
// ACBVR panel (2026-11-20): plain accessors for the themed panel.
bool level_horizon(); void set_level_horizon(bool on); float lod_scale(); void set_lod_scale(float v); bool rays_exact(); // R27 RAYFIX active: screen passes already get the exact lens edges (FEETAO stands down)
float shadow_cover(); void set_shadow_cover(float x); // R28 SHADOWFIT coverage
bool menus_3d(); void set_menus_3d(bool on); bool load_3d(); void set_load_3d(bool on); void set_world_scale(float s); unsigned pairs_per_second();
void set_centred(bool);
bool centred();
float cull_scale(); void set_cull_scale(float s); // CULLSCALE: animation / culling view widening (1.3 = 30 % wider), saved
float cam_offset(int axis); void set_cam_offset(int axis, float v); // CAMOFFSET: 0 sideways / 1 up / 2 forward (m), 3 look up / 4 turn right / 5 tilt right (deg); saved
bool cpu_pin(); void set_cpu_pin(bool on); int cpu_pin_kind(unsigned* cores);   // CPUPIN (panel PICTURE > PROCESSOR): kind 0 cores alike, 1 AMD X3D cache cores, 2 Intel performance cores
float menu_zoom(); void set_menu_zoom(float z); void set_menu_sheet(bool on); bool menu_sheet_mode(); bool map_now(); float map_aspect();   // MAPSHAPE   // MENUSHEET (ac4_hud)   // MENUZOOM (panel HUD & MENUS), saved
float turn_margin(); void set_turn_margin(float m); bool cull_proj(); void set_cull_proj(bool on); // TURNMARGIN / CULLPROJ (panel LOOK), saved
int lens_mode(); void set_lens_mode(int m); // AC4VR: 1 exact off-centre, 2 turned eyes (default)
bool install();
void begin_render(void* command);
void on_present(IDXGISwapChain*);
void discard_present();
const char* rendering_status();
unsigned completed_pairs();
void status();
void draw_ui();
void draw_world_scale_ui();
float world_scale();
bool selected();
void select(bool);
void recenter();
int present_eye();
bool menu_now(); // AC4VR: pause screen / map up (per-world rule)
float menu_ui_scale(); // AC4VR MENUSIZE: menu card scale so it spans the VR panel's HUD width at the HUD distance (1 = as the game)
bool menu_ui_shift(unsigned w, unsigned h, float& dx, float& dy); // AC4VR MENUSHIFT: per-eye pixel offset of the menu
int task_frame_kind(); // AC4VR B6: 0 held (left) frame, 1 update (right) frame while holding, -1 not holding
int marker_anchors(float (*out)[5], int maxN);   // AC4VR B10 MARKEREYES
bool eye_ndc(const float w[3], float out[2], float* sx, float* sy);
bool marker_card(const float w[3], float ax, float ay, float k[3][4]);
bool eye_view_proj(float vp[16], float inv[16], float pos[3]);   // AC4VR GODRAYS: this eye frame's VP (row-vector rows), inverse, eye position   // AC4VR MARKERCARD: stage NDC -> this eye's clip on an upright card
bool camera_axes(float eye[9], float game[9], float pos[3]);   // AC4VR MATCAP: eye camera vs head-free game camera axes (right, forward, up), eye frames only
bool load_capture_due();
bool loading();   // AC4VR: between StartLoadingEvent and EndLoadingEvent   // AC4VR LOADREC: true once, 1.5 s into an armed load
int render_eye();   // AC4VR: eye of the frame being rendered now (-1 L, +1 R, 0 flat)
bool lens_shift(float out[2]);   // AC4VR LIGHTFIX: this eye frame's exact-lens centre terms (P20, P21); false = centred / flat / not patched
bool command(const char* args); // ACBVR live test switches ("aa acb ...")
bool lens_remap(int eye,float out[4]); // R17 HAZEFIX (ACBVR)
}
