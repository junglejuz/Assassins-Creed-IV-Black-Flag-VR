// AC4VR HUDSHEET (B4, 2026-11-20): Black Flag's Scaleform UI draws into the scene's final picture (an eye-size RGBA8
// target) after the post chain, then one blit copies that picture to the back buffer (frame dump 23:05: UI draws via the
// engine's UI draw functions 0x7FB120 / 0x7F1530, both binding the final target + a D24S8 stencil for masks).
// While the render thread is inside one of those functions, every bind of an eye-size target is replaced by our own
// transparent sheet + our own cleared depth-stencil (VR_ESSENTIALS 6 HUDDSV: the scene's stencil breaks Scaleform clip masks).
// The eye pictures stay HUD-free; the sheet is the HUD panel layer (vr::set_hud_texture_provider), shown room-fixed per eye.
// Scope hooks are generic return-address trampolines (x86), so the hooked functions' calling conventions do not matter.
#include "game/ac4/ac4_hud.h"
#include "game/ac4/ac4_fx.h"
#include "game/ac4/acb_window.h"
#include "game/ac4/native_stereo.h"
#include "game/ac4/dlss.h"
#include "core/gfx/frame_inspector.h"
#include "core/gfx/ctx_twin.h"
#include "core/gfx/blit.h"
#include "core/gfx/hud_capture.h"
#include "core/gfx/gfx_hud.h"
#include "core/vr/openxr_runtime.h"
#include "core/util/log.h"
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <MinHook.h>
#include <intrin.h>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace bvr::ac4::hud {
namespace {
constexpr uintptr_t kUiDrawA = 0x7FB120;   // UI batch draw (stack 0x7FB1F0 in the frame dump), ret 8
constexpr uintptr_t kUiDrawB = 0x7F1530;   // UI draw (stack 0x7F158C), ret 4
uintptr_t base{};
uintptr_t va(uintptr_t v) { return base + v - 0x400000; }

std::atomic<bool> enabled{true};
std::atomic<bool> menuEyes{true}; std::atomic<unsigned> menuEyeBinds{};
// MENUSHEET (2026-11-25, JJ: pause card "really blurry" - "I think we should do the proper fix"; map "not fusing and is way too big"):
// map frame dump 00:35 = ~40 flat UI pieces (vs 9805599B / 2FF7CEC1, ps 6103591D / 5A4943EE / 6C3B52D8) painted into the eye picture at
// the SAME pixels in both eyes, before DLSS, at the render size. While a menu is up the UI scope's pieces go onto the HUD sheet again
// (no DLSS, own pixels), the pause card through the GAME's camera (native::set_menu_sheet turns MENUEYECAM off = the flat game's
// card), and the runtime shows the sheet on the room-fixed menu quad: fusable, steady, sharp; size = the panel's pause size slider.
// The hologram room behind stays in the eyes. `aa hud menusheet on|off` (ini MenuSheet, default on).
std::atomic<bool> menuSheet{true};
std::atomic<unsigned> scopes{}, subs{}, sheetFrames{}, otherBinds{}, multiUi{};
// UIGAP (2026-11-27, JJ with OFXR: "HUD markers are still jumping into the 2D HUD sheet"; his log: every marker piece our hooks saw went
// to the eye = the escaping ones were never seen). A frame whose UI step bound the sheet but whose draws never reached our draw hooks =
// d3d11 called a function we have not hooked (context table switch). Logged with time and eye (first 40), counted in the status line.
std::atomic<unsigned> uiDrawsThisFrame{}, uiGapFrames{}, uiLowFrames{}; float uiDrawAvg = 0.f;
thread_local int depth = 0;
thread_local uintptr_t rets[32]; thread_local int top = 0;
// FINALONLY (minimap round map missing on the sheet): only the scene's final picture is substituted, identified as the render
// target bound when the UI pass first starts in a frame (the scene's last bind, frame dump 02723); other eye-size targets the UI
// renders into (offscreen pieces) stay the game's.
ID3D11DeviceContext* immCtx{}; ID3D11Resource* finalRes{}; bool finalSeenThisFrame{};
void note_final_target() {
    if (finalSeenThisFrame || !immCtx) return; finalSeenThisFrame = true;
    ID3D11RenderTargetView* rtv = nullptr; immCtx->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv) return; ID3D11Resource* r = nullptr; rtv->GetResource(&r); rtv->Release();
    if (r) { if (finalRes) finalRes->Release(); finalRes = r; }
}
// OFXRMK-3 (2026-11-29): all 16 whole-frame UI escapes under OFXR were RIGHT-eye frames with the context table in its known switched
// state at Present, and CTXTWIN saw no new function all session - the likely gap: a function variant that lives only for moments inside
// the UI step (OFXR switching protection from its thread), between our polls. Poll at EVERY UI scope entry (cheap compares) and log
// when that is where a new variant turns up.
void ui_scope_poll() {
    if (!immCtx) return;
    const unsigned before = ::bvr::gfx::ctxtwin::state().switches;
    ::bvr::gfx::ctxtwin::poll(immCtx);
    static unsigned logged = 0;
    if (::bvr::gfx::ctxtwin::state().switches != before && logged++ < 40)
        BVR_LOG("[ac4 hud] OFXRMK-3: a new context function variant caught at a UI step (eye %d, scope depth %d)", ::bvr::aa::native::render_eye(), depth);
}
// OWNERTRACE (HUDOWNER H3, 2026-12-01): `aa hud ownertrace N` logs, for the next N UI draw entries, the call chain above the UI draw
// (code addresses on the stack that follow a CALL, scanned 2 KB up - the engine's aligned frames break EBP walks) + this frame's UI
// draw index (aligns with `aa fx hudcensus`). Names the display-object code that draws each marker piece = where an owner can ride.
std::atomic<int> ownerTrace{0};
uintptr_t textLo{}, textHi{};
bool after_call(uintptr_t a) {
    if (a < textLo + 7 || a >= textHi) return false;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(a);
    __try { return p[-5] == 0xE8 || (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) || (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10) || (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// OWNERLINK (HUDOWNER H3): 0x1123600(vp, world, xy, behind) cdecl is called ONLY by the three world-widget updates. Widget = behind - 0x6C
// (callers 0x19422D4 / 0x196516A, UI handle at +0x74) or world - 0x230 (0x195C28A, parameter object at +0x270). Kept per frame; the
// owner trace reports any stack slot of a UI draw that equals a widget, its handle, or its handle's target = an exact owner link.
struct Widget { uintptr_t w, h, ret; float xy[2]; unsigned char behind, on; };
Widget widgets[128]; std::atomic<unsigned> widgetN{}; unsigned widgetSeq = 0; SRWLOCK widgetLock = SRWLOCK_INIT;
using WProj_t = unsigned char(__cdecl*)(void*, const float*, float*, unsigned char*); WProj_t wprojO{};
unsigned char __cdecl wproj_h(void* vp, const float* world, float* xy, unsigned char* behind) {
    const unsigned char r = wprojO(vp, world, xy, behind);
    const uintptr_t ret = uintptr_t(_ReturnAddress()) - base + 0x400000;
    uintptr_t w = 0, h = 0;
    __try {
        if (ret == 0x195C28A) { w = uintptr_t(world) - 0x230; h = *reinterpret_cast<uintptr_t*>(w + 0x270); }
        else { w = uintptr_t(behind) - 0x6C; h = *reinterpret_cast<uintptr_t*>(w + 0x74); }
        AcquireSRWLockExclusive(&widgetLock);
        Widget& x = widgets[widgetSeq++ % 128]; x = Widget{w, h, ret, {xy ? xy[0] : 0.f, xy ? xy[1] : 0.f}, behind ? *behind : (unsigned char)0, r};
        if (widgetN < 128) ++widgetN;
        ReleaseSRWLockExclusive(&widgetLock);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return r;
}
void owner_link(const uintptr_t* sp) {
    Widget ws[128]; unsigned n; AcquireSRWLockShared(&widgetLock); n = widgetN.load(); memcpy(ws, widgets, sizeof ws); ReleaseSRWLockShared(&widgetLock);
    if (!n) return;
    int hits = 0;
    __try {
        for (int i = 0; i < 512 && hits < 6; ++i) {
            const uintptr_t v = sp[i]; if (v < 0x10000) continue;
            for (unsigned k = 0; k < n; ++k) {
                const char* what = v == ws[k].w ? "widget" : v == ws[k].h ? "handle" : nullptr;
                uintptr_t tgt = 0; if (!what && ws[k].h > 0x10000) { tgt = ws[k].h; }
                if (!what && tgt && v == *reinterpret_cast<const uintptr_t*>(tgt)) what = "handle->target";
                if (what) { ++hits; BVR_LOG("[ac4 hud] OWNERLINK uidraw %u stack slot %d = %s of widget %08X (caller %08X, xy %.3f %.3f, on %d)", uiDrawsThisFrame.load(),
                                            i, what, unsigned(ws[k].w), unsigned(ws[k].ret), ws[k].xy[0], ws[k].xy[1], int(ws[k].on)); break; }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
void owner_trace(uintptr_t ret, const uintptr_t* sp) {
    if (ownerTrace.load(std::memory_order_relaxed) <= 0) return;
    owner_link(sp);
    if (!textLo) { textLo = va(0x401000); textHi = va(0x1E00000); }
    char buf[512]; int n = snprintf(buf, sizeof buf, "[ac4 hud] OWNERTRACE eye %d uidraw %u depth %d ret %08X chain:", ::bvr::aa::native::render_eye(),
                                   uiDrawsThisFrame.load(), depth, unsigned(ret - base + 0x400000));
    int found = 0;
    __try {
        for (int i = 0; i < 512 && found < 12 && n < int(sizeof buf) - 24; ++i) {
            const uintptr_t v = sp[i];
            if (after_call(v)) { n += snprintf(buf + n, sizeof buf - n, " %08X", unsigned(v - base + 0x400000)); ++found; }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    BVR_LOG("%s", buf);
    ownerTrace.fetch_sub(1, std::memory_order_relaxed);
}
extern "C" void __cdecl ac4hud_push(uintptr_t ret) { owner_trace(ret, reinterpret_cast<const uintptr_t*>(_AddressOfReturnAddress()) + 1); if (top < 32) rets[top] = ret; ++top; ui_scope_poll(); if (depth++ == 0) { ++scopes; note_final_target(); bvr::frame_inspector::set_cb_shadow(true); bvr::frame_inspector::map_ptr_scope(true); } }   // B10: the UI's constants are copied only during the UI pass (MARKEREYES)
void ui_scope_ended();
extern "C" uintptr_t __cdecl ac4hud_pop() { --depth; --top; if (depth == 0) { ui_scope_ended(); bvr::frame_inspector::set_cb_shadow(false); bvr::frame_inspector::map_ptr_scope(false); } return top >= 0 && top < 32 ? rets[top] : 0; }
void* origA{}; void* origB{};
extern "C" void ac4hud_leave();
__declspec(naked) void ac4hud_leave() {
    __asm {
        sub esp, 4
        push eax
        push ecx
        push edx
        call ac4hud_pop
        mov [esp + 12], eax
        pop edx
        pop ecx
        pop eax
        ret
    }
}
__declspec(naked) void enterA() {
    __asm {
        push eax
        push ecx
        push edx
        push dword ptr [esp + 12]
        call ac4hud_push
        add esp, 4
        pop edx
        pop ecx
        pop eax
        mov dword ptr [esp], offset ac4hud_leave
        jmp dword ptr [origA]
    }
}
__declspec(naked) void enterB() {
    __asm {
        push eax
        push ecx
        push edx
        push dword ptr [esp + 12]
        call ac4hud_push
        add esp, 4
        pop edx
        pop ecx
        pop eax
        mov dword ptr [esp], offset ac4hud_leave
        jmp dword ptr [origB]
    }
}

// Our sheet (eye size, RGBA8) + depth-stencil, cleared at the first substitution of each frame.
ID3D11Texture2D* sheet{}; ID3D11RenderTargetView* sheetRtv{}; ID3D11Texture2D* depthTex{}; ID3D11DepthStencilView* sheetDsv{};
unsigned sheetW{}, sheetH{}; bool clearedThisFrame{}, usedThisFrame{}, usedLastFrame{};
// HUDWIDE (2026-11-20): the UI lays its 16:9 stage over the whole eye picture (menus stretched tall in the square eye).
// The sheet is 16:9 and every UI viewport is mapped from the eye picture onto it, so the stage keeps its shape; the full
// viewport goes back when the UI pass ends (the final blit relies on it).
// wide: viewport remap broke Scaleform glyphs (P0 23:32) - off; the panel shape is set at the quad instead (set_hud_aspect).
std::atomic<bool> wide{false}; ID3D11DeviceContext* uiCtx{}; bool sheetBound{}, viewportMoved{}; unsigned eyeW{}, eyeH{};
std::atomic<unsigned> viewportMaps{};
void sheet_size(unsigned w, unsigned h, unsigned& sw, unsigned& sh) { if (!wide) { sw = w; sh = h; return; } sw = w < 1280 ? 1280 : w; sh = (sw * 9 / 16) & ~1u; }
bool ownViewport{};
std::atomic<int> vpTrace{12};
void set_sheet_viewport(ID3D11DeviceContext* ctx) { D3D11_VIEWPORT v{0, 0, float(sheetW), float(sheetH), 0, 1}; ownViewport = true; ctx->RSSetViewports(1, &v); ownViewport = false; viewportMoved = true; }
// MENUSHIFT (2026-11-25): while a menu is up the UI drawn into the eye picture is moved by this eye's offset (native::menu_ui_shift)
// - a pure translation of every UI viewport and scissor (scaling broke Scaleform glyphs before); full viewport restored at scope end.
bool menuShiftBound{}, menuVpMoved{}; float mdx{}, mdy{}; unsigned menuW{}, menuH{}; ID3D11DeviceContext* menuCtx{}; std::atomic<unsigned> menuShifts{};
void apply_menu_viewport(ID3D11DeviceContext* ctx) {
    D3D11_VIEWPORT v{}; UINT n = 1; ctx->RSGetViewports(&n, &v); if (!n) v = D3D11_VIEWPORT{0, 0, float(menuW), float(menuH), 0, 1};
    v.TopLeftX += mdx; v.TopLeftY += mdy; ownViewport = true; ctx->RSSetViewports(1, &v); ownViewport = false; menuVpMoved = true; menuCtx = ctx; ++menuShifts;
}
void ui_scope_ended() {
    if (menuVpMoved && menuCtx && menuW) { bvr::frame_inspector::ScopedSuppress q; D3D11_VIEWPORT v{0, 0, float(menuW), float(menuH), 0, 1}; ownViewport = true; menuCtx->RSSetViewports(1, &v); ownViewport = false; }
    menuVpMoved = false; menuShiftBound = false;
    if (viewportMoved && uiCtx && eyeW) { bvr::frame_inspector::ScopedSuppress q; D3D11_VIEWPORT v{0, 0, float(eyeW), float(eyeH), 0, 1}; uiCtx->RSSetViewports(1, &v); }
    viewportMoved = false; sheetBound = false;
}
bool viewport_tap(ID3D11DeviceContext*, unsigned n, void* vps) {
    if (!ownViewport && menuShiftBound && depth > 0) { auto* v = static_cast<D3D11_VIEWPORT*>(vps); for (unsigned i = 0; i < n; ++i) { v[i].TopLeftX += mdx; v[i].TopLeftY += mdy; } menuVpMoved = true; return true; }
    if (ownViewport || depth <= 0 || !sheetBound || !wide || !eyeW || !eyeH) return false;
    auto* v = static_cast<D3D11_VIEWPORT*>(vps); const float kx = float(sheetW) / eyeW, ky = float(sheetH) / eyeH;
    if (vpTrace.fetch_sub(1) > 0) BVR_LOG("[ac4 hud] UI viewport %.0f,%.0f %.0fx%.0f depth %.2f..%.2f -> x%.3f y%.3f", v[0].TopLeftX, v[0].TopLeftY, v[0].Width, v[0].Height, v[0].MinDepth, v[0].MaxDepth, kx, ky);
    for (unsigned i = 0; i < n; ++i) { v[i].TopLeftX *= kx; v[i].Width *= kx; v[i].TopLeftY *= ky; v[i].Height *= ky; }
    ++viewportMaps; viewportMoved = true; return true;
}
bool scissor_tap(ID3D11DeviceContext*, unsigned n, void* rects) {
    if (menuShiftBound && depth > 0) { auto* r = static_cast<D3D11_RECT*>(rects); const LONG ox = LONG(std::lround(mdx)), oy = LONG(std::lround(mdy));
        for (unsigned i = 0; i < n; ++i) { r[i].left += ox; r[i].right += ox; r[i].top += oy; r[i].bottom += oy; } return true; }
    if (depth <= 0 || !sheetBound || !wide || !eyeW || !eyeH) return false;
    auto* r = static_cast<D3D11_RECT*>(rects); const float kx = float(sheetW) / eyeW, ky = float(sheetH) / eyeH;
    for (unsigned i = 0; i < n; ++i) { r[i].left = LONG(r[i].left * kx); r[i].right = LONG(r[i].right * kx + .999f); r[i].top = LONG(r[i].top * ky); r[i].bottom = LONG(r[i].bottom * ky + .999f); }
    return true;
}
bool ensure(ID3D11DeviceContext* ctx, unsigned ew, unsigned eh) {
    unsigned w{}, h{}; sheet_size(ew, eh, w, h); eyeW = ew; eyeH = eh;
    if (sheet && sheetW == w && sheetH == h) return true;
    if (sheetRtv) sheetRtv->Release(); if (sheet) sheet->Release(); if (sheetDsv) sheetDsv->Release(); if (depthTex) depthTex->Release();
    sheet = nullptr; sheetRtv = nullptr; depthTex = nullptr; sheetDsv = nullptr;
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (!dev) return false;
    D3D11_TEXTURE2D_DESC d{}; d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1; d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    bool ok = SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &sheet)) && SUCCEEDED(dev->CreateRenderTargetView(sheet, nullptr, &sheetRtv));
    D3D11_TEXTURE2D_DESC z = d; z.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; z.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    ok = ok && SUCCEEDED(dev->CreateTexture2D(&z, nullptr, &depthTex)) && SUCCEEDED(dev->CreateDepthStencilView(depthTex, nullptr, &sheetDsv));
    dev->Release(); sheetW = w; sheetH = h;
    BVR_LOG("[ac4 hud] HUD sheet %ux%u %s", w, h, ok ? "created" : "FAILED");
    return ok;
}
bool is_final_target(ID3D11RenderTargetView* rtv, unsigned& w, unsigned& h) {
    if (!rtv) return false;
    ID3D11Resource* r = nullptr; rtv->GetResource(&r); if (!r) return false;
    ID3D11Texture2D* t = nullptr; const bool tex = SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))); r->Release();
    if (!tex) return false;
    D3D11_TEXTURE2D_DESC d{}; t->GetDesc(&d); t->Release();
    unsigned rw{}, rh{}; bvr::acb::render_size(rw, rh);
    w = d.Width; h = d.Height;
    return d.Width == rw && d.Height == rh && (d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) && d.SampleDesc.Count == 1;
}
// DLSS DEPTH (B5): the scene depth (eye-size D24S8, the stencil the UI binds) is snapshotted right before the UI first binds it
// in a frame (the UI later CLEARS it: frame dump 02728), or at the final blit to the back buffer when no UI draws this frame.
ID3D11Resource* sceneDepth{}; ID3D11Texture2D* depthCopy{}; ID3D11ShaderResourceView* depthSrv{}; bool depthThisFrame{}, depthReady{};
ID3D11Resource* backbuffer{}; std::atomic<unsigned> depthCopies{};
void remember_depth(ID3D11DepthStencilView* d) {
    if (!d) return; ID3D11Resource* r = nullptr; d->GetResource(&r); if (!r) return;
    if (r == sceneDepth) { r->Release(); return; }
    if (sceneDepth) sceneDepth->Release(); sceneDepth = r;   // keeps our reference (ACB LENDSAFE: held, not raw)
    if (depthSrv) depthSrv->Release(); if (depthCopy) depthCopy->Release(); depthSrv = nullptr; depthCopy = nullptr;
}
void copy_depth(ID3D11DeviceContext* ctx) {
    if (depthThisFrame || !sceneDepth) return;
    ID3D11Texture2D* t = nullptr; if (FAILED(sceneDepth->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t)))) return;
    D3D11_TEXTURE2D_DESC d{}; t->GetDesc(&d);
    if (!depthCopy) {
        ID3D11Device* dev = nullptr; ctx->GetDevice(&dev);
        D3D11_TEXTURE2D_DESC c = d; c.Format = DXGI_FORMAT_R24G8_TYPELESS; c.BindFlags = D3D11_BIND_SHADER_RESOURCE; c.MiscFlags = 0; c.CPUAccessFlags = 0; c.Usage = D3D11_USAGE_DEFAULT;
        D3D11_SHADER_RESOURCE_VIEW_DESC v{}; v.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS; v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; v.Texture2D.MipLevels = 1;
        const bool ok = dev && SUCCEEDED(dev->CreateTexture2D(&c, nullptr, &depthCopy)) && SUCCEEDED(dev->CreateShaderResourceView(depthCopy, &v, &depthSrv));
        BVR_LOG("[ac4 dlss] scene depth copy %ux%u fmt %u %s", d.Width, d.Height, unsigned(d.Format), ok ? "created" : "FAILED");
        if (dev) dev->Release();
    }
    if (depthCopy) { ctx->CopyResource(depthCopy, t); bvr::ac4::fx::redz_dlss_depth(ctx, depthCopy); depthThisFrame = true; ++depthCopies; }   // REDZ 2
    t->Release();
}
bool is_backbuffer(ID3D11RenderTargetView* rtv) {
    if (!rtv || !backbuffer) return false; ID3D11Resource* r = nullptr; rtv->GetResource(&r); const bool same = r == backbuffer; if (r) r->Release(); return same;
}
bool sheetIsBound{};
// UIALPHA (minimap map invisible on the sheet: raw dump 00:36 - drawn with colour but alpha 0, since Scaleform does not write
// alpha over the opaque scene): every draw onto the sheet gets Batman City's alpha-corrected variant of its blend state
// (gfx_hud::capture_blend: alpha accumulates as coverage), the game's own state goes back after the draw.
ID3D11BlendState* savedBlend{}; FLOAT savedFactor[4]{}; UINT savedMask{}; bool blendSwapped{}; std::atomic<bool> uiAlpha{true}; std::atomic<unsigned> blendSwaps{};
// OFXRMK-4 (2026-11-29): the 4-16 whole-frame UI escapes under OFXR (all right eye, all through hooked functions, no new variant at UI
// steps) fit one cause: sheetIsBound is ONE flag for the process, and every OMSetRenderTargets cleared it - including OFXR's own binds
// from ITS thread mid-UI (it restores the game's targets afterwards, so the game's next pieces still land on the sheet, but our draw taps
// no longer see "UI" = markers stay flat on the sheet). Only the thread that bound the sheet clears the flag; other threads' binds are
// counted and passed through untouched.
DWORD sheetThread = 0; std::atomic<unsigned> foreignBinds{};
bool setrt_tap(ID3D11DeviceContext* ctx, unsigned n, ID3D11RenderTargetView** rtvs, ID3D11DepthStencilView** dsv) {
    if (sheetIsBound && sheetThread && GetCurrentThreadId() != sheetThread) {
        const unsigned k = foreignBinds.fetch_add(1);
        if (k < 20) BVR_LOG("[ac4 hud] OFXRMK-4: a render-target bind from another thread (%lu) while the HUD sheet is bound (UI thread %lu, eye %d) - ignored for the sheet", GetCurrentThreadId(), sheetThread, ::bvr::aa::native::render_eye());
        return false;
    }
    sheetIsBound = false;
    if (depth <= 0 && n >= 1 && is_backbuffer(rtvs[0])) { copy_depth(ctx); return false; }
    if (depth > 0 && n >= 1 && *dsv && !depthThisFrame) { unsigned w{}, h{}; if (is_final_target(rtvs[0], w, h)) { remember_depth(*dsv); copy_depth(ctx); } }
    if (depth <= 0 || !enabled.load(std::memory_order_relaxed) || n < 1) return false;
    if (bvr::aa::native::render_eye() == 0) return false;   // menus / title / loads: the UI stays in the picture (flat screen)
    // MENUEYES (2026-11-23, JJ: pause menu "elements are in a window that moves around in the opposite direction of head movement, it
    // should be fixed in world space"): the pause / map panels are 3D objects of the hologram scene drawn through each frame's EYE
    // camera (sheet captures at head yaw 0 / 25: the panel turns and slides). On the room-fixed quad they were compensated twice.
    // While a menu is up the UI stays in the eye pictures: each eye gets its own view of the panel, fixed in the hologram world.
    if (menuEyes.load(std::memory_order_relaxed) && !menuSheet.load(std::memory_order_relaxed) && bvr::aa::native::menu_now()) {
        ++menuEyeBinds; unsigned mw{}, mh{};
        if (false && is_final_target(rtvs[0], mw, mh) && bvr::aa::native::menu_ui_shift(mw, mh, mdx, mdy))   /* v1 (UI scope) moved nothing visible: off */ { menuW = mw; menuH = mh; menuShiftBound = true; apply_menu_viewport(ctx); }
        else menuShiftBound = false;
        return false; }
    unsigned w{}, h{};
    if (finalRes && rtvs[0]) { ID3D11Resource* r = nullptr; rtvs[0]->GetResource(&r); const bool same = r == finalRes; if (r) r->Release(); if (!same) { ++otherBinds; return false; } }
    if (!is_final_target(rtvs[0], w, h)) { ++otherBinds; if (sheetBound && viewportMoved) { D3D11_VIEWPORT v{0, 0, float(eyeW), float(eyeH), 0, 1}; ctx->RSSetViewports(1, &v); viewportMoved = false; } sheetBound = false; return false; }
    if (!ensure(ctx, w, h)) return false;
    if (!clearedThisFrame) {
        clearedThisFrame = true; const float z[4]{};
        ctx->ClearRenderTargetView(sheetRtv, z); ctx->ClearDepthStencilView(sheetDsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.f, 0);
    }
    rtvs[0] = sheetRtv; if (*dsv) *dsv = sheetDsv; usedThisFrame = true; ++subs; sheetIsBound = true; sheetThread = GetCurrentThreadId();
    uiCtx = ctx; sheetBound = true; if (wide) set_sheet_viewport(ctx);
    if (vpTrace.fetch_sub(1) > 0) { D3D11_VIEWPORT cur{}; UINT nv = 1; ctx->RSGetViewports(&nv, &cur); D3D11_RECT sc{}; UINT ns = 1; ctx->RSGetScissorRects(&ns, &sc); BVR_LOG("[ac4 hud] sheet bound %ux%u: viewport now %.0fx%.0f, scissor %u: %ld,%ld-%ld,%ld", sheetW, sheetH, cur.Width, cur.Height, ns, sc.left, sc.top, sc.right, sc.bottom); }
    return true;
}
// The panel layer: the sheet with its alpha repaired (alpha = max(alpha, max(r, g, b)): Scaleform's blend leaves text with
// less alpha than colour on a transparent target - P0 raw dump: 4.9 % of pixels; the runtime composites premultiplied).
ID3D11Texture2D* panel{}; ID3D11RenderTargetView* panelRtv{}; ID3D11ShaderResourceView* sheetSrv{}; unsigned panelW{}, panelH{};
std::atomic<bool> alphaRepair{true};
// HUDDSV (Batman City / AKN lesson): the UI clears its stencil to its own value before drawing masked pieces (the minimap's
// round map vanished on the sheet: P0 2026-11-21). While the sheet is bound, every game depth-stencil clear is mirrored onto ours.
std::atomic<unsigned> dsvMirrors{};
void clear_dsv_tap(ID3D11DeviceContext* ctx, ID3D11DepthStencilView* dsv, unsigned flags, float d, unsigned char st) {
    // The UI's stencil clear runs in a UI helper OUTSIDE the scoped draw functions (frame dump: stack 0x7F31C4), so match the
    // resource instead: a clear of the scene depth-stencil after the sheet was bound this frame = the UI's mask clear.
    if (!sheetDsv || !usedThisFrame || !dsv || !sceneDepth) return;
    ID3D11Resource* r = nullptr; dsv->GetResource(&r); const bool ui = r == sceneDepth; if (r) r->Release();
    if (!ui) return;
    ctx->ClearDepthStencilView(sheetDsv, flags, d, st); ++dsvMirrors;
}
ID3D11Texture2D* provider(ID3D11DeviceContext* ctx) {
    if (!enabled.load() || !usedLastFrame || !sheet) return nullptr;
    if (!alphaRepair.load() || !ctx) return sheet;
    if (!panel || panelW != sheetW || panelH != sheetH) {
        if (panelRtv) panelRtv->Release(); if (panel) panel->Release(); if (sheetSrv) sheetSrv->Release(); panelRtv = nullptr; panel = nullptr; sheetSrv = nullptr;
        ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (!dev) return sheet;
        D3D11_TEXTURE2D_DESC d{}; sheet->GetDesc(&d);
        const bool ok = SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &panel)) && SUCCEEDED(dev->CreateRenderTargetView(panel, nullptr, &panelRtv)) && SUCCEEDED(dev->CreateShaderResourceView(sheet, nullptr, &sheetSrv));
        dev->Release(); panelW = sheetW; panelH = sheetH; if (!ok) return sheet;
    }
    bvr::frame_inspector::ScopedSuppress quiet;
    return bvr::blit::alpha_repair_full(ctx, panelRtv, sheetSrv, panelW, panelH) ? panel : sheet;
}
} // namespace

bool capture_eye(ID3D11DeviceContext* ctx, int eye, ID3D11Texture2D* dst, ID3D11Texture2D* bb);
bool hold_left(ID3D11DeviceContext* ctx, ID3D11Texture2D* dst, ID3D11Texture2D* bb);
void finish_left(ID3D11DeviceContext* ctx, ID3D11Texture2D* dst);
// OFXRMK-5 (2026-11-29, JJ after OFXRMK-4: markers no longer jump, but "the existing HUD elements on the HUD sheet started flickering
// yellow where presumably the alpha channel is"): with the flag kept on during OFXR's own binds, OFXR's draws from ITS thread were taken
// for UI draws (alpha-corrected blend swap, marker matching, counting). Every sheet decision now also requires the sheet's own thread.
bool on_sheet_thread() { return sheetThread && GetCurrentThreadId() == sheetThread; }
bool ui_bound() { return sheetIsBound && on_sheet_thread(); }
void note_ui_draw() { if (sheetIsBound && on_sheet_thread()) uiDrawsThisFrame.fetch_add(1, std::memory_order_relaxed); }
// MENUSHEET v3 (2026-11-25, JJ: in the pause screen "the mouse cursor and some text down the bottom, saying resume simulation, simulation
// paused ... are moving around with my head"): menu pieces drawn OUTSIDE the UI scope (cursor, status line) stayed in the eye picture.
// ac4_fx sends every menu-shader draw onto the final eye target here while a menu is up; it is drawn on the sheet instead.
std::atomic<unsigned> menuLoosePieces{};
bool menu_piece_to_sheet(ID3D11DeviceContext* ctx, unsigned n) {
    if (!menuSheet.load(std::memory_order_relaxed) || sheetIsBound || !enabled.load(std::memory_order_relaxed) || bvr::aa::native::render_eye() == 0 || !bvr::aa::native::menu_now()) return false;
    ID3D11RenderTargetView* rt = nullptr; ID3D11DepthStencilView* ds = nullptr; ctx->OMGetRenderTargets(1, &rt, &ds);
    unsigned w{}, h{}; const bool fin = is_final_target(rt, w, h) && ensure(ctx, w, h);
    if (!fin) { if (rt) rt->Release(); if (ds) ds->Release(); return false; }
    bvr::frame_inspector::ScopedSuppress quiet;
    if (!clearedThisFrame) { clearedThisFrame = true; const float z[4]{}; ctx->ClearRenderTargetView(sheetRtv, z); ctx->ClearDepthStencilView(sheetDsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.f, 0); }
    ctx->OMSetRenderTargets(1, &sheetRtv, sheetDsv);
    ID3D11BlendState* sb = nullptr; FLOAT sf[4]{}; UINT sm{}; ctx->OMGetBlendState(&sb, sf, &sm);
    if (uiAlpha.load(std::memory_order_relaxed)) if (ID3D11BlendState* v = bvr::gfx_hud::capture_blend(ctx)) ctx->OMSetBlendState(v, sf, sm);
    bool indexed = false; unsigned start = 0; int basev = 0; bvr::frame_inspector::draw_args(&indexed, &start, &basev);
    if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);
    ctx->OMSetBlendState(sb, sf, sm); if (sb) sb->Release();
    ctx->OMSetRenderTargets(1, &rt, ds); if (rt) rt->Release(); if (ds) ds->Release();
    usedThisFrame = true; if (menuLoosePieces.fetch_add(1) < 3) BVR_LOG("[ac4 hud] MENUSHEET: a menu piece outside the UI step drawn on the panel");
    return true;
}
ID3D11RenderTargetView* finalRtv{}; ID3D11Resource* finalRtvRes{};
ID3D11RenderTargetView* final_rtv(ID3D11DeviceContext* ctx) {
    if (!finalRes) return nullptr;
    if (finalRtv && finalRtvRes == finalRes) return finalRtv;
    if (finalRtv) { finalRtv->Release(); finalRtv = nullptr; }
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (!dev) return nullptr;
    dev->CreateRenderTargetView(finalRes, nullptr, &finalRtv); dev->Release(); finalRtvRes = finalRes; return finalRtv;
}
void pre_draw(ID3D11DeviceContext* ctx) {
    if (!sheetIsBound || !on_sheet_thread() || !uiAlpha.load(std::memory_order_relaxed) || blendSwapped) return;
    ID3D11BlendState* v = bvr::gfx_hud::capture_blend(ctx); if (!v) return;
    ctx->OMGetBlendState(&savedBlend, savedFactor, &savedMask); ctx->OMSetBlendState(v, savedFactor, savedMask); blendSwapped = true; ++blendSwaps;
}
void post_draw(ID3D11DeviceContext* ctx) {
    if (!blendSwapped || !on_sheet_thread()) return; blendSwapped = false;   // OFXRMK-5: only the draw that swapped restores
    ctx->OMSetBlendState(savedBlend, savedFactor, savedMask); if (savedBlend) { savedBlend->Release(); savedBlend = nullptr; }
}
bool install() {
    base = uintptr_t(GetModuleHandleW(nullptr));
    auto sig = [](uintptr_t a, const unsigned char* b, size_t n) { __try { return !memcmp(reinterpret_cast<void*>(a), b, n); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } };
    static const unsigned char sa[] = {0x55, 0x8b, 0xec, 0xb8, 0x0c, 0x40, 0x00, 0x00}, sb[] = {0x55, 0x8b, 0xec, 0x56, 0x8b, 0xf1, 0x8b, 0x4e, 0x10};
    if (!sig(va(kUiDrawA), sa, sizeof sa) || !sig(va(kUiDrawB), sb, sizeof sb)) { BVR_LOG("[ac4 hud] UI draw signatures mismatch - HUD sheet off"); return false; }
    if (MH_CreateHook(reinterpret_cast<void*>(va(kUiDrawA)), reinterpret_cast<void*>(&enterA), &origA) != MH_OK ||
        MH_CreateHook(reinterpret_cast<void*>(va(kUiDrawB)), reinterpret_cast<void*>(&enterB), &origB) != MH_OK) { BVR_LOG("[ac4 hud] hooks FAILED"); return false; }
    MH_QueueEnableHook(reinterpret_cast<void*>(va(kUiDrawA))); MH_QueueEnableHook(reinterpret_cast<void*>(va(kUiDrawB)));
    {   // OWNERLINK: widget projection 0x1123600 (prologue push ebx; mov ebx,esp; sub esp,8; and esp,-16)
        static const unsigned char sw[] = {0x53, 0x8b, 0xdc, 0x83, 0xec, 0x08, 0x83, 0xe4, 0xf0};
        const bool ok = sig(va(0x1123600), sw, sizeof sw) && MH_CreateHook(reinterpret_cast<void*>(va(0x1123600)), reinterpret_cast<void*>(&wproj_h), reinterpret_cast<void**>(&wprojO)) == MH_OK;
        if (ok) MH_QueueEnableHook(reinterpret_cast<void*>(va(0x1123600)));
        BVR_LOG("[ac4 hud] OWNERLINK widget projection 0x1123600 %s", ok ? "hooked" : "NOT hooked (signature)");
    }
    if (MH_ApplyQueued() != MH_OK) return false;
    // The core's legacy gameswf HUD lane (BioShock) classifies by "draws after the tonemap on the same target" and, armed on
    // stereo frames, grabbed AC4's gameplay HUD at draw time (before this sheet) plus scene-sampling post draws = the dark
    // rectangles JJ saw in the mirror (2026-11-20 23:58). Off for AC4: the UI goes through this sheet only.
    bvr::hud::set_enabled(false);
    bvr::frame_inspector::set_setrt_tap(&setrt_tap);
    bvr::frame_inspector::set_clear_dsv_tap(&clear_dsv_tap);
    bvr::frame_inspector::set_draw_after(&post_draw);
    bvr::frame_inspector::set_draw_indexed_after(&post_draw);
    bvr::frame_inspector::set_viewport_tap(&viewport_tap);
    bvr::frame_inspector::set_scissor_tap(&scissor_tap);
    vr::set_hud_texture_provider(&provider);
    vr::set_hud_aspect(16.f / 9.f);
    // MENUFAR (JJ 2026-11-21: pause / map "a little bit better, but they could be a little bit further out still"): 4.5 -> 6 m, same angle.
    vr::set_hud_menu_quad(6.0f, 5.73f * 6.0f / 4.5f);
    { wchar_t ini[MAX_PATH]; swprintf_s(ini, L"%s\\ac4vr.ini", bvr::log::data_dir()); menuSheet = GetPrivateProfileIntW(L"AC4VR", L"MenuSheet", 1, ini) != 0;
      bvr::aa::native::set_menu_sheet(menuSheet.load()); }
    {   // MENUSHAPE (JJ 2026-11-23: "the main menu is in 16:9 and so is a little bit stretched horizontally"): the flat screen's
        // width / height, x1000 in ac4vr.ini ScreenAspect (default 1778 = 16:9); `aa hud screen <x1000>` sets + saves it live.
        wchar_t ini[MAX_PATH]; swprintf_s(ini, L"%s\\ac4vr.ini", bvr::log::data_dir());
        const int a = int(GetPrivateProfileIntW(L"AC4VR", L"ScreenAspect", 1778, ini));
        vr::set_screen_aspect((a >= 500 && a <= 3000 ? a : 1778) / 1000.f);
    }   // menus on the flat screen: the 16:9 stage un-stretched too   // the UI stage is 16:9, stretched over the eye picture: the panel un-stretches it
    vr::set_eye_capture_hook(&capture_eye);
    vr::set_eye_defer_hooks(&hold_left, &finish_left);   // DLSSOVERLAP: LEFT NGX runs while the engine renders RIGHT
    BVR_LOG("[ac4 hud] HUD sheet installed (UI draws 0x7FB120 / 0x7F1530 -> own sheet + depth-stencil)");
    return true;
}
// DLSS per eye (B5): the eye copy goes through the 64-bit helper (game picture HUD-free + scene depth -> full-size eye image).
bool capture_eye(ID3D11DeviceContext* ctx, int eye, ID3D11Texture2D* dst, ID3D11Texture2D* bb) {
    if (!bvr::aa::dlss::mode() && !bvr::aa::dlss::left_pending()) return false;
    bvr::aa::native::Camera c{}; if (!bvr::aa::native::camera(c) || c.eye != eye) return false;
    return bvr::aa::dlss::process(ctx, c, bb, depthReady ? depthSrv : nullptr, dst, false);
}
// DLSSOVERLAP (2026-11-26 PERF2, sim at JJ's sizes: DLSS off 52 vs on 34 pairs/s; "overlap=1 sync=2" = the overlap path NEVER ran:
// capture_eye always passed deferLeft false and the runtime's defer hooks were never registered - the ACBVR port missed them).
// LEFT eye of a held pair: its NGX evaluation is queued and runs while the engine renders the RIGHT eye; the runtime keeps the left
// headset image acquired and calls finish_left after the right eye's capture (ACBVR d3d9_bridge hold_left / finish_left).
bool hold_left(ID3D11DeviceContext* ctx, ID3D11Texture2D* dst, ID3D11Texture2D* bb) {
    if (!bvr::aa::dlss::mode() && !bvr::aa::dlss::left_pending()) return false;
    bvr::aa::native::Camera c{}; if (!bvr::aa::native::camera(c) || c.eye != 0) return false;
    return bvr::aa::dlss::process(ctx, c, bb, depthReady ? depthSrv : nullptr, dst, true);
}
std::atomic<unsigned> finishFails{};
void finish_left(ID3D11DeviceContext* ctx, ID3D11Texture2D* dst) {
    if (!bvr::aa::dlss::left_pending()) return;
    if (!bvr::aa::dlss::finish_left(ctx, dst) && finishFails.fetch_add(1) < 4) BVR_LOG("[aa DLSS] deferred LEFT evaluation failed (rollback %d)", int(bvr::aa::dlss::rollback_left()));
}
ID3D11ShaderResourceView* afw_depth() { return depthReady ? depthSrv : nullptr; }
void on_present(IDXGISwapChain* sc) {
    if (sc) { ID3D11Texture2D* b = nullptr; if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&b)))) { if (b != backbuffer) { if (backbuffer) backbuffer->Release(); backbuffer = b; } else b->Release(); } }
    static bool prewarmed = false; if (!prewarmed && sc) { ID3D11Device* dev = nullptr; if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev)))) { bvr::aa::dlss::prewarm(dev); dev->Release(); prewarmed = true; } }
    depthReady = depthThisFrame; depthThisFrame = false; finalSeenThisFrame = false;
    if (!immCtx && sc) { ID3D11Device* dv = nullptr; if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dv)))) { dv->GetImmediateContext(&immCtx); dv->Release(); } }
    if (usedThisFrame) ++sheetFrames;
    {   // UIGAP: the sheet was used but our draw hooks saw none (or far fewer than usual) of its draws
        const unsigned dn = uiDrawsThisFrame.exchange(0, std::memory_order_relaxed);
        if (usedThisFrame) {
            const bool gap = dn == 0, low = !gap && uiDrawAvg > 20.f && dn < uiDrawAvg * 0.5f;
            if (gap) {   // OFXRMK-2 (2026-11-29): whole-frame escapes happen ONLY with OFXR (41 vs 0 in 7 sessions without). Log each one
                // (first 150) with the drawing route live at that moment: the immediate context's Draw / DrawIndexed / DrawIndexedInstanced
                // table entries and the context the UI step bound the sheet on (compare with the HOOKWATCH / CTXTWIN addresses).
                static unsigned noneLogged = 0;
                if (noneLogged++ < 150) {
                    void** vt = immCtx ? *reinterpret_cast<void***>(immCtx) : nullptr;
                    void** uvt = uiCtx ? *reinterpret_cast<void***>(uiCtx) : nullptr;
                    BVR_LOG("[ac4 hud] OFXRMK none #%u eye %d tid %lu | imm %p [12] %p [13] %p [20] %p | ui ctx %p%s [12] %p",
                            noneLogged, ::bvr::aa::native::render_eye(), GetCurrentThreadId(), (void*)immCtx, vt ? vt[12] : nullptr, vt ? vt[13] : nullptr, vt ? vt[20] : nullptr,
                            (void*)uiCtx, uiCtx == immCtx ? " (= imm)" : " (OTHER)", uvt ? uvt[12] : nullptr);
                }
            }
            if (gap || low) { const unsigned k = (gap ? uiGapFrames : uiLowFrames).fetch_add(1);
                if (uiGapFrames.load() + uiLowFrames.load() <= 40) BVR_LOG("[ac4 hud] UIGAP: %s - sheet used, our draw hooks saw %u UI draws (usual %.0f), eye %d (#%u)", gap ? "NO draws" : "few draws", dn, uiDrawAvg, ::bvr::aa::native::render_eye(), k + 1); }
            else uiDrawAvg = uiDrawAvg ? uiDrawAvg * 0.98f + dn * 0.02f : float(dn);
        }
    }
    {   // UIPASSES (2026-11-27, marker flicker + minimap brighter at the same moment): presents whose frame ran the UI step more than
        // once (the sheet drawn twice = translucent pieces brighter) are logged (first 20, then a count per status).
        static unsigned lastScopes = 0; static ULONGLONG at = 0; const unsigned sc = scopes.load(), d = sc - lastScopes; lastScopes = sc;
        if (d > 6) { const unsigned k = multiUi.fetch_add(1);   /* the UI step normally runs 6 scopes a frame */ if (k < 20) BVR_LOG("[ac4 hud] UIPASSES: %u UI steps in one frame (eye %d, sheet cleared %d)", d, ::bvr::aa::native::render_eye(), int(clearedThisFrame)); }
        (void)at; }
    usedLastFrame = usedThisFrame; usedThisFrame = false; clearedThisFrame = false;
}
bool command(const char* a) {
    if (!_strnicmp(a, "ownertrace", 10)) { int n = atoi(a + 10); ownerTrace = n > 0 ? (n < 2000 ? n : 2000) : 200;
        BVR_LOG("[ac4 hud] OWNERTRACE armed for %d UI draw entries; widgets seen %u (ring 128)", ownerTrace.load(), widgetN.load());
        AcquireSRWLockShared(&widgetLock); const unsigned wn = widgetN.load() < 128 ? widgetN.load() : 128;
        for (unsigned k = 0; k < wn && k < 24; ++k) { const Widget& x = widgets[(widgetSeq - 1 - k) % 128];
            BVR_LOG("[ac4 hud] OWNERLINK widget %08X handle %08X caller %08X xy %.3f %.3f behind %d on %d", unsigned(x.w), unsigned(x.h), unsigned(x.ret), x.xy[0], x.xy[1], int(x.behind), int(x.on)); }
        ReleaseSRWLockShared(&widgetLock); return true; }
    if (!_stricmp(a, "menusheet on") || !_stricmp(a, "menusheet off")) { menuSheet = !_stricmp(a, "menusheet on"); bvr::aa::native::set_menu_sheet(menuSheet.load());
        wchar_t ini[MAX_PATH]; swprintf_s(ini, L"%s\\ac4vr.ini", bvr::log::data_dir()); WritePrivateProfileStringW(L"AC4VR", L"MenuSheet", menuSheet ? L"1" : L"0", ini);
        BVR_LOG("[ac4 hud] MENUSHEET %s", menuSheet.load() ? "on: pause / map pieces on the sharp floating panel" : "off: pause / map pieces in the 3D picture"); return true; }
    if (!_strnicmp(a, "screen ", 7)) {   // MENUSHAPE: menu / title screen width / height x1000 (1778 = 16:9, 0 = the picture's own)
        const int v = atoi(a + 7); if (v != 0 && (v < 500 || v > 3000)) return false;
        vr::set_screen_aspect(v / 1000.f);
        wchar_t ini[MAX_PATH], t[16]; swprintf_s(ini, L"%s\\ac4vr.ini", bvr::log::data_dir()); swprintf_s(t, L"%d", v);
        WritePrivateProfileStringW(L"AC4VR", L"ScreenAspect", t, ini);
        BVR_LOG("[ac4 hud] MENUSHAPE: menu screen shape %.3f (%s), saved", v / 1000.f, v ? "width / height" : "the picture's own");
        return true;
    }
    if (!_stricmp(a, "menueyes on")) { menuEyes = true; BVR_LOG("[ac4 hud] MENUEYES on: menu UI stays in the eye pictures"); return true; }
    if (!_stricmp(a, "menueyes off")) { menuEyes = false; BVR_LOG("[ac4 hud] MENUEYES off: menu UI on the menu quad"); return true; }
    if (!_stricmp(a, "on")) { enabled = true; BVR_LOG("[ac4 hud] sheet on"); return true; }
    if (!_stricmp(a, "wide on")) { wide = true; BVR_LOG("[ac4 hud] 16:9 sheet"); return true; }
    if (!_stricmp(a, "wide off")) { wide = false; BVR_LOG("[ac4 hud] eye-shaped sheet (stretched UI)"); return true; }
    if (!_stricmp(a, "uialpha on")) { uiAlpha = true; return true; }
    if (!_stricmp(a, "uialpha off")) { uiAlpha = false; return true; }
    if (!_stricmp(a, "alpha on")) { alphaRepair = true; return true; }
    if (!_stricmp(a, "alpha off")) { alphaRepair = false; return true; }
    if (!_stricmp(a, "off")) { enabled = false; BVR_LOG("[ac4 hud] sheet off (HUD stays in the eye pictures)"); return true; }
    return false;
}
void status() { BVR_LOG("[ac4 hud] MENUEYES %u: menu binds kept in the eyes %u | MENUSHIFT binds shifted %u (last %.1f, %.1f px)", unsigned(menuEyes.load()), menuEyeBinds.load(), menuShifts.load(), mdx, mdy); BVR_LOG("[ac4 hud] enabled %u substitutions %u frames with HUD %u (UIGAP none %u few %u, usual %.0f draws) other binds in UI %u | depth copies %u | sheet %ux%u viewport maps %u stencil mirrors %u blend swaps %u", unsigned(enabled.load()), subs.load(), sheetFrames.load(), uiGapFrames.load(), uiLowFrames.load(), uiDrawAvg, otherBinds.load(), depthCopies.load(), sheetW, sheetH, viewportMaps.load(), dsvMirrors.load(), blendSwaps.load()); }
ID3D11Texture2D* sheet_texture() { return usedLastFrame ? sheet : nullptr; }
void release_backbuffer_refs() {
    unsigned n = 0;
    if (finalRtv) { finalRtv->Release(); finalRtv = nullptr; finalRtvRes = nullptr; ++n; }
    if (finalRes) { finalRes->Release(); finalRes = nullptr; ++n; }
    if (backbuffer) { backbuffer->Release(); backbuffer = nullptr; ++n; }
    BVR_LOG("[ac4 hud] WINLIVE: %u back-buffer reference(s) dropped for the game's resize", n);
}
// Raw RGBA of the sheet (alpha included; the BMP writer drops it): <path> = 8-byte header (w, h) + w*h*4 bytes.
bool save_raw(ID3D11DeviceContext* ctx, const wchar_t* path) {
    if (!sheet || !ctx) return false;
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (!dev) return false;
    D3D11_TEXTURE2D_DESC d{}; sheet->GetDesc(&d); d.BindFlags = 0; d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr; const bool ok = SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &st)); dev->Release(); if (!ok) return false;
    ctx->CopyResource(st, sheet); D3D11_MAPPED_SUBRESOURCE m{}; bool done = false;
    if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        FILE* f = nullptr; if (_wfopen_s(&f, path, L"wb") == 0 && f) { unsigned hdr[2] = {d.Width, d.Height}; fwrite(hdr, 4, 2, f);
            for (unsigned y = 0; y < d.Height; ++y) fwrite(static_cast<char*>(m.pData) + size_t(y) * m.RowPitch, 4, d.Width, f); fclose(f); done = true; }
        ctx->Unmap(st, 0);
    }
    st->Release(); return done;
}
}
