#pragma once
struct ID3D11Texture2D;
struct ID3D11RenderTargetView;
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;
struct IDXGISwapChain;
namespace bvr::ac4::hud {
bool install();
void on_present(IDXGISwapChain* sc);   // render thread, at the start of the Present work (rolls the per-frame state)
bool command(const char* args);  // aa hud on|off
void status();
ID3D11Texture2D* sheet_texture();
void pre_draw(ID3D11DeviceContext* ctx);   // called by the draw taps (ac4_fx) before every game draw
void post_draw(ID3D11DeviceContext* ctx);
bool ui_bound();
void note_ui_draw();   // UIGAP: a draw reached our hooks
bool menu_piece_to_sheet(ID3D11DeviceContext* ctx, unsigned n);   // MENUSHEET v3: a menu-shader draw outside the UI scope -> the panel
struct ID3D11RenderTargetView* final_rtv(ID3D11DeviceContext* ctx);   // the eye picture the UI was redirected away from (B10 MARKEREYES)   // a UI draw onto the HUD sheet is being issued (render thread)
bool save_raw(ID3D11DeviceContext* ctx, const wchar_t* path);
ID3D11ShaderResourceView* afw_depth();   // AFW: this frame's scene depth copy (null when none was taken this frame)
// WINLIVE: drop every reference this module holds on the game's back buffer (held back buffer, final target + its view) so the
// game's ResizeBuffers can succeed. Re-learned at the next present / UI step.
void release_backbuffer_refs();
}
