#pragma once
// CTXTWIN (AC4VR 2026-11-27, fake headset with OFXR Bridge loaded: all 18 inspector hooks "installed" but 0 draws seen, HUD sheet 0x0,
// markers painted flat into the eyes). D3D11 rewrites the immediate context's function table in place (it lives inside the context
// object) when its state changes. Seen: multithread protection switched on (OFXR Bridge ~4 s in: DrawIndexed 593DCAA0 -> 593DB0C0 =
// "enter the device lock, INLINED DrawIndexed, leave" - never reaches our hook), and without OFXR a third, unprotected table ~50 s into
// play (593DC4C0: a wrapper that forwards to the plain function).
// Dead ends: v1 toggled protection to read the tables -> a third table live, stereo 0 pairs/s + crash. v3 hooked each new function with
// the same detour and pointed the detour's original at it -> the forwarding wrapper re-entered our plain hook = endless recursion, game
// gone silently (re/ac4vr_ctxtwin3_recursion_death.log).
// v2/v4 (this): every Present compare each hooked slot's live entry with the functions already hooked; a new one is hooked with a thunk
// that runs our normal detour, whose original is the FIRST function's trampoline (past our jmp, so never re-entered). While protection
// is on the thunk holds the device lock (ID3D11Multithread::Enter = the same critical section the protected variant takes).
#include <d3d11_4.h>
#include <MinHook.h>
#include <cstdio>
#include "core/util/log.h"

namespace bvr::gfx::ctxtwin {
struct Reg { int slot = 0; const char* name = ""; void* thunk = nullptr; void* known[8]{}; int n = 0; };
struct State { Reg regs[32]; int nRegs = 0; ID3D11Multithread* mt = nullptr; unsigned switches = 0; void** vt = nullptr; bool mtTried = false; };
inline State& state() { static State s; return s; }

template <auto D> struct Thunk;
template <typename R, typename... A, R(STDMETHODCALLTYPE* D)(A...)> struct Thunk<D> {
    static R STDMETHODCALLTYPE call(A... a) {
        ID3D11Multithread* m = state().mt; if (m && !m->GetMultithreadProtected()) m = nullptr;
        struct Lock { ID3D11Multithread* m; explicit Lock(ID3D11Multithread* p) : m(p) { if (m) m->Enter(); } ~Lock() { if (m) m->Leave(); } } lock(m);
        return D(a...);
    }
};
// The immediate context the hooks were made on (its function table lives inside it, so the table address is fixed).
inline void set_table(void** vt) { state().vt = vt; }
// Register a slot right after its first (normal) hook on `hooked`; later functions of the slot get Thunk<D>.
template <auto D> inline void track(int slot, void* hooked, const char* name) {
    State& s = state();
    for (int i = 0; i < s.nRegs; ++i) if (s.regs[i].slot == slot) return;
    if (s.nRegs >= 32) return;
    Reg& r = s.regs[s.nRegs++]; r.slot = slot; r.name = name; r.thunk = reinterpret_cast<void*>(&Thunk<D>::call); r.known[0] = hooked; r.n = 1;
}
// Called from Present AND from inside the OMSetRenderTargets detour (many times a frame, on the thread using the context): AKN showed
// swaps lasting ONE frame (TW1), which a once-per-Present check can miss. Cheap: one compare per registered slot, only for the
// immediate context the hooks were made on.
inline void poll(ID3D11DeviceContext* ctx) {
    State& s = state();
    if (!ctx || !s.nRegs) return;
    void** vt = *reinterpret_cast<void***>(ctx);
    if (s.vt && vt != s.vt) return;   // another context (deferred, a runtime's own device)
    int nNew = 0; char line[480]; int ln = 0;
    for (int i = 0; i < s.nRegs; ++i) {
        Reg& r = s.regs[i]; void* live = vt[r.slot];
        bool seen = false; for (int k = 0; k < r.n; ++k) seen |= r.known[k] == live;
        if (seen || r.n >= 8) continue;
        r.known[r.n++] = live;
        if (!s.mt && !s.mtTried) {   // the device lock: ID3D11Multithread from the context, else the device; log why if neither
            s.mtTried = true;
            const HRESULT h1 = ctx->QueryInterface(__uuidof(ID3D11Multithread), reinterpret_cast<void**>(&s.mt)); if (FAILED(h1)) s.mt = nullptr;
            HRESULT h2 = S_FALSE;
            if (!s.mt) { ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (dev) { h2 = dev->QueryInterface(__uuidof(ID3D11Multithread), reinterpret_cast<void**>(&s.mt)); if (FAILED(h2)) s.mt = nullptr; dev->Release(); } }
            BVR_LOG("[gfx] CTXTWIN device lock: %s (context QI %08lX, device QI %08lX)", s.mt ? "found" : "NOT available - thunks run without it", (unsigned long)h1, (unsigned long)h2);
        }
        MH_STATUS st = MH_CreateHook(live, r.thunk, nullptr);
        if (st == MH_OK) st = MH_QueueEnableHook(live);   // HOOKBATCH: one MH_ApplyQueued below (each enable freezes every thread)
        if (st != MH_OK) { BVR_LOG("[gfx] CTXTWIN slot %d %s: the context now calls %p - NOT hooked: %s", r.slot, r.name, live, MH_StatusToString(st)); continue; }
        ++nNew; if (ln < 440) ln += snprintf(line + ln, sizeof line - ln, " %d@%p", r.slot, live);
    }
    if (!nNew) return;
    const MH_STATUS ap = MH_ApplyQueued();
    s.switches += nNew;
    BVR_LOG("[gfx] CTXTWIN d3d11 switched %d hooked context slots (protection %d) - %s:%s", nNew, s.mt ? int(s.mt->GetMultithreadProtected()) : -1,
            ap == MH_OK ? "hooked with the thunk" : MH_StatusToString(ap), line);
}
}  // namespace bvr::gfx::ctxtwin
