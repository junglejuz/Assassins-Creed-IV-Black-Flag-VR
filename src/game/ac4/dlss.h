#pragma once
#include "native_stereo.h"
#include <d3d11.h>
namespace bvr::aa::dlss {
void init_settings();
void set_mode(int,bool persist=true);int mode();bool active();
void status_line(char*,unsigned);
bool jitter(unsigned generation,unsigned w,unsigned h,float&,float&);
// The scene is already mapped to its actual XR lens, with no HUD.
bool process(ID3D11DeviceContext*,const native::Camera&,ID3D11Texture2D* scene,
             ID3D11ShaderResourceView* actualDepth,ID3D11Texture2D* output,bool deferLeftAllowed=true);
bool rollback_left();
bool finish_left(ID3D11DeviceContext*,ID3D11Texture2D*);
bool left_pending();bool overlap();void set_overlap(bool,bool persist=true);
void reset();void mvcheck(int n);void set_jitter_scale(float s);void status();void draw_ui();
// DLSSMODEL (ACBVR P1, port of ACUVR panel "DLSS MODEL", JJ 2026-11-20): NGX render-preset hint for every quality key.
// 0 = automatic (the library's default), 13 = M (sharpest), 11 = K (sharp, faster), 5 = E (fastest, softer). The helper
// rebuilds both eye features when it changes. driver_preset() = the model the NVIDIA driver forces (0 = none).
int preset();void set_preset(int,bool persist=true);int driver_preset();
void set_gpu_wait(bool on);   // P2 DLSSGPUWAIT
void prewarm(ID3D11Device*); // start the helper in the background as soon as the game's device exists (never blocks)
void shutdown();
bool fixture(ID3D11DeviceContext*,ID3D11Texture2D*,ID3D11ShaderResourceView*,const wchar_t* helper);
}
