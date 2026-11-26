// ACBVR window: the render size lever.
// Brotherhood windowed renders every target at the size GetWindowRect reports for its window (LIVE 2026-11-19: after a
// resize to client 1920x1080 it reset to 1926x1109 = the outer rect). It imports no GetClientRect/SetWindowPos/MoveWindow.
// So: patch the exe's GetWindowRect import and report the eye render size for the game window; the real window is fitted
// to the desktop as a mirror. Size source: <exe dir>\ac4vr\launch.ini [ACBVR] RenderW/RenderH (written by the launcher
// from the headset's recommendation), else a near-square default.
// Implements the bvr::aa::window interface the kept Asylum code calls (panel, bridge observe_source, observe_crop).
#include "acb_window.h"
#include "game/ac4/window.h"
#include "core/ui/overlay.h"
#include "core/util/log.h"
#include "core/vr/openxr_runtime.h"
#include <imgui.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwchar>
#include <cstring>
#include <MinHook.h>
#include <unknwn.h>
#include <dxgi.h>

namespace {
unsigned renderW{}, renderH{};
HWND gameWindow{};
HWND gameWindowForFocus() { return gameWindow; }
std::atomic<unsigned> actualW{}, actualH{}, queries{};
float scale = 1;
wchar_t settings[MAX_PATH]{};
using WindowRect = BOOL(WINAPI*)(HWND, LPRECT);
WindowRect windowRectOriginal = ::GetWindowRect;
// KEEP FOCUS (JJ 2026-11-19: "is there a way to stop the game from pausing when it loses focus?"): the game polls
// GetForegroundWindow (imported) and gets activation messages. Report the game window as always active.
using Foreground = HWND(WINAPI*)();
Foreground foregroundOriginal = ::GetForegroundWindow;
WNDPROC oldProc{};
bool keepFocus = true;
HWND WINAPI foreground() { HWND f = foregroundOriginal(); return keepFocus && gameWindowForFocus() ? gameWindowForFocus() : f; }
// KEEPFIT (JJ 2026-11-20: "why is it full screen again?" / "so it will continue checking full screen perpetually?"): the game
// resizes its own window to the desktop mode when it goes for fullscreen. Every move / resize passes WM_WINDOWPOSCHANGING
// through this procedure BEFORE Windows applies it: a size other than the eye-shaped fit is replaced there (no polling).
int fitX{}, fitY{}, fitW{}, fitH{}; std::atomic<unsigned> refits{};
LRESULT CALLBACK focus_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_WINDOWPOSCHANGING && fitW && fitH && l) {
        auto* wp = reinterpret_cast<WINDOWPOS*>(l);
        if (!(wp->flags & SWP_NOSIZE) && (wp->cx != fitW || wp->cy != fitH)) {
            if (refits.fetch_add(1) < 5) BVR_LOG("[ac4 window] resize to %dx%d kept at the eye shape %dx%d", wp->cx, wp->cy, fitW, fitH);
            wp->cx = fitW; wp->cy = fitH; wp->x = fitX; wp->y = fitY; wp->flags &= ~UINT(SWP_NOMOVE);
        }
    }
    if (keepFocus) {
        // 2026-11-20 (JJ lost the PC mouse after Alt-Tab): the old version REWROTE deactivation into activation, so Windows'
        // default handling gave keyboard focus back to the game behind the other program. Now the game's own handler simply
        // never sees a deactivation; Windows handles it normally (focus really leaves).
        const bool deactivate = (m == WM_ACTIVATEAPP && !w) || (m == WM_ACTIVATE && LOWORD(w) == WA_INACTIVE) || (m == WM_NCACTIVATE && !w) || m == WM_KILLFOCUS;
        if (deactivate) return DefWindowProcW(h, m, w, l);
    }
    return CallWindowProcW(oldProc, h, m, w, l);
}
using Metrics = int(WINAPI*)(int);
Metrics metricsOriginal = ::GetSystemMetrics;

bool is_game_window(HWND h) {
    if (!h) return false;
    if (h == gameWindow) return true;
    char cls[64]{}; GetClassNameA(h, cls, 64);
    DWORD pid{}; GetWindowThreadProcessId(h, &pid);
    return pid == GetCurrentProcessId() && !strcmp(cls, "ScimitarEngineWindowClass");
}
void fit_desktop(HWND h) {
    RECT area{}; ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
    LONG style = GetWindowLongW(h, GWL_STYLE), ex = GetWindowLongW(h, GWL_EXSTYLE);
    RECT border{0, 0, 0, 0}; AdjustWindowRectEx(&border, style, FALSE, ex);
    const int bw = border.right - border.left, bh = border.bottom - border.top;
    const float k = std::min(1.f, std::min(float(area.right - area.left - bw - 32) / renderW, float(area.bottom - area.top - bh - 32) / renderH));
    fitX = area.left + 16; fitY = area.top + 16; fitW = int(renderW * k) + bw; fitH = int(renderH * k) + bh;
    SetWindowPos(h, nullptr, area.left + 16, area.top + 16, int(renderW * k) + bw, int(renderH * k) + bh, SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS); // async: the caller may be the render thread while the window thread waits on it (deadlock LIVE 2026-11-19)
}
// First sight of the game window (either size query): fit the desktop window to the eye shape, install KEEP FOCUS.
// AC4 asks GetClientRect only (P0: 0 GetWindowRect queries), so both paths bind (JJ 2026-11-20: window not at the eye aspect).
// BOOTTEXT (JJ 2026-11-21: "the game takes a long time to go into the headset. It just stays at a black screen on the desktop"):
// with the logo videos skipped, the game's ~20 s start-up load presents nothing (the videos used to cover it; P0 logs: first
// Present right after the window, now 21 s later). Until the first Present, our own thread writes a line into the black window
// (GDI on a window that is not presenting yet), which Virtual Desktop shows on its desktop view.
std::atomic<bool> presentSeen{false};
DWORD WINAPI boot_text(void* p) {
    const HWND h = static_cast<HWND>(p); unsigned tick = 0;
    while (!presentSeen.load() && IsWindow(h) && tick < 300) {
        if (HDC dc = GetDC(h)) {
            RECT r{}; GetClientRect(h, &r);
            FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            HFONT f = CreateFontW(-(r.bottom - r.top) / 18, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Georgia");
            HGDIOBJ old = SelectObject(dc, f); SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(201, 164, 71));
            wchar_t text[160]; swprintf_s(text, L"Black Flag VR\n\nThe game is loading%s", tick % 4 == 0 ? L"" : tick % 4 == 1 ? L"." : tick % 4 == 2 ? L".." : L"...");
            RECT t = r; const int th = (r.bottom - r.top) / 3; t.top = (r.bottom - r.top) / 2 - th / 2; t.bottom = t.top + th;
            FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH))); DrawTextW(dc, text, -1, &t, DT_CENTER | DT_WORDBREAK);
            SelectObject(dc, old); DeleteObject(f); ReleaseDC(h, dc);
        }
        Sleep(500); ++tick;
    }
    return 0;
}
void bind_game_window(HWND h) {
    if (gameWindow) return;
    // BOOTTEXT removed (JJ 2026-11-27: "remove the game is loading screen that we added earlier"); boot_text() kept unused.
    gameWindow = h; fit_desktop(h);
    if (!oldProc) oldProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(h, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&focus_proc)));
    BVR_LOG("[ac4 window] game window %p: engine sees %ux%u, desktop window fitted to the eye shape", h, renderW, renderH);
}
BOOL WINAPI window_rect(HWND h, LPRECT r) {
    const BOOL ok = windowRectOriginal(h, r);
    if (ok && r && renderW && is_game_window(h)) {
        bind_game_window(h);
        r->right = r->left + LONG(renderW); r->bottom = r->top + LONG(renderH); ++queries;
    }
    return ok;
}
// AC4 also imports GetClientRect: the engine sees the eye size as the client of its window too.
using ClientRect = BOOL(WINAPI*)(HWND, LPRECT);
ClientRect clientRectOriginal = ::GetClientRect; std::atomic<unsigned> clientQueries{};
BOOL WINAPI client_rect(HWND h, LPRECT r) {
    const BOOL ok = clientRectOriginal(h, r);
    if (ok && r && renderW && is_game_window(h)) { bind_game_window(h); r->left = r->top = 0; r->right = LONG(renderW); r->bottom = LONG(renderH); ++clientQueries; }
    return ok;
}
// The engine may clamp its window to the screen: report a screen large enough for any eye size.
int WINAPI metrics(int n) {
    switch (n) { case SM_CXSCREEN: case SM_CYSCREEN: case SM_CXFULLSCREEN: case SM_CYFULLSCREEN: case SM_CXMAXTRACK: case SM_CYMAXTRACK: return 8192; default: return metricsOriginal(n); }
}
void* patch(const char* fn, void* replacement) {
    auto* b = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr)); auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(b);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(b + dos->e_lfanew); const auto dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return nullptr;
    for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(b + dir.VirtualAddress); d->Name; ++d) {
        if (_stricmp(reinterpret_cast<char*>(b + d->Name), "user32.dll") || !d->OriginalFirstThunk) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA32*>(b + d->OriginalFirstThunk); auto* slots = reinterpret_cast<IMAGE_THUNK_DATA32*>(b + d->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL32(names->u1.Ordinal)) continue;
            auto* name = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(b + names->u1.AddressOfData); if (strcmp(reinterpret_cast<char*>(name->Name), fn)) continue;
            DWORD old{}; if (!VirtualProtect(&slots->u1.Function, 4, PAGE_READWRITE, &old)) return nullptr;
            auto* previous = reinterpret_cast<void*>(slots->u1.Function); InterlockedExchange(reinterpret_cast<LONG*>(&slots->u1.Function), LONG(replacement));
            DWORD ignored{}; VirtualProtect(&slots->u1.Function, 4, old, &ignored); return previous;
        }
    }
    return nullptr;
}
// MOUSE FREE ON ALT-TAB (JJ 2026-11-20: "I lost PC mouse access when ALT-TABing out"). KEEP FOCUS makes the game believe it is
// always active, so its DirectInput mouse stayed captured (exclusive) after Alt-Tab. Force every DirectInput device to shared
// background mode and give the game NO mouse/keyboard input while none of our windows is really in front: the game keeps
// running, the desktop mouse is free, and desktop typing / mouse moves do not reach Ezio.
using DI8Create = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, void**, IUnknown*);
using CreateDev = HRESULT(WINAPI*)(void*, REFGUID, void**, IUnknown*);
using CoopLevel = HRESULT(WINAPI*)(void*, HWND, DWORD);
using DevState = HRESULT(WINAPI*)(void*, DWORD, void*);
using DevData = HRESULT(WINAPI*)(void*, DWORD, void*, DWORD*, DWORD);
DI8Create diCreateO{}; CreateDev createDevO{}; CoopLevel coopO{}; DevState stateO{}; DevData dataO{};
std::atomic<unsigned> inputBlocked{};
bool really_foreground() { DWORD pid{}; GetWindowThreadProcessId(foregroundOriginal(), &pid); return pid == GetCurrentProcessId(); }
HRESULT WINAPI coop_h(void* d, HWND w, DWORD flags) {
    const DWORD shared = (flags & ~DWORD(0x1 | 0x4)) | 0x2 | 0x8; // EXCLUSIVE/FOREGROUND -> NONEXCLUSIVE|BACKGROUND
    BVR_LOG("[ac4 input] DirectInput cooperative level 0x%lx -> 0x%lx (mouse stays free on Alt-Tab)", flags, shared);
    return coopO(d, w, shared);
}
HRESULT WINAPI state_h(void* d, DWORD n, void* out) {
    const HRESULT h = stateO(d, n, out);
    if (keepFocus && out && !really_foreground()) { memset(out, 0, n); ++inputBlocked; return S_OK; }
    return h;
}
HRESULT WINAPI data_h(void* d, DWORD size, void* out, DWORD* count, DWORD flags) {
    const HRESULT h = dataO(d, size, out, count, flags);
    if (keepFocus && count && !really_foreground()) { *count = 0; ++inputBlocked; return S_OK; }
    return h;
}
HRESULT WINAPI create_dev_h(void* di, REFGUID g, void** out, IUnknown* outer) {
    const HRESULT h = createDevO(di, g, out, outer);
    static bool hooked = false;
    if (SUCCEEDED(h) && out && *out && !hooked) {
        hooked = true; void** v = *reinterpret_cast<void***>(*out);
        bool ok = MH_CreateHook(v[13], reinterpret_cast<void*>(&coop_h), reinterpret_cast<void**>(&coopO)) == MH_OK &&
                  MH_CreateHook(v[9], reinterpret_cast<void*>(&state_h), reinterpret_cast<void**>(&stateO)) == MH_OK &&
                  MH_CreateHook(v[10], reinterpret_cast<void*>(&data_h), reinterpret_cast<void**>(&dataO)) == MH_OK;
        if (ok) { MH_QueueEnableHook(v[13]); MH_QueueEnableHook(v[9]); MH_QueueEnableHook(v[10]); ok = MH_ApplyQueued() == MH_OK; }
        BVR_LOG("[ac4 input] DirectInput device hooks %s", ok ? "active" : "FAILED");
    }
    return h;
}
HRESULT WINAPI di_create_h(HINSTANCE i, DWORD ver, REFIID r, void** out, IUnknown* outer) {
    const HRESULT h = diCreateO(i, ver, r, out, outer);
    static bool hooked = false;
    if (SUCCEEDED(h) && out && *out && !hooked) {
        hooked = true; void** v = *reinterpret_cast<void***>(*out);
        if (MH_CreateHook(v[3], reinterpret_cast<void*>(&create_dev_h), reinterpret_cast<void**>(&createDevO)) == MH_OK) { MH_QueueEnableHook(v[3]); MH_ApplyQueued(); }
    }
    return h;
}
bool install_input() {
    HMODULE m = LoadLibraryW(L"dinput8.dll"); void* f = m ? reinterpret_cast<void*>(GetProcAddress(m, "DirectInput8Create")) : nullptr;
    if (!f || MH_CreateHook(f, reinterpret_cast<void*>(&di_create_h), reinterpret_cast<void**>(&diCreateO)) != MH_OK) return false;
    MH_QueueEnableHook(f); return MH_ApplyQueued() == MH_OK;
}
// AC4 WINDOWED (2026-11-20): Black Flag creates its swapchain through a DXGI 1.1 factory and can go fullscreen (no windowed key
// in Assassin4.ini). VR needs a window whose client the engine renders at the eye size: force Windowed=TRUE at creation and
// refuse SetFullscreenState(TRUE) / ResizeTarget on the game window (ACU RESIZEGUARD deadlock lesson).
using CreateFactory1 = HRESULT(WINAPI*)(REFIID, void**);
using CreateSwapChain = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using SetFullscreen = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL, IDXGIOutput*);
using ResizeTarget = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, const DXGI_MODE_DESC*);
CreateFactory1 factory1O{}; CreateSwapChain createSwapO{}; SetFullscreen fullscreenO{}; ResizeTarget resizeTargetO{};
std::atomic<unsigned> fullscreenRefused{}, resizeRefused{};
HRESULT STDMETHODCALLTYPE fullscreen_h(IDXGISwapChain* sc, BOOL on, IDXGIOutput* out) {
    if (on) { if (fullscreenRefused.fetch_add(1) < 3) BVR_LOG("[ac4 window] SetFullscreenState(TRUE) refused: VR runs windowed"); return S_OK; }
    return fullscreenO(sc, on, out);
}
HRESULT STDMETHODCALLTYPE resize_target_h(IDXGISwapChain* sc, const DXGI_MODE_DESC* d) {
    DXGI_SWAP_CHAIN_DESC sd{}; if (SUCCEEDED(sc->GetDesc(&sd)) && is_game_window(sd.OutputWindow)) { if (resizeRefused.fetch_add(1) < 3) BVR_LOG("[ac4 window] ResizeTarget %ux%u refused", d ? d->Width : 0, d ? d->Height : 0); return S_OK; }
    return resizeTargetO(sc, d);
}
HRESULT STDMETHODCALLTYPE create_swap_h(IUnknown* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** out) {
    if (d && is_game_window(d->OutputWindow)) {
        BVR_LOG("[ac4 window] game swapchain %ux%u windowed %d -> windowed, %ux%u", d->BufferDesc.Width, d->BufferDesc.Height, d->Windowed, renderW, renderH);
        d->Windowed = TRUE; if (renderW && renderH) { d->BufferDesc.Width = renderW; d->BufferDesc.Height = renderH; }
        d->Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    }
    const HRESULT h = createSwapO(f, dev, d, out);
    static bool hooked = false;
    if (SUCCEEDED(h) && out && *out && !hooked) {
        hooked = true; void** v = *reinterpret_cast<void***>(*out);
        if (MH_CreateHook(v[10], reinterpret_cast<void*>(&fullscreen_h), reinterpret_cast<void**>(&fullscreenO)) == MH_OK) MH_QueueEnableHook(v[10]);
        if (MH_CreateHook(v[14], reinterpret_cast<void*>(&resize_target_h), reinterpret_cast<void**>(&resizeTargetO)) == MH_OK) MH_QueueEnableHook(v[14]);
        MH_ApplyQueued();
    }
    return h;
}
HRESULT WINAPI factory1_h(REFIID r, void** out) {
    const HRESULT h = factory1O(r, out);
    static bool hooked = false;
    if (SUCCEEDED(h) && out && *out && !hooked) {
        hooked = true; void** v = *reinterpret_cast<void***>(*out);
        if (MH_CreateHook(v[10], reinterpret_cast<void*>(&create_swap_h), reinterpret_cast<void**>(&createSwapO)) == MH_OK) { MH_QueueEnableHook(v[10]); MH_ApplyQueued(); }
        BVR_LOG("[ac4 window] DXGI factory CreateSwapChain hooked");
    }
    return h;
}
bool install_windowed() {
    HMODULE m = LoadLibraryW(L"dxgi.dll"); void* f = m ? reinterpret_cast<void*>(GetProcAddress(m, "CreateDXGIFactory1")) : nullptr;
    if (!f || MH_CreateHook(f, reinterpret_cast<void*>(&factory1_h), reinterpret_cast<void**>(&factory1O)) != MH_OK) return false;
    MH_QueueEnableHook(f); return MH_ApplyQueued() == MH_OK;
}
void launch_ini(wchar_t* out) { GetModuleFileNameW(nullptr, out, MAX_PATH); if (auto* s = wcsrchr(out, L'\\')) s[1] = 0; wcscat_s(out, MAX_PATH, L"ac4vr\\launch.ini"); }
} // namespace

namespace bvr::acb {
bool render_size(unsigned& w, unsigned& h) { w = renderW; h = renderH; return renderW && renderH; }
unsigned outW{}, outH{};
bool output_size(unsigned& w, unsigned& h) { w = outW; h = outH; return outW && outH; }
bool set_render_size(unsigned w, unsigned h) {
    w &= ~1u; h &= ~1u; if (w < 512 || h < 512 || w > 8192 || h > 8192) return false;
    if (w == renderW && h == renderH) return true;
    BVR_LOG("[ac4 window] game picture %ux%u -> %ux%u (live; headset images stay %ux%u)", renderW, renderH, w, h, outW, outH);
    // AC4: the engine's device-reset path is not mapped yet (ACB used its device +0x6EC); new size applies next launch.
    (void)w; (void)h; BVR_LOG("[ac4 window] live resize not available yet - applies at the next launch");
    return false;
}
}

namespace bvr::aa::window {
bool install() {
    swprintf_s(settings, L"%s\\ac4vr.ini", log::data_dir());
    wchar_t value[32]{};
    GetPrivateProfileStringW(L"AC4VR", L"ResolutionScale", L"1.0", value, 32, settings);
    const float saved = float(wcstod(value, nullptr)); scale = std::isfinite(saved) ? std::clamp(saved, .6f, 1.8f) : 1;
    wchar_t ini[MAX_PATH]; launch_ini(ini);
    renderW = GetPrivateProfileIntW(L"AC4VR", L"RenderW", 0, ini); renderH = GetPrivateProfileIntW(L"AC4VR", L"RenderH", 0, ini);
    if (renderW < 512 || renderH < 512 || renderW > 8192 || renderH > 8192) { renderW = 1632; renderH = 1760; } // Quest-3-like default, ~0.93:1
    renderW &= ~1u; renderH &= ~1u;
    // DLSS: the launcher writes the headset size as OutputW/OutputH and the (smaller) DLSS input as RenderW/RenderH.
    { const unsigned ow = GetPrivateProfileIntW(L"AC4VR", L"OutputW", 0, ini), oh = GetPrivateProfileIntW(L"AC4VR", L"OutputH", 0, ini);
      // The headset images are fixed for the session (a new swapchain mid-session crashed VD: memory vd-crash-new-swapchain-
      // midsession); without OutputW they are the launch render size, so later live size changes are scaled into them.
      bvr::acb::outW = (ow >= 512 && oh >= 512 && ow <= 8192 && oh <= 8192) ? ow : renderW; bvr::acb::outH = (ow >= 512 && oh >= 512 && ow <= 8192 && oh <= 8192) ? oh : renderH;
      vr::set_output_size(bvr::acb::outW, bvr::acb::outH); BVR_LOG("[ac4 window] headset images %ux%u (game picture %ux%u)", bvr::acb::outW, bvr::acb::outH, renderW, renderH); }
    bool ok = true;
    if (auto* p = patch("GetWindowRect", reinterpret_cast<void*>(&window_rect))) windowRectOriginal = reinterpret_cast<WindowRect>(p); else ok = false;
    if (auto* p = patch("GetClientRect", reinterpret_cast<void*>(&client_rect))) clientRectOriginal = reinterpret_cast<ClientRect>(p); else ok = false;
    if (auto* p = patch("GetSystemMetrics", reinterpret_cast<void*>(&metrics))) metricsOriginal = reinterpret_cast<Metrics>(p); else ok = false;
    keepFocus = GetPrivateProfileIntW(L"AC4VR", L"KeepFocus", 1, settings) != 0;
    if (auto* p = patch("GetForegroundWindow", reinterpret_cast<void*>(&foreground))) foregroundOriginal = reinterpret_cast<Foreground>(p); else ok = false;
    // DirectInput left alone (2026-11-20): the game already asks for shared foreground-only devices (0x16); forcing background
    // mode with its NOWINKEY flag broke the keyboard. install_input() kept for reference, not called.
    (void)&install_input;
    if (!install_windowed()) { BVR_LOG("[ac4 window] DXGI windowed hook FAILED"); ok = false; }
    BVR_LOG("[ac4 window] engine render size %ux%u (launch.ini %ls); imports %s", renderW, renderH, ini, ok ? "patched" : "INCOMPLETE");
    return ok;
}
void bind(HWND h) { if (h && !gameWindow) { gameWindow = h; fit_desktop(h); } }
bool save_scale(float v) {
    if (!std::isfinite(v)) return false; scale = std::clamp(v, .6f, 1.8f);
    wchar_t text[32]; swprintf_s(text, L"%.2f", scale); return WritePrivateProfileStringW(L"AC4VR", L"ResolutionScale", text, settings) != FALSE;
}
void draw_ui() {
    uint32_t w{}, h{}; vr::recommended_eye_size(&w, &h);
    ImGui::Text("Game picture %ux%u per eye / headset %ux%u", actualW.load(), actualH.load(), w, h);
    float v = scale; if (overlay::SliderStep("Resolution scale", &v, .6f, 1.8f)) save_scale(v);
    ImGui::TextWrapped("1.00x = the headset's own recommendation. Higher is sharper and slower. Applies next launch.");
}
void status() {
    RECT real{}; if (gameWindow) ::GetClientRect(gameWindow, &real);
    BVR_LOG("[ac4 window] input frames blocked while in background %u; engine %ux%u, actual game source %ux%u, desktop client %ldx%ld, engine size queries %u / client %u, fullscreen refused %u", inputBlocked.load(), renderW, renderH, actualW.load(), actualH.load(), real.right - real.left, real.bottom - real.top, queries.load(), clientQueries.load(), fullscreenRefused.load());
}
void observe_source(unsigned w, unsigned h) {
    actualW = w; actualH = h; presentSeen = true;
}
void observe_crop(float v) {
    static float last{};
    if (std::isfinite(v) && v >= .4f && v <= 1.f && fabs(v - last) > .005f && settings[0]) {
        last = v; wchar_t text[24]; swprintf_s(text, L"%.6f", v); WritePrivateProfileStringW(L"AC4VR", L"LensCrop", text, settings);
    }
}
bool fixture() { return true; }
}

