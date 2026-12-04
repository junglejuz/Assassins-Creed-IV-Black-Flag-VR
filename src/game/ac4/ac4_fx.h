#pragma once
struct ID3D11ShaderResourceView; struct ID3D11DeviceContext; struct ID3D11Texture2D;
namespace bvr::ac4::fx {
bool install();                  // before the game creates its device (shader creation hooks)
bool command(const char* args);  // aa fx flare on|off, aa fx drops on|off  (on = removed)
void status();
bool removed(int kind);          // 0 lens flare, 1 lens raindrops
void set_removed(int kind, bool on);
bool tag_jitter_hold();          // TAGJIT mode 2: true while the eagle / tag glow chain ran in the last 0.5 s (the DLSS nudge is held at 0)
unsigned take_menu_text_draws(); unsigned take_menu_panel_draws();   // MAPSHAPE: panel draws (vs 9805599B + ps 6103591D) since the last call   // MENUTEXT: distance-field text draws (vs 2FF7CEC1 + ps 5A4943EE) since the last call
int objmv_gate();                                    // OBJGATE: ignore object motion above this many pixels (0 = off)
int objmv_dilate();                                  // OBJDILATE radius in pixels (0 = off)
int objmv_mode();                                    // OBJMV 0 off, 1 own eye, 2 right eye for both (left reprojected)
ID3D11ShaderResourceView* objmv_srv(int eye);
bool aim_seen(unsigned ms);   // AIMMARK: the pistol reticle was drawn in the last ms (= aiming)
bool auto_capture_due();   // MKAUTO v2: a capture is due (new popup text moved into 3D)
void dump_hud_pieces(const wchar_t* dir);   // MKRING: last ~2.5 s of UI pieces -> hud_pieces.txt
bool redz_dlss_depth(ID3D11DeviceContext* ctx, ID3D11Texture2D* dst);   // REDZ 2: replace DLSS's depth copy with the corrected depth       // OBJMV: eye 0 L / 1 R object motion (NDC cur - prev, R16G16F), null if stale
}
