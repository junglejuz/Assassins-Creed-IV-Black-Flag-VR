#include "d3d11_hook.h"

#include "core/framework/command.h"
#include "core/gfx/frame_inspector.h"
#include "core/gfx/ctx_twin.h"
#include "core/gfx/gfx_hud.h"
#include "core/gfx/hud_capture.h"
#include "core/ui/overlay.h"
#include "core/util/crash.h"
#include "core/util/diag.h"
#include "core/util/log.h"
#include "core/vr/openxr_runtime.h"
#include "game/ac4/scene.h"

#include <windows.h>
#include <cstdio>
#include <d3d11.h>
#include <dxgi.h>
#include <MinHook.h>

#include <atomic>

namespace bvr::d3d11_hook {
namespace {

using PresentFn = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);
using ResizeBuffersFn = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

PresentFn g_origPresent = nullptr;
ResizeBuffersFn g_origResizeBuffers = nullptr;
std::atomic<bool> g_loggedFirstPresent{false};
std::atomic<uint64_t> g_presentCount{0};
std::atomic<uint32_t> g_lastPresentTid{0};
std::atomic<PreResizeHook> g_preResize{nullptr};    // WINLIVE
std::atomic<PostResizeHook> g_postResize{nullptr};

void LogSwapchainInfo(IDXGISwapChain* swapchain) {
    DXGI_SWAP_CHAIN_DESC desc{};
    swapchain->GetDesc(&desc);
    BVR_LOG("first Present: backbuffer %ux%u format %u, windowed=%d, hwnd=%p",
            desc.BufferDesc.Width, desc.BufferDesc.Height,
            desc.BufferDesc.Format, desc.Windowed, desc.OutputWindow);

    ID3D11Device* device = nullptr;
    if (SUCCEEDED(swapchain->GetDevice(IID_PPV_ARGS(&device)))) {
        BVR_LOG("device feature level: 0x%X", device->GetFeatureLevel());

        IDXGIDevice* dxgiDevice = nullptr;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) {
            IDXGIAdapter* adapter = nullptr;
            if (SUCCEEDED(dxgiDevice->GetAdapter(&adapter))) {
                DXGI_ADAPTER_DESC adapterDesc{};
                adapter->GetDesc(&adapterDesc);
                BVR_LOG("adapter: %ls (%zu MB dedicated)",
                        adapterDesc.Description,
                        adapterDesc.DedicatedVideoMemory / (1024 * 1024));
                adapter->Release();
            }
            dxgiDevice->Release();
        }
        device->Release();
    }
}

// HOOKWATCH (2026-11-27, AC4VR: with OFXR Bridge loaded all 18 inspector hooks report installed but see 0 draws): every ~5 s log the
// live immediate context's vtable, the module each draw entry points into, and the first byte there (E9 = our MinHook jmp).
static void hook_watch(IDXGISwapChain* sc, uint64_t presents) {
    static void** firstVt = nullptr; static void* firstFn[3]{};
    if ((presents % 300) != 1) return;
    ID3D11Device* dev = nullptr; if (FAILED(sc->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return;
    ID3D11DeviceContext* ctx = nullptr; dev->GetImmediateContext(&ctx);
    if (ctx) {
        void** vt = *reinterpret_cast<void***>(ctx); const int idx[3] = {12, 13, 33};   // DrawIndexed, Draw, OMSetRenderTargets
        char line[700]; int n = snprintf(line, sizeof line, "[gfx] HOOKWATCH dev %p ctx %p vtable %p%s |", (void*)dev, (void*)ctx, (void*)vt, firstVt && vt != firstVt ? " (CHANGED)" : "");
        for (int k = 0; k < 3; ++k) { void* f = vt[idx[k]]; HMODULE m = nullptr; char name[MAX_PATH] = "?";
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)f, &m)) { GetModuleFileNameA(m, name, MAX_PATH); }
            const char* base = strrchr(name, 0x5C); base = base ? base + 1 : name;
            unsigned char b0 = 0; __try { b0 = *(unsigned char*)f; } __except (EXCEPTION_EXECUTE_HANDLER) {}
            if (!firstVt) firstFn[k] = f;
            n += snprintf(line + n, sizeof line - n, " [%d] %p %s byte %02X%s", idx[k], f, base, b0, f != firstFn[k] ? " (CHANGED)" : "");
            if (n >= (int)sizeof line) break; }
        static char lastLine[700] = "";
        const char* body = strchr(line, '|');   // log only the first line and changes (the device / context part never changes)
        if (!firstVt || (body && strcmp(body, lastLine))) { BVR_LOG("%s", line); if (body) strncpy_s(lastLine, body, _TRUNCATE); }
        if (!firstVt) firstVt = vt;
        ctx->Release();
    }
    dev->Release();
}
thread_local void (*t_midStep)() = nullptr;
HRESULT process_frame(IDXGISwapChain* swapchain, UINT syncInterval, UINT flags, bool desktopPresent) {
    const auto forward=[&] {return desktopPresent && g_origPresent ? g_origPresent(swapchain,syncInterval,flags):S_FALSE;};
    // Runtime devices inside VD use these hooks too. Only the game-owned window is ours.
    DXGI_SWAP_CHAIN_DESC owner{};
    DWORD ownerPid=0;
    if(FAILED(swapchain->GetDesc(&owner)) || !owner.OutputWindow)
        return forward();
    GetWindowThreadProcessId(owner.OutputWindow,&ownerPid);
    if(ownerPid!=GetCurrentProcessId() || owner.BufferDesc.Width<=2 || owner.BufferDesc.Height<=2)
        return forward();
    static HWND gameWindow=nullptr;
    if(!gameWindow) gameWindow=owner.OutputWindow;
    if(owner.OutputWindow!=gameWindow) return forward();
    bvr::aa::scene::on_present(swapchain);
    const uint64_t presents = g_presentCount.fetch_add(1, std::memory_order_relaxed);
    hook_watch(swapchain, presents);
    {   // CTXTWIN: hook any function d3d11 switched a hooked context slot to (cheap compare per slot)
        ID3D11Device* d = nullptr; if (SUCCEEDED(swapchain->GetDevice(IID_PPV_ARGS(&d))) && d) { ID3D11DeviceContext* c = nullptr; d->GetImmediateContext(&c); if (c) { bvr::gfx::ctxtwin::poll(c); c->Release(); } d->Release(); }
    }
    g_lastPresentTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
    // Cheap re-arm of our unhandled-exception filter (~every 10 s at 60 fps).
    // The game, the Steam overlay and the 2K SDK all install theirs after our
    // DLL attach, and last writer wins - session 23: a tester's crash produced
    // no dump AND no log line, the exact signature of a displaced filter.
    if ((presents % 600) == 0) crash::rearm();
    if (!g_loggedFirstPresent.exchange(true)) {
        LogSwapchainInfo(swapchain); // DR-2: confirms the D3D11 path is live
        // Frame inspector hooks onto the GAME's immediate context (fail-soft;
        // one attempt). Its vtable is the one real draws dispatch through -
        // the throwaway device's context vtable is neither shared nor
        // outlives its device (see FindVTable note).
        ID3D11Device* device = nullptr;
        if (SUCCEEDED(swapchain->GetDevice(IID_PPV_ARGS(&device))) && device) {
            ID3D11DeviceContext* context = nullptr;
            device->GetImmediateContext(&context);
            if (context) {
                if (diag::skip("inspector"))
                    BVR_LOG("BVR_SKIP: frame inspector NOT installed");
                else
                    frame_inspector::install(*reinterpret_cast<void***>(context));
                context->Release();
            }
            device->Release();
        }
    }
    // Command seam, for adapters with no engine hook to poll from (session 35).
    // No-op unless an adapter armed the Present pump, so BS1 and BS2 - which
    // poll from their own camera hooks - see one atomic load and nothing else.
    // Ahead of the frame boundary so a `dumpframe` arms for the NEXT frame
    // rather than half of this one.
    command::poll_from_present(GetTickCount64());
    // Frame boundary first: finalize any armed dump, then suppress our own
    // overlay/VR draws for the rest of the detour so they never enter a dump.
    // Session 34: stamp every segment of this detour. The BS2 stereo hang wedges
    // the present thread OUTSIDE the VR module's own spans, so the pace trace
    // could see only "-" and said nothing at all. These names are what turn a
    // silent freeze into a named one.
    vr::set_present_stage("inspector");
    frame_inspector::on_present(swapchain);
    frame_inspector::ScopedSuppress suppress;
    // Letterbox sampling BEFORE any of our additions touch the backbuffer
    // (overlay draw, mirror re-blit, window HUD composite) - the frame here
    // is pure game pixels (session 22 round 3).
    // P4 OVERLAPBEGIN: with a mid step (bridge, native9 route) the frame start runs BEFORE the picture is needed; the letterbox
    // sample (a reader) moves behind the mid step, which completes the picture hand-off.
    void (*mid)() = t_midStep; t_midStep = nullptr;
    auto letterbox = [&] {
    vr::set_present_stage("letterbox");
    {
        ID3D11Device* device = nullptr;
        if (SUCCEEDED(swapchain->GetDevice(IID_PPV_ARGS(&device))) && device) {
            ID3D11DeviceContext* context = nullptr;
            device->GetImmediateContext(&context);
            if (context) {
                if (!diag::skip("letterbox")) hud::letterbox_sample(context, swapchain);
                gfx_hud::before_eye_capture(context, swapchain); // Batman City WIPEREPLAY
                context->Release();
            }
            device->Release();
        }
    }
    };
    if (!mid) letterbox();
    vr::set_present_stage("vrBegin");
    vr::on_present_begin(swapchain); // xrWaitFrame paces the game while a session runs
    if (mid) { vr::set_present_stage("bridgeMid"); mid(); letterbox(); }
    vr::set_present_stage("overlay");
    if (!diag::skip("overlay")) overlay::on_present(swapchain);
    vr::set_present_stage("vrEnd");
    vr::on_present_end(swapchain);   // copies the finished frame (incl. overlay) to the quad
    vr::set_present_stage("hudPresent");
    // HUD capture rolls LAST: every consumer of the redirected HUD RT (eye
    // capture, window composite, quad copy - all inside on_present_end) has
    // run by now; this clears the RT and resets the interval classifier.
    {
        ID3D11Device* device = nullptr;
        if (SUCCEEDED(swapchain->GetDevice(IID_PPV_ARGS(&device))) && device) {
            ID3D11DeviceContext* context = nullptr;
            device->GetImmediateContext(&context);
            if (context) {
                hud::on_present(context, swapchain);
                gfx_hud::on_present(context, swapchain); // s52: the GFx HUD lane
                context->Release();
            }
            device->Release();
        }
    }
    vr::set_present_stage("gamePresent"); // the game's own Present - not our code
    HRESULT hr = desktopPresent ? g_origPresent(swapchain, vr::session_live() ? 0 : syncInterval, flags):S_OK;
    vr::set_present_stage(nullptr);
    return hr;
}

HRESULT WINAPI PresentDetour(IDXGISwapChain* swapchain, UINT syncInterval, UINT flags) {
    return process_frame(swapchain,syncInterval,flags,true);
}

HRESULT WINAPI ResizeBuffersDetour(IDXGISwapChain* swapchain, UINT bufferCount,
                                   UINT width, UINT height, DXGI_FORMAT format,
                                   UINT swapchainFlags) {
    {   // WINLIVE: the game side drops its back-buffer references first and may set the size
        unsigned w = width, h = height;
        if (PreResizeHook f = g_preResize.load(std::memory_order_relaxed)) f(swapchain, w, h);
        if (w != width || h != height) BVR_LOG("ResizeBuffers: size %ux%u -> %ux%u (game hook)", width, height, w, h);
        width = w; height = h;
    }
    vr::on_resize(width, height, static_cast<unsigned>(format));
    overlay::on_resize();
    hud::release_resources(); // recreated lazily at the new size
    {   // WINLIVE diagnostic: references still held on buffer 0 right before the call (DXGI refuses a resize while any exist)
        ID3D11Texture2D* bb = nullptr;
        if (SUCCEEDED(swapchain->GetBuffer(0, IID_PPV_ARGS(&bb))) && bb) {
            bb->AddRef(); const ULONG refs = bb->Release(); bb->Release();
            BVR_LOG("ResizeBuffers: buffer 0 holds %lu reference(s) besides ours (0 = free to resize)", refs > 0 ? refs - 1 : 0);
        }
    }
    HRESULT hr = g_origResizeBuffers(swapchain, bufferCount, width, height, format, swapchainFlags);
    if (PostResizeHook f = g_postResize.load(std::memory_order_relaxed)) f(swapchain, width, height, long(hr));
    BVR_LOG("ResizeBuffers: %ux%u format %u -> hr=0x%08X", width, height, format, hr);
    {
        // Batman City: who resized? (exe-relative return addresses; the game clamps its
        // windowed size in more than one place).
        void* frames[16] = {};
        const USHORT n = RtlCaptureStackBackTrace(0, 16, frames, nullptr);
        const uintptr_t exe = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        char line[512];
        int len = sprintf_s(line, "ResizeBuffers caller stack:");
        for (USHORT i = 0; i < n && len < 480; ++i) {
            const uintptr_t a = reinterpret_cast<uintptr_t>(frames[i]);
            len += sprintf_s(line + len, sizeof(line) - len, " %08X", static_cast<unsigned>(a));
        }
        (void)exe;
        BVR_LOG("%s", line);
    }
    return hr;
}

// kiero technique: make a throwaway device + swapchain purely to read the
// shared vtable, then hook its Present/ResizeBuffers slots.
// NOTE: the frame inspector does NOT take the throwaway context's vtable -
// context vtables are not shared across devices the way the swapchain's is
// (releasing the dummy freed the vtable we captured -> install-time AV at
// bioshockvr.dll+0x30BE5, and its Draw slots never matched the game's
// context, which is why dumps had SetRT events but zero draws). The game's
// REAL immediate context is grabbed at first Present instead.

bool FindVTable(void** outPresent, void** outResizeBuffers) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"BvrDummyWindow";
    RegisterClassExW(&wc);
    HWND window = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPED,
                                  0, 0, 2, 2, nullptr, nullptr, wc.hInstance, nullptr);
    if (!window) return false;

    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferCount = 1;
    desc.BufferDesc.Width = 2;
    desc.BufferDesc.Height = 2;
    desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.OutputWindow = window;
    desc.SampleDesc.Count = 1;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
    };

    IDXGISwapChain* swapchain = nullptr;
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, ARRAYSIZE(levels),
        D3D11_SDK_VERSION, &desc, &swapchain, &device, nullptr, &context);

    bool ok = false;
    if (SUCCEEDED(hr) && swapchain) {
        void** vtable = *reinterpret_cast<void***>(swapchain);
        *outPresent = vtable[8];         // IDXGISwapChain::Present
        *outResizeBuffers = vtable[13];  // IDXGISwapChain::ResizeBuffers
        ok = true;
    } else {
        BVR_LOG("dummy swapchain creation failed: hr=0x%08X", hr);
    }

    if (context) context->Release();
    if (device) device->Release();
    if (swapchain) swapchain->Release();
    DestroyWindow(window);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return ok;
}

} // namespace

bool install() {
    void* present = nullptr;
    void* resizeBuffers = nullptr;
    if (!FindVTable(&present, &resizeBuffers)) return false;

    if (MH_CreateHook(present, reinterpret_cast<void*>(&PresentDetour),
                      reinterpret_cast<void**>(&g_origPresent)) != MH_OK ||
        MH_CreateHook(resizeBuffers, reinterpret_cast<void*>(&ResizeBuffersDetour),
                      reinterpret_cast<void**>(&g_origResizeBuffers)) != MH_OK) {
        BVR_LOG("MH_CreateHook failed for swapchain hooks");
        return false;
    }
    MH_QueueEnableHook(present);
    MH_QueueEnableHook(resizeBuffers);
    if (MH_ApplyQueued() != MH_OK) {
        BVR_LOG("MH_EnableHook failed");
        return false;
    }
    BVR_LOG("D3D11 swapchain hooks installed (Present @ %p, ResizeBuffers @ %p)",
            present, resizeBuffers);
    return true;
}

uint32_t last_present_tid() {
    return g_lastPresentTid.load(std::memory_order_relaxed);
}

uint64_t present_count() {
    return g_presentCount.load(std::memory_order_relaxed);
}
void set_pre_resize_hook(PreResizeHook fn) { g_preResize.store(fn); }
void set_post_resize_hook(PostResizeHook fn) { g_postResize.store(fn); }

void process_bridge_frame(IDXGISwapChain* frame) {process_frame(frame,0,0,false);}
void process_bridge_frame_mid(IDXGISwapChain* frame, void (*mid)()) {t_midStep=mid;process_frame(frame,0,0,false);t_midStep=nullptr;}

} // namespace bvr::d3d11_hook
