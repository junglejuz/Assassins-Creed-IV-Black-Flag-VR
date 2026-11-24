// ACBVR native stereo: WORLDHOLD (route C, the engine's own pause).
// Every engine frame renders ONE eye with the full pipeline. Frame L = the world's pause counter raised (world+0x65C,
// read by the "...WorldIsPausedBranch" update nodes, condition 0x591770) and the game timer update (0xB84510) skipped;
// frame R = normal. The world shown by a frame comes from the PREVIOUS frame's update (LIVE 2026-11-19 camtrace), so L
// (whose own update is paused) and R (showing that paused update) show the same world state, and R's timer step covers
// both frames. Head pose sampled once per pair (at L).
// Per-eye camera: the render camera's transform is set at the frame's camera update 0xA7CAB0 through the engine's own
// Camera::SetTransform 0xA399A0 (game matrix G x eye pose); the game's own SetTransform calls are recorded as G. The game
// values (transform, fov) are written back after each Present so gameplay never sees the head.
// Lens: centred enclosure (default; the engine renders a symmetric frustum covering the eye, the bridge crops it into the
// real lens) or exact off-centre (camera+0xE0 replaced only while the renderer copies it, culling still from the
// enclosing fov).
// Implements bvr::aa::native (native_stereo.h) for the kept Asylum bridge, HUD, DLSS and AFW code.
#include "game/asylum/native_stereo.h"
#include "game/asylum/present_sequence.h"
#include "game/asylum/stereo_math.h"
#include "game/asylum/hud9.h"
#include "game/asylum/dlss.h"
#include "game/asylum/afw.h"
#include "game/asylum/window.h"
#include "game/acb/acb_window.h"
#include "core/vr/openxr_runtime.h"
#include "core/ui/overlay.h"
#include "core/util/log.h"
#include <windows.h>
#include <dxgi.h>
#include <MinHook.h>
#include "hw_watch.h"
#include "acb_markers.h"
#include "game/asylum/managed9.h"
#include <imgui.h>
#include <intrin.h>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>

namespace bvr::aa::native {
namespace {
using math::M;
// Held frame: OFF by default since 2026-11-19 17:41 - the zero clock step alone gives identical eye pairs (same-camera
// test L-R 0.001-0.004, same as with the branches paused), and pausing the branches during a load crashed (0x8C81D2).
// R4 2026-11-20: pausing the world's "...WorldIsPausedBranch" update branches on held frames is what keeps the near NPC
// robes (their bones go NaN when skeleton/physics systems run with a zero step: clothnan.py) - live A/B, same-camera
// L-R 0.001. Default ON, but only while ONE world has been the only world for 2 s (session 1: pausing during a load
// crashed in a world teardown at 0x8C81D2).
std::atomic<bool> pauseBranches{true};
SRWLOCK frameLock = SRWLOCK_INIT; void* frameWorlds[8]{}; unsigned frameWorldCount{}; void* stableSet[8]{}; unsigned stableCount{}; ULONGLONG stableSince{}; std::atomic<bool> branchesSafe{false};
std::atomic<unsigned> branchPauses{}, branchUnsafe{};
// MENUS 2D (JJ: menus stay 2D, as in Origins). Pause menu = the game's OWN condition says "paused" for every update branch it
// asks this frame (world pause counter, the pause-menu switch); title menu = no save load completed yet. While a menu is up:
// no holds -> eye 0 -> the bridge shows the flat picture as a screen. 3 frames of hysteresis each way.
std::atomic<unsigned> gameRunThisFrame{}, gamePausedThisFrame{};
// R11 2026-11-20: the pause menu is the Animus room, its OWN world that keeps running, so "no world runs" lasted 0.7 s and the
// menu was then drawn in stereo. Rule "any": a menu is up while ANY world's own condition says paused (the gameplay world).
// That failed too (R12): in gameplay an idle world ALWAYS reports paused. Final rule: per world. G = the worlds that RAN in the
// last gameplay frame; a menu is up while a world of G reports paused (frozen G during the menu; reset at EndLoadingEvent).
std::atomic<bool> menuAny{true}; std::atomic<unsigned> anyPausedGameplayFrames{};
SRWLOCK menuLock = SRWLOCK_INIT; void* mWorld[8]{}; bool mRan[8]{}, mPaused[8]{}; unsigned mCount{}; void* gWorlds[8]{}; unsigned gCount{};
std::atomic<bool> resetG{false};
void* pWorld[8]{}; ULONGLONG pSince[8]{}; unsigned pCount{};   // persistent: since when each world has run without a pause (0 = paused)
void menu_note(void* w, bool run) {
    AcquireSRWLockExclusive(&menuLock);
    unsigned i = 0; for (; i < mCount; ++i) if (mWorld[i] == w) break;
    if (i == mCount && mCount < 8) { mWorld[mCount] = w; mRan[mCount] = mPaused[mCount] = false; ++mCount; }
    if (i < 8) { if (run) mRan[i] = true; else mPaused[i] = true; }
    ReleaseSRWLockExclusive(&menuLock);
} std::atomic<bool> menus2d{false}, menuNow{false}, stickyG{true}; unsigned pausedFrames{}, runFrames{};
std::atomic<bool> forceLoaded{false};   // test: ignore the load gate
uintptr_t base{};
uintptr_t va(uintptr_t staticVa) { return base + staticVa - 0x400000; }
bool read(const void* p, void* out, size_t n) { __try { memcpy(out, p, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }

// ---- engine entry points (static VAs of the Steam ACBSP.exe, unpacked) ----
using Cond_t = bool(__fastcall*)(void* world);                                           // 0x591770
using Timer_t = void(__fastcall*)(void* self, void* edx);                                 // 0xB84510
using SetTransform_t = void(__fastcall*)(void* cam, void* edx, const float* m);           // 0xA399A0, ret 4
using CamUpdate_t = bool(__fastcall*)(void* self, void* edx, void* viewport, void* cam);  // 0xA7CAB0, ret 8
using SetCamera_t = void(__fastcall*)(void* self, void* edx, void* rs, void* vp, void* cam); // 0xB6E750, ret 0Ch
// Camera view rectangle 0xA389C0(out[4], const int* mode), ret 8: mode 1 = 4:3 and 2 = 16:9 crop the height (the black bars
// in a square eye, LIVE 2026-11-19: content rows 420-1338 of 1760), mode 0 = the full window. VR always wants the full eye.
using ViewRect_t = void(__fastcall*)(void* cam, void* edx, float* out, const int* mode);
ViewRect_t viewRectO{}; std::atomic<unsigned> viewRectForced{};
void __fastcall viewRect_h(void* cam, void* edx, float* out, const int* mode) {
    if (mode && (*mode == 1 || *mode == 2 || *mode == 3)) { static const int full = 0; ++viewRectForced; viewRectO(cam, edx, out, &full); return; }
    viewRectO(cam, edx, out, mode);
}
// Loading gate. Holding the world during a load crashed a worker (0x8C81D2, 3 of 5 loads, 2026-11-19): the game never
// pauses while loading. The loading-room statechart posts these events (thiscall, no arguments):
//   0x4C40A0 EnterToLoadingRoomFadeOut, 0x4C54A0 EnterInLoadingRoom/WaitForLoadingRoom  -> loading
//   0x4C4160 EnterFromLoadingRoomFadeOut (leaving starts), 0x4C56F0 EnterFromLoadingRoomFadeIn -> loaded (+1.5 s grace)
//   0x558EA0 EnterWorldLoaded (logged)
using StateEvent_t = void(__fastcall*)(void* self, void* edx);
StateEvent_t toLoadO{}, inLoadO{}, leaveLoadO{}, fromLoadO{}, worldLoadedO{};
std::atomic<bool> loading{false}; std::atomic<ULONGLONG> loadedAt{0}; std::atomic<unsigned> loads{};
std::atomic<bool> worldLoaded{false};   // set by the world-loaded burst, cleared when a loading-room transition starts
void __fastcall toLoad_h(void* s, void* e) { worldLoaded = false; if (!loading.exchange(true)) { ++loads; BVR_LOG("[acb load] fading out to the loading room - stereo hold off"); } toLoadO(s, e); }
void __fastcall inLoad_h(void* s, void* e) { worldLoaded = false; if (!loading.exchange(true)) { ++loads; BVR_LOG("[acb load] in the loading room - stereo hold off"); } inLoadO(s, e); }
void __fastcall leaveLoad_h(void* s, void* e) { BVR_LOG("[acb load] leaving the loading room"); leaveLoadO(s, e); }
void __fastcall fromLoad_h(void* s, void* e) { loadedAt = GetTickCount64(); if (loading.exchange(false)) BVR_LOG("[acb load] loaded - stereo hold resumes"); fromLoadO(s, e); }
// 0x558EA0 runs as a BURST when a world finishes loading (LIVE: dozens of calls in the same millisecond at the end of a
// load, none per frame). Hold only in a world that has had that burst since it appeared: menus and the save-load's
// loading world stay flat (the save-load from the main menu never passed the loading-room events: crash 0x8C81D2 17:12).
std::atomic<void*> world{};
std::atomic<void*> loadedWorld{}; std::atomic<unsigned> loadedBursts{};
// Several world objects run the update condition each frame, so the "current world" pointer is not a stable key: one flag.
void __fastcall worldLoaded_h(void* s, void* e) { if (!worldLoaded.exchange(true)) { ++loadedBursts; BVR_LOG("[acb load] world loaded - stereo allowed"); } worldLoadedO(s, e); }
// The first loaded world after start is the title / main menu: menus stay a flat screen (JJ, Origins: 3D menus rejected).
// OPEN: "quit to main menu" later loads a menu world that this rule does not recognise.
// The "world loaded" burst is not reliable (no burst after a save load from the menu, 17:37), so it no longer gates stereo.
bool world_loaded_steady() { return true; }
// R6 2026-11-20: Brotherhood's loading advances per PRESENTED frame (probe 4 s unpaced; ~55 s at the headset's 90 Hz;
// 'vrpace force on' during the load -> world in < 3 s). The engine posts StartLoadingEvent / EndLoadingEvent (constructors
// 0x58CD00 / 0x58CC60, posted from 0x46DA70 / 0x5D521A): between them the game free-runs (forced detach: the pace thread
// keeps re-submitting the last picture) and no stereo hold happens.
std::atomic<bool> engineLoading{false}; std::atomic<unsigned> loadStarts{}, loadEnds{}; std::atomic<ULONGLONG> engineLoadAt{};
std::atomic<bool> freeLoads{true};
using Ctor_t = void*(__fastcall*)(void*, void*); Ctor_t startEvO{}, endEvO{};
void* __fastcall startEv_h(void* c, void* e) {
    ++loadStarts; engineLoadAt = GetTickCount64();
    if (!engineLoading.exchange(true)) { BVR_LOG("[acb load] engine StartLoadingEvent - game free-runs until EndLoadingEvent"); if (freeLoads) vr::set_force_detach(true); }
    return startEvO(c, e);
}
void* __fastcall endEv_h(void* c, void* e) {
    ++loadEnds;
    if (engineLoading.exchange(false)) { BVR_LOG("[acb load] engine EndLoadingEvent after %.1f s - paced again", (GetTickCount64() - engineLoadAt.load()) / 1000.0); vr::set_force_detach(false); loadedAt = GetTickCount64(); resetG = true; }
    return endEvO(c, e);
}
bool load_quiet() { return !loading && !engineLoading && GetTickCount64() - loadedAt.load() > 1500; }
// Final-render job 0xB49080 (thiscall, no arguments): composite + post chain into the final target. When it returns the
// scene picture is complete; the UI library then draws into the same target -> the HUD lane (hud9::acb_boundary).
using FinalJob_t = void(__fastcall*)(void* self, void* edx);
FinalJob_t finalJobO{};
void __fastcall finalJob_h(void* self, void* edx) { finalJobO(self, edx); hud9::acb_boundary(); }
Cond_t condO{}; Timer_t timerO{}; SetTransform_t setTransformO{}; CamUpdate_t camUpdateO{}; SetCamera_t setCameraO{};

// ---- settings / state ----
std::atomic<bool> ready{false}, wantNative{true}, failed{false}, recentre{true}, centredLens{true};
std::atomic<float> worldScale{1.f};
std::atomic<float> fovScale{1.f};      // test: scale of the enclosing fov tangent given to the engine (1 = the headset lens)
std::atomic<bool> keepPitch{true};    // eye follows the game camera pitch; LevelHorizon=1 keeps it level (JJ: an option, not the default)
std::atomic<bool> cullPose{true};      // the game's culling camera gets the head pose + both-eye fov
std::atomic<bool> zeroStep{true};
// R1 2026-11-20: a ZERO step breaks the cloth solver (near NPC robes vanish, live A/B: zerostep on/off). The held frame gets
// a tiny step instead: cloth stays valid, motion between the eyes ~1/100 of a frame. aa acb heldstep <seconds> (0 = zero).
std::atomic<float> heldStep{0.f}; // ms (setter input). R4: zero + paused branches is the fix; a tiny step did not help
      // held frame: game clock step 0    // test: eye basis keeps the game camera pitch (default: level, the head supplies pitch)
std::atomic<const char*> failureReason{"No validation failure"};
wchar_t settingsPath[MAX_PATH]{};

// Game camera record (render thread).
// The game's own camera matrices, by camera object (identity only: a load can free a camera, so we only ever WRITE to
// the camera used in the current frame, between its camera update and its Present).
struct GameCam { void* cam{}; alignas(16) float m[16]{}; float fov{}; };
SRWLOCK camLock = SRWLOCK_INIT;   // gameCams: written on the render thread, read by the HUD layer job (worker)   // engine copies matrices with movaps: 16-byte alignment
GameCam gameCams[4]{}; unsigned gameCamNext{};
void* usedCam{};                    // camera given an eye this frame (written back after the Present)
void* lastRenderCam{};              // identity of the camera the renderer used last frame (never dereferenced across frames)
void* cullCam{};                    // camera given the culling pose this frame (written back after the Present)
std::atomic<unsigned> cullApplied{};
alignas(16) float gameMatrix[16]{}; bool haveGame{};
float gameFov{}; bool fovOverridden{};
thread_local bool ours{};           // our own SetTransform call

// World hold.
std::atomic<unsigned> condThisFrame{};
std::atomic<bool> holdFrame{}; std::atomic<bool> holdAllowed{};
bool hold_allowed() { return holdAllowed.load(); }      // this frame is L: the world update branches report "paused", the timer is skipped
bool frameIsLeft{};                 // the frame being rendered now is L
bool lastFrameLeft{};               // the previous frame was rendered as L (so this one is its R)
std::atomic<unsigned> timerSkips{}, holds{};

// Pair state.
vr::StereoPose pose{}; bool poseValid{}; uint32_t generation{};
SRWLOCK poseLock = SRWLOCK_INIT;   // pose is written on the render thread, read by worker jobs (entity culling frustum)
float yawRef{}, posRef[3]{};
int eyeNow{};                       // -1 L, +1 R, 0 flat - set at the frame's camera update
Camera current{}, renderedCamera{};
PresentSequence presentSequence;
std::atomic<int> renderEye{};
std::atomic<unsigned> completed{}, frames{}, stereoFrames{}, flatFrames{};
std::atomic<ULONGLONG> lastPresent{};
unsigned slot{};
alignas(16) M exactRH{}; bool patchProjection{}; M lastLh{}; bool haveLastLh{}; std::atomic<bool> lensPre{true}; std::atomic<bool> sameEye{false}; std::atomic<bool> lensHold{true}; void* lensHeldCam{}; alignas(16) float lensHeldSaved[16]{};

bool render_dims(unsigned& w, unsigned& h) { return bvr::acb::render_size(w, h); }
bool render_aspect(float& a) { unsigned w{}, h{}; if (!render_dims(w, h) || !h) return false; a = float(w) / float(h); return true; }
void stop(const char* why) { failureReason = why; if (!failed.exchange(true)) BVR_LOG("[acb native] disabled: %s; restart required", why); }

// ---- pose maths ----
void relative(vr::HeadPose& p) {
    float ay = std::sin(-yawRef * .5f), aw = std::cos(-yawRef * .5f), x = p.qx, y = p.qy, z = p.qz, w = p.qw;
    p.qw = aw * w - ay * y; p.qx = aw * x + ay * z; p.qy = aw * y + ay * w; p.qz = aw * z - ay * x;
    float c = std::cos(-yawRef), s = std::sin(-yawRef), dx = p.px - posRef[0], dz = p.pz - posRef[2];
    p.px = c * dx + s * dz; p.py -= posRef[1]; p.pz = -s * dx + c * dz;
}
struct V3 { float x, y, z; };
V3 add(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 mul(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 norm(V3 a) { const float l = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); return l > 1e-6f ? mul(a, 1 / l) : V3{0, 1, 0}; }
// Game camera (rows right/forward/up/position, Z up, metres) + XR eye pose -> eye camera rows, same layout.
// XR local (+X right, +Y up, -Z forward) maps onto the LEVEL game camera (heading only; the head supplies pitch/roll).
void eye_matrix(const float g[16], const vr::HeadPose& e, float units, float out[16]) {
    V3 f{g[4], g[5], 0}; if (std::fabs(f.x) + std::fabs(f.y) < 1e-4f) f = {g[8], g[9], 0};
    f = norm(f); V3 u{0, 0, 1}; V3 r = cross(f, u);
    if (keepPitch) { f = norm(V3{g[4], g[5], g[6]}); u = norm(V3{g[8], g[9], g[10]}); r = cross(f, u); }
    auto map = [&](float x, float y, float z) { return add(add(mul(r, x), mul(u, y)), mul(f, -z)); };
    const float x = e.qx, y = e.qy, z = e.qz, w = e.qw;
    const V3 ex = map(1 - 2 * (y * y + z * z), 2 * (x * y + z * w), 2 * (x * z - y * w));
    const V3 ey = map(2 * (x * y - z * w), 1 - 2 * (x * x + z * z), 2 * (y * z + x * w));
    const V3 ez = map(2 * (x * z + y * w), 2 * (y * z - x * w), 1 - 2 * (x * x + y * y));
    const V3 fwd = mul(ez, -1);
    const V3 pos = add(V3{g[12], g[13], g[14]}, mul(map(e.px, e.py, e.pz), units));
    const float rows[16] = {ex.x, ex.y, ex.z, 0, fwd.x, fwd.y, fwd.z, 0, ey.x, ey.y, ey.z, 0, pos.x, pos.y, pos.z, 1};
    memcpy(out, rows, sizeof rows);
}
// Left-handed row-vector view (x right, y up, z forward) of an eye camera, the bridge/DLSS convention.
M view_lh(const float c[16]) {
    const V3 r{c[0], c[1], c[2]}, f{c[4], c[5], c[6]}, u{c[8], c[9], c[10]}, p{c[12], c[13], c[14]};
    auto dot = [](V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
    M v{}; const V3 axes[3] = {r, u, f};
    for (int j = 0; j < 3; ++j) { v.v[0][j] = (&axes[j].x)[0]; v.v[1][j] = (&axes[j].x)[1]; v.v[2][j] = (&axes[j].x)[2]; v.v[3][j] = -dot(p, axes[j]); }
    v.v[3][3] = 1; return v;
}

// ---- hooks ----
// No write to the world: a load can destroy it between frames (LIVE 2026-11-19: decrementing the counter of a freed
// menu world corrupted the heap). The update branches ask this condition; answer "paused" on the held frame.
// A world object never seen before = a load has started (the save-load from the main menu creates new worlds and never
// passes the loading-room events): stereo off until that load's "world loaded" burst.
void* seenWorlds[32]{}; unsigned seenCount{}; std::atomic<bool> newWorld{false};
SRWLOCK seenLock = SRWLOCK_INIT;   // cond_h runs on many worker threads at once
void note_world(void* w) {
    AcquireSRWLockShared(&seenLock);
    bool known = false; for (unsigned i = 0; i < seenCount && i < 32; ++i) if (seenWorlds[i] == w) { known = true; break; }
    ReleaseSRWLockShared(&seenLock);
    if (known) return;
    AcquireSRWLockExclusive(&seenLock);
    for (unsigned i = 0; i < seenCount && i < 32; ++i) if (seenWorlds[i] == w) { ReleaseSRWLockExclusive(&seenLock); return; }
    seenWorlds[seenCount++ % 32] = w; newWorld = true;
    ReleaseSRWLockExclusive(&seenLock);
}
// R21 BRANCHRUN (JJ 2026-11-20: T-poses at the right edge of the right eye; HELDRUN on = gone): the held (right) frame pauses all
// nine update branches, so characters only the right eye sees get no pose. The branch asking is known: its job calls this
// condition through the thunk 0x591BE0(delegate*, world) with `jmp`, so the delegate is our first stack slot; the branch job is
// delegate - 0xA0 and its name pointer sits at job + 0x8C (set by 0xBB97B0 in the graph builder 0x58F6D0). Chosen branches run
// on held frames: `aa acb branchrun <names>` (cull skel action world preai ai afterphys afterskel after | none).
const unsigned branchName[9] = {0x238e810, 0x238e7d8, 0x238e794, 0x238e754, 0x238e71c, 0x238e6ec, 0x238e6bc, 0x238e680, 0x238e644};
const char* const branchShort[9] = {"action", "skel", "world", "cull", "preai", "ai", "afterphys", "afterskel", "after"};
std::atomic<unsigned> branchRunMask{0}; std::atomic<unsigned> branchCalls[10]{}, branchRuns[10]{};
int branch_of(void* delegate) {
    const char* name = nullptr; if (!delegate || !read(static_cast<char*>(delegate) - 0xA0 + 0x8C, &name, 4)) return 9;
    for (int i = 0; i < 9; ++i) if (uintptr_t(name) == va(branchName[i])) return i;
    return 9;
}
bool __fastcall cond_h(void* w) {
    const int branch = branch_of(reinterpret_cast<void**>(_AddressOfReturnAddress())[1]); ++branchCalls[branch];
    note_world(w); world = w; ++condThisFrame;
    { bool have = false; AcquireSRWLockShared(&frameLock); for (unsigned i = 0; i < frameWorldCount; ++i) if (frameWorlds[i] == w) { have = true; break; } ReleaseSRWLockShared(&frameLock);
      if (!have) { AcquireSRWLockExclusive(&frameLock); bool again = false; for (unsigned i = 0; i < frameWorldCount; ++i) if (frameWorlds[i] == w) again = true;
                   if (!again && frameWorldCount < 8) frameWorlds[frameWorldCount++] = w; ReleaseSRWLockExclusive(&frameLock); } }
    const bool run = condO(w);
    if (run) ++gameRunThisFrame; else ++gamePausedThisFrame;
    menu_note(w, run);
    if (holdFrame && pauseBranches && run) { if (branch < 9 && (branchRunMask.load() >> branch & 1)) { ++branchRuns[branch]; return run; } if (branchesSafe) { ++branchPauses; return false; } ++branchUnsafe; }
    return run;
}
// Once per frame (timer hook): a world is "stable" when it alone ran the update for 2 s.
void judge_world_stability() {
    void* set[8]{}; unsigned n = 0; AcquireSRWLockExclusive(&frameLock); n = frameWorldCount; memcpy(set, frameWorlds, sizeof(set)); frameWorldCount = 0; ReleaseSRWLockExclusive(&frameLock);
    if (!n) return; // no update this frame: keep the last verdict
    std::sort(set, set + n); const ULONGLONG now = GetTickCount64();
    if (n != stableCount || memcmp(set, stableSet, n * sizeof(void*))) {
        if (branchesSafe) BVR_LOG("[acb hold] world set changed (%u worlds, first %p): branch pause off for 2 s", n, set[0]);
        memcpy(stableSet, set, sizeof(set)); stableCount = n; stableSince = now; branchesSafe = false; return;
    }
    if (!branchesSafe && now - stableSince > 2000) { branchesSafe = true; BVR_LOG("[acb hold] %u worlds stable: held frames pause the update branches", n); }
}
// Held frame: skip the timer update (its QPC baseline stays, so the next frame's step covers both frames) AND give the game
// clock [0x29B0668] a ZERO step through its own setter 0xB92310 (thiscall, float, ret 4). Skipping alone left the previous
// step in the clock, so systems outside the paused branches (cloth, some animation) moved on the held frame: JJ 2026-11-19
// "main character bobbing up and down and everyone else's clothes jittering between 2 positions".
using SetDelta_t = void(__fastcall*)(void* clock, void* edx, float dt);
bool hold_allowed();
bool lastUpdateHeld{};
std::atomic<bool> load3d{true}; bool loadLeftLast{}; std::atomic<unsigned> load3dFrames{};
void __fastcall timer_h(void* self, void* edx) {
    // The hold is decided HERE, at the start of each update (render thread, once per frame), not at the previous Present:
    // the job system can start the next update before that Present returns, so a flag set there sometimes missed its
    // update (same-camera test 2026-11-19: 1 pair in 5 with moving cloth). This frame renders the LEFT eye.
    judge_world_stability();
    holdFrame = !lastUpdateHeld && hold_allowed(); lastUpdateHeld = holdFrame; frameIsLeft = holdFrame;
    // LOAD3D (JJ 2026-11-20, an option for LOADS ONLY): between StartLoadingEvent and EndLoadingEvent nothing is held (holding
    // during loads crashed) and the game free-runs; frames simply alternate left / right, the runtime pairs them (vr::set_load_stereo).
    if (!holdFrame) {
        // ...and through the ~1.5-2 s after EndLoadingEvent until the hold is allowed again (JJ: "at the very end it flipped back
        // into a 2D window just before the game entered" = the load_quiet / world-stable wait, log 01:10:38.84-40.34).
        // ...but never once the hold is allowed: both labelled L in a row = every pair dropped + flat screen flashing (JJ: "a square
        // duplicate (2D) overlaid for a couple of seconds", log 01:17:52-55 pair fault 1 (eye -1) every pair).
        const bool afterLoad = loadEnds.load() > 0 && GetTickCount64() - loadedAt.load() < 5000 && !hold_allowed();
        const bool l3 = load3d.load() && (engineLoading.load() || afterLoad) && ready && wantNative && !failed;
        frameIsLeft = l3 && !loadLeftLast; loadLeftLast = frameIsLeft; if (l3 && frameIsLeft) ++load3dFrames;
    }
    if (holdFrame) {
        ++timerSkips;
        void* clock = nullptr; read(reinterpret_cast<void*>(va(0x29B0668)), &clock, 4);
        if (clock && zeroStep) reinterpret_cast<SetDelta_t>(va(0xB92310))(clock, nullptr, heldStep.load());
        return;
    }
    timerO(self, edx);
}
// R3 (2026-11-20) HELDSKIP: skip a chosen engine function on HELD frames only (thiscall, N dword stack args). Test tool to
// find the system the zero clock step breaks (robes): clock time readers found by the hw watch (aa acb watchclock 8 c).
// aa acb heldskip <static va hex> <stack bytes 0..16>  (4 slots), aa acb heldskip off
std::atomic<unsigned> heldSkips[4]{}; void* skipTarget[4]{}; void* skipOrig[4]{}; int skipCount{};
template<int S> struct Skip {
    static void __fastcall a0(void* c, void* e) { if (holdFrame) { ++heldSkips[S]; return; } reinterpret_cast<void(__fastcall*)(void*, void*)>(skipOrig[S])(c, e); }
    static void __fastcall a1(void* c, void* e, int x) { if (holdFrame) { ++heldSkips[S]; return; } reinterpret_cast<void(__fastcall*)(void*, void*, int)>(skipOrig[S])(c, e, x); }
    static void __fastcall a2(void* c, void* e, int x, int y) { if (holdFrame) { ++heldSkips[S]; return; } reinterpret_cast<void(__fastcall*)(void*, void*, int, int)>(skipOrig[S])(c, e, x, y); }
    static void __fastcall a3(void* c, void* e, int x, int y, int z) { if (holdFrame) { ++heldSkips[S]; return; } reinterpret_cast<void(__fastcall*)(void*, void*, int, int, int)>(skipOrig[S])(c, e, x, y, z); }
    static void __fastcall a4(void* c, void* e, int x, int y, int z, int w) { if (holdFrame) { ++heldSkips[S]; return; } reinterpret_cast<void(__fastcall*)(void*, void*, int, int, int, int)>(skipOrig[S])(c, e, x, y, z, w); }
    static void* pick(int n) { void* t[] = {(void*)&a0, (void*)&a1, (void*)&a2, (void*)&a3, (void*)&a4}; return t[n]; }
};
void* skip_detour(int slot, int args) {
    switch (slot) { case 0: return Skip<0>::pick(args); case 1: return Skip<1>::pick(args); case 2: return Skip<2>::pick(args); default: return Skip<3>::pick(args); }
}
bool heldskip_command(const char* a) {
    if (!_stricmp(a, "off")) { for (int i = 0; i < skipCount; ++i) { MH_DisableHook(skipTarget[i]); MH_RemoveHook(skipTarget[i]); } skipCount = 0; BVR_LOG("[acb heldskip] all off"); return true; }
    unsigned addr = 0, bytes = 0; if (sscanf_s(a, "%x %u", &addr, &bytes) < 1 || bytes > 16 || bytes % 4 || skipCount >= 4) return false;
    const int slot = skipCount; void* target = reinterpret_cast<void*>(va(addr));
    if (MH_CreateHook(target, skip_detour(slot, int(bytes / 4)), &skipOrig[slot]) != MH_OK || MH_EnableHook(target) != MH_OK) { BVR_LOG("[acb heldskip] %X hook FAILED", addr); return true; }
    skipTarget[slot] = target; heldSkips[slot] = 0; ++skipCount; BVR_LOG("[acb heldskip] slot %d: %X (%u stack bytes) skipped on held frames", slot, addr, bytes); return true;
}

// R13 MARKERS probe: 0xA177B0 (thiscall, no args) = the HUD's 3D layer: camera manager's camera [0x29A028C] -> projection
// from its fov +0x40 (0xA3C0B0) x view from its matrix (0xA3CD60) -> this+0x60 (4x4). Markers are projected through it.
using UiCam_t = void(__fastcall*)(void* self, void* edx);
UiCam_t uiCamO{}; std::atomic<void*> uiLayer{}; std::atomic<unsigned> uiCalls{}, uiHeld{}; std::atomic<DWORD> uiThread{};
void __fastcall uiCam_h(void* self, void* edx) {
    uiCamO(self, edx);
    bvr::acb::markers::set_begin();
    const unsigned n = ++uiCalls; if (holdFrame) ++uiHeld; uiLayer = self; uiThread = GetCurrentThreadId();
    if (n <= 3 || n % 3000 == 0) { float m[16]{}; read(static_cast<char*>(self) + 0x60, m, 64);
        BVR_LOG("[acb ui3d] #%u layer %p tid %lu held %u eye %d | VP %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f",
            n, self, GetCurrentThreadId(), unsigned(holdFrame.load()), eyeNow, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]); }
}
// HEAD-FREE HUD REFERENCE (guide §4): inside 0xA177B0 the view (0xA3CD60(out, cam), cdecl, reads cam+0x00..0x3F, returns at
// 0xA17993) and the projection (0xA3C0B0(out, aspect, near, fov, far, rect, flag), cdecl, returns at 0xA17986) are built from
// the camera as it is at that moment - an eye / head pose and the eye fov during our frames. Give them the game's own camera.
std::atomic<bool> uiRefGame{true}; std::atomic<unsigned> uiViewSubs{}, uiProjSubs{}, uiMisses{};
using View_t = void*(__cdecl*)(float* out, const void* cam); View_t viewO{};
using Proj_t = void*(__cdecl*)(float* out, float aspect, float nearZ, float fov, float farZ, void* rect, int flag); Proj_t projO{};
bool game_cam(const void* cam, float m[16], float* fov) {
    bool ok = false; AcquireSRWLockShared(&camLock);
    for (auto& g : gameCams) if (g.cam && (!cam || g.cam == cam)) { if (cam || g.cam == lastRenderCam) { memcpy(m, g.m, 64); if (fov) *fov = g.fov; ok = true; break; } }
    ReleaseSRWLockShared(&camLock); return ok;
}
void* __cdecl view_h(float* out, const void* cam) {
    if (uiRefGame && !menuNow && uintptr_t(_ReturnAddress()) == va(0xA17993)) {   // menus keep the game's own UI camera (pause hologram)
        alignas(16) float g[16]; if (game_cam(cam, g, nullptr)) { ++uiViewSubs; return viewO(out, g); } ++uiMisses;
    }
    return viewO(out, cam);
}
// R14 2026-11-20 (JJ: markers "disappear at certain camera angles"): the game lays markers out only inside ITS frustum (a 16:9
// stage, game fov) and hides / pins the rest, but the eye sees far more. The layer gets a fov whose 16:9 stage encloses both eyes;
// acb_markers shrinks the card by tan(game/2) / tan(layer/2) so the marker keeps the size the game gives it.
std::atomic<bool> uiWide{true};
float ui_fov(float gameF) {
    if (!uiWide) return gameF;
    float ang[2][4]; AcquireSRWLockShared(&poseLock); memcpy(ang, pose.angles, sizeof ang); ReleaseSRWLockShared(&poseLock);
    float h = 0, v = 0; for (int e = 0; e < 2; ++e) { const float* a = ang[e]; h = std::fmax(h, std::fmax(-std::tan(a[0]), std::tan(a[1]))); v = std::fmax(v, std::fmax(std::tan(a[2]), -std::tan(a[3]))); }
    if (h <= 0 || v <= 0) return gameF;
    return std::fmax(gameF, 2 * std::atan(std::fmax(v, h * 9.f / 16.f) * 1.1f));
}
// R17 LENSBUILD (split persists at some head positions with every SetCamera patched and +0xE0 held): some render step builds its
// own projection from the camera's fov (+0x40 = our centred enclosure) through this builder. During an eye frame with the exact
// lens, give such a projection the eye's exact x / y scale and off-centre terms (its own near / far kept). Callers logged.
struct ProjCaller { uintptr_t ret; unsigned calls, patched; }; ProjCaller projCallers[16]{}; SRWLOCK projCallerLock = SRWLOCK_INIT;
std::atomic<bool> lensBuild{true}; float enclosureFov{}; bool inCamUpdate{};
bool inEntityFrustum{}; std::atomic<unsigned> entityFrustumProj{};   // R17: projections built inside the entity-visibility frustum (0xA39620)

void note_proj_caller(uintptr_t ret, bool patched) {
    AcquireSRWLockExclusive(&projCallerLock); int i = 0; for (; i < 16 && projCallers[i].ret && projCallers[i].ret != ret; ++i) {}
    if (i < 16) { const bool fresh = !projCallers[i].ret; projCallers[i].ret = ret; ++projCallers[i].calls; if (patched) ++projCallers[i].patched;
        if (fresh) BVR_LOG("[acb lens] projection builder called from %X (eye %d, patched %u)", unsigned(ret), eyeNow, unsigned(patched)); }
    ReleaseSRWLockExclusive(&projCallerLock);
}
void* __cdecl proj_h(float* out, float aspect, float nearZ, float fov, float farZ, void* rect, int flag) {
    const uintptr_t ret = uintptr_t(_ReturnAddress());
    if (uiRefGame && !menuNow && ret == va(0xA17986)) {
        alignas(16) float g[16]; float gf = 0; if (game_cam(nullptr, g, &gf) && gf > .1f && gf < 3.f) { ++uiProjSubs; fov = ui_fov(gf); }
        return projO(out, aspect, nearZ, fov, farZ, rect, flag);
    }
    void* r = projO(out, aspect, nearZ, fov, farZ, rect, flag);
    if (inEntityFrustum) ++entityFrustumProj;
    const bool patch = lensBuild.load() && !inCamUpdate && !inEntityFrustum && eyeNow != 0 && patchProjection && !centredLens && out && std::fabs(fov - enclosureFov) < 1e-4f;
    if (patch) { out[0] = exactRH.v[0][0]; out[5] = exactRH.v[1][1]; out[8] = exactRH.v[2][0]; out[9] = exactRH.v[2][1]; }
    if (eyeNow != 0 && !inCamUpdate) note_proj_caller(ret - base + 0x400000, patch);
    return r;
}
// R17 LENSPLANES (JJ: T-poses at the right edge of the RIGHT eye after LENSBUILD): 0xA39800(this = camera) rebuilds projection
// +0xE0, view-projection and the frustum planes from the fov. Outside camUpdate in an exact-lens eye frame it is the render path's
// rebuild; its planes also drive what gets animated on the update (left) frame, and the left eye's exact lens stops at 35 deg on
// the right. Run it twice: unpatched (the wide enclosure) to keep the culling data [+0x160, +0x1E0), then patched (exact lens for
// drawing), and put the wide culling data back.
using CamRebuild_t = void(__fastcall*)(void* cam, void* edx); CamRebuild_t camRebuildO{}; std::atomic<bool> lensPlanes{true}, lensPlanesVp{false};
std::atomic<unsigned> planeRuns{}; std::atomic<unsigned> planeDiffMask{};
void __fastcall camRebuild_h(void* cam, void* edx) {
    if (!lensPlanes.load() || inCamUpdate || inEntityFrustum || !lensBuild.load() || eyeNow == 0 || !patchProjection || centredLens || !cam) { camRebuildO(cam, edx); return; }
    const bool was = lensBuild.exchange(false); camRebuildO(cam, edx); lensBuild = was;
    alignas(16) unsigned char wide[0x200]; memcpy(wide, cam, sizeof wide);
    camRebuildO(cam, edx);
    unsigned mask = 0; for (int blk = 0; blk < 32; ++blk) if (memcmp(wide + blk * 16, static_cast<char*>(cam) + blk * 16, 16)) mask |= 1u << blk;
    planeDiffMask |= mask;
    memcpy(static_cast<char*>(cam) + 0x160, wide + 0x160, 0x80);
    // R21 LENSPLANES VP: the planes alone did not stop the right-edge T-poses; the other differing block is the matrix at +0xA0
    // (projection-derived, built with +0xE0). Keep it wide too: if the draw culling reads it, the update (left) frame then draws
    // - and poses - the band only the right eye sees. If the GPU reads it, the split comes back (judge: far points apart).
    const bool vp = lensPlanesVp.load(); if (vp) memcpy(static_cast<char*>(cam) + 0xA0, wide + 0xA0, 0x40);
    const unsigned n = ++planeRuns; if (n <= 3) BVR_LOG("[acb lens] LENSPLANES #%u: blocks differing wide vs exact (16-byte, from +0): %08X; culling +0x160..+0x1E0%s kept wide", n, mask, vp ? " and +0xA0..+0xDF" : "");
}
// HUD 3D layer render 0xA17A10 (thiscall, 1 stack arg, ret 4; called from 0xA17FCD): every draw inside it is a world-marker piece.
using LayerRender_t = void(__fastcall*)(void* self, void* edx, void* a); LayerRender_t layerRenderO{};
void __fastcall layerRender_h(void* self, void* edx, void* a) { bvr::acb::markers::layer_enter(); layerRenderO(self, edx, a); bvr::acb::markers::layer_leave(); }
// Project 0x47F0F0(VP*, world*, out*) cdecl -> bool: with the HUD layer's matrix it is a world marker's projection.
using Project_t = unsigned char(__cdecl*)(const float* vp, const float* world, float* out); Project_t projectO{};
unsigned char __cdecl project_h(const float* vp, const float* world, float* out) {
    const unsigned char r = projectO(vp, world, out);
    void* l = uiLayer.load();
    if (l && vp == reinterpret_cast<const float*>(static_cast<char*>(l) + 0x60)) {
        float m[16], w[3]; if (read(vp, m, 64) && read(world, w, 12)) {
            float c[4]; for (int j = 0; j < 4; ++j) c[j] = w[0] * m[j] + w[1] * m[4 + j] + w[2] * m[8 + j] + m[12 + j];
            bvr::acb::markers::anchor(w, c);
        }
    }
    return r;
}

bool stereo_active();
void lens_remember(const void* cam, const M& exact, int eye);
void __fastcall setTransform_h(void* cam, void* edx, const float* m) {
    if (!ours && cam && m) {
        AcquireSRWLockExclusive(&camLock);
        GameCam* slotFor = nullptr; for (auto& g : gameCams) if (g.cam == cam) slotFor = &g;
        if (!slotFor) { slotFor = &gameCams[gameCamNext++ % 4]; slotFor->cam = cam; }
        memcpy(slotFor->m, m, 64); slotFor->fov = *reinterpret_cast<const float*>(static_cast<const char*>(cam) + 0x40);   // the camera system wrote it just before (0x5B20C8)
        ReleaseSRWLockExclusive(&camLock);
        // CULLING (JJ 2026-11-19: "the centre third of the fov rendered, left and right culled"): the engine culls in its
        // update, right after this call, with THIS camera and fov - before our per-eye camera at the frame start. The held
        // (second) frame reuses that result, so give it the HEAD pose with a fov enclosing both eyes.
        if (cullPose && cam == lastRenderCam && stereo_active()) {
            alignas(16) float head[16]; eye_matrix(m, pose.head, worldScale.load(), head);
            float h = 0, v = 0; for (int e = 0; e < 2; ++e) { const float* a = pose.angles[e];
                h = std::fmax(h, std::fmax(-std::tan(a[0]), std::tan(a[1]))); v = std::fmax(v, std::fmax(std::tan(a[2]), -std::tan(a[3]))); }
            float aspect = 1; render_aspect(aspect);
            const float tanV = std::fmax(v, h / aspect) * 1.1f * fovScale.load();   // 10 %: eye offsets and the head moving within a pair
            float* fov = reinterpret_cast<float*>(static_cast<char*>(cam) + 0x40);
            if (!fovOverridden) { gameFov = *fov; fovOverridden = true; }
            *fov = 2 * std::atan(tanV); cullCam = cam; ++cullApplied;
            setTransformO(cam, edx, head); return;
        }
    }
    setTransformO(cam, edx, m);
}
void apply_transform(void* cam, const float* m) { ours = true; setTransformO(cam, nullptr, m); ours = false; }
// T-POSES (JJ 2026-11-20: "characters losing their animations when not in the middle third of the FOV ... snapping back to
// t-poses"): between our frames the game's own camera (game fov ~46 deg vertical at the eye aspect = ~43 deg wide) was put
// back, and the game's animation visibility apparently tests against it. EDGEWIDE: after restoring, leave the camera at the
// HEAD pose with the fov enclosing both eyes (the same setup the culling gets). `aa acb edgewide on|off`.
std::atomic<bool> edgeWide{true}; std::atomic<unsigned> edgeWides{};
float wide_fov() {
    float h = 0, v = 0; for (int e = 0; e < 2; ++e) { const float* a = pose.angles[e];
        h = std::fmax(h, std::fmax(-std::tan(a[0]), std::tan(a[1]))); v = std::fmax(v, std::fmax(std::tan(a[2]), -std::tan(a[3]))); }
    float aspect = 1; render_aspect(aspect);
    return 2 * std::atan(std::fmax(v, h / aspect) * 1.1f * fovScale.load());
}

bool stereo_active() { return ready && wantNative && !failed && poseValid; }

// CULLFRUST (2026-11-20, T-POSES): the world's entity-visibility frustum (world+0x770, read by
// Graphic::UpdateEntitiesCullingFlags 0x4A5DC0, which decides who gets animated) is NOT taken from the render camera.
// PrepareCulling 0x46F100 first copies the camera's planes, then REBUILDS them from the camera SYSTEM's own state
// (0x5B1F10 -> 0x5B0F40 position/target/fov -> 0x5AF480 matrix -> Camera::BuildFrustum 0xA39620(out, matrix, fov), ret 0xC,
// call returns at 0x46F333). So widening the render camera (fovscale, cull, EDGEWIDE) never reached it (R10). Here that one
// call gets the HEAD pose and the fov enclosing both eyes; Prepare's own position (+0x730) and fov (+0x754, LOD) stay the game's.
using Frustum_t = void*(__fastcall*)(void* cam, void* edx, void* out, const float* m, float fov);
Frustum_t frustumO{}; std::atomic<bool> animCull{true}; std::atomic<float> animFovScale{1.f}; std::atomic<unsigned> animCulls{}, animCullOther{};
void* __fastcall frustum_h(void* cam, void* edx, void* out, const float* m, float fov) {
    struct Flag { Flag() { inEntityFrustum = true; } ~Flag() { inEntityFrustum = false; } } flag;   // LENSBUILD must not narrow it (T-poses)
    const uintptr_t ret = uintptr_t(_ReturnAddress());
    if (ret != va(0x46F333)) { return frustumO(cam, edx, out, m, fov); }
    if (!animCull || !stereo_active() || menuNow || !m) { ++animCullOther; return frustumO(cam, edx, out, m, fov); }
    AcquireSRWLockShared(&poseLock); const vr::HeadPose head = pose.head; float ang[2][4]; memcpy(ang, pose.angles, sizeof ang); ReleaseSRWLockShared(&poseLock);
    float h = 0, v = 0; for (int e = 0; e < 2; ++e) { const float* a = ang[e];
        h = std::fmax(h, std::fmax(-std::tan(a[0]), std::tan(a[1]))); v = std::fmax(v, std::fmax(std::tan(a[2]), -std::tan(a[3]))); }
    float aspect = 1; render_aspect(aspect);
    const float wide = 2 * std::atan(std::fmax(v, h / aspect) * 1.1f * animFovScale.load());
    alignas(16) float hm[16]; eye_matrix(m, head, worldScale.load(), hm);
    const unsigned n = ++animCulls;
    if (n <= 3 || n % 2000 == 0) BVR_LOG("[acb animcull] #%u entity frustum: game fov %.3f -> %.3f, game fwd %.2f %.2f %.2f -> head fwd %.2f %.2f %.2f, pos %.1f %.1f %.1f",
        n, fov, std::fmax(fov, wide), m[4], m[5], m[6], hm[4], hm[5], hm[6], m[12], m[13], m[14]);
    return frustumO(cam, edx, out, hm, std::fmax(fov, wide));
}

// R22 LODFIX (JJ 2026-11-20: characters low-poly "unless my camera is almost right on top of them"; flat = full detail): the render
// view's detail factor is built at 0xA84408 from the camera's fov: [view+0x2B0] = tan(fov/2) * 2.4142 (K = 1/tan 22.5 deg), and
// during our eye frames that fov is the eye enclosure (~2x the game's tangent) -> detail drops ~2x too early. hw watch on camera
// +0x40 (R22 #6) named the reader. Mid-function seam: fld [edi+0x40] / fmul [0.5] replaced by the game's fov when edi = our camera.
// `aa acb lodfix on|off`, `aa acb lod <scale>` (detail distance: 1 = flat game, 2 = twice as far).
volatile int lodFixActive{}; void* volatile lodCam{}; volatile float lodFovValue{}; const double kHalf = .5; void* lodResume{}; void* lodTramp{};
std::atomic<bool> lodFix{true}; std::atomic<float> lodScale{1.5f}; std::atomic<unsigned> lodSubs{};
__declspec(naked) void lodfix_stub() {
    __asm {
        cmp dword ptr [lodFixActive], 0
        je passthru
        cmp edi, dword ptr [lodCam]
        jne passthru
        lock inc dword ptr [lodSubs]
        fld dword ptr [lodFovValue]
        fmul qword ptr [kHalf]
        jmp dword ptr [lodResume]
    passthru:
        jmp dword ptr [lodTramp]
    }
}
void lod_update(void* cam) {
    float g = 0; alignas(16) float gm[16]; if (!game_cam(cam, gm, &g) || !(g > .1f && g < 3.f)) g = gameFov;
    const float sc = std::clamp(lodScale.load(), .25f, 4.f);
    if (g > .1f && g < 3.f) { lodFovValue = 2 * std::atan(std::tan(g * .5f) / sc); lodCam = cam; lodFixActive = lodFix.load() ? 1 : 0; }
    else lodFixActive = 0;
}
// R28 SHADOWFIT (JJ 2026-11-20: far sun shadows switch sharp / soft as the head turns, "as if you were getting closer or further
// away"; RAYFIX did not change it). The material shaders pick the first cascade whose box holds the point (c64 / c65 ranges, c78..c85
// scales / offsets: no view depth involved), and the boxes are fitted every frame by 0xA3DF50(sun, camera, out, view+0x2F0) from the
// camera's rows +0x00..+0x3F, fov +0x40 and aspect +0x98 = our EYE camera -> the head turn and the eye offset move the boxes (each eye
// its own). On eye frames the fit gets a copy of the camera with the GAME camera's rows (head-free, as the flat game) and a fov
// enclosing both eyes x coverage: identical boxes in both eyes, fixed while the head turns. `aa acb shadowfit on|off`,
// `aa acb shadowcover <x>` (panel LOOK "Sun shadow coverage").
using Fit_t = void(__cdecl*)(void* sun, float* cam, void* out3, void* out4); Fit_t fitO{};
std::atomic<bool> shadowFit{true}; std::atomic<float> shadowCover{1.f}; std::atomic<unsigned> shadowFits{}, fitCalls{}, fitOtherCaller{}, fitNoEye{}, fitNoGame{}; std::atomic<bool> fitRetLogged{false};
void __cdecl fit_h(void* sun, float* cam, void* out3, void* out4) {
    ++fitCalls; const uintptr_t ret = uintptr_t(_ReturnAddress());
    if (ret != va(0xA8427B)) { ++fitOtherCaller; if (!fitRetLogged.exchange(true)) BVR_LOG("[acb shadowfit] fit called from %X (expected A8427B)", unsigned(ret - base + 0x400000)); }
    else if (eyeNow == 0) ++fitNoEye;
    // R28d: the render-view setup runs BETWEEN our eye frames (eyeNow already 0; 2314 of 2314 calls) while the camera holds the HEAD
    // pose + wide fov (EDGEWIDE) - which is what made the boxes follow the head. No eye needed: always fit from the game camera.
    if (!shadowFit.load() || !cam || ret != va(0xA8427B) || !stereo_active() || menuNow) { fitO(sun, cam, out3, out4); return; }
    alignas(16) float gm[16]; float gf = 0; if (!game_cam(cam, gm, &gf)) { ++fitNoGame; fitO(sun, cam, out3, out4); return; }
    alignas(16) unsigned char copy[0x200]; if (!read(cam, copy, sizeof copy)) { fitO(sun, cam, out3, out4); return; }
    float ang[2][4]; AcquireSRWLockShared(&poseLock); memcpy(ang, pose.angles, sizeof ang); ReleaseSRWLockShared(&poseLock);
    float h = 0, v = 0; for (int e = 0; e < 2; ++e) { const float* a = ang[e];
        h = std::fmax(h, std::fmax(-std::tan(a[0]), std::tan(a[1]))); v = std::fmax(v, std::fmax(std::tan(a[2]), -std::tan(a[3]))); }
    float aspect = 1; memcpy(&aspect, copy + 0x98, 4); if (!(aspect > .2f && aspect < 5.f)) render_aspect(aspect);
    const float fov = 2 * std::atan(std::fmax(v, h / aspect) * std::clamp(shadowCover.load(), .5f, 3.f));
    memcpy(copy, gm, 64); memcpy(copy + 0x40, &fov, 4);
    const unsigned n = ++shadowFits;
    if (n <= 2) BVR_LOG("[acb shadowfit] eye %d: cascade fit from the game camera (fwd %.2f %.2f %.2f) fov %.3f (eye camera fov %.3f, aspect %.3f, coverage %.2f)",
        eyeNow, gm[4], gm[5], gm[6], fov, cam[16], aspect, shadowCover.load());
    fitO(sun, reinterpret_cast<float*>(copy), out3, out4);
}
void cover_set(float x) { if (!std::isfinite(x)) return; shadowCover = std::clamp(x, .5f, 3.f);
    WritePrivateProfileStringW(L"ACBVR", L"ShadowCover", std::to_wstring(shadowCover.load()).c_str(), settingsPath); }
// R28e ANIMLOD (JJ 2026-11-20: detail x2 = "hands and fingers stretched"; x1 = "low quality"): two detail factors. The render view's
// (LODFIX, view+0x2B0) picks the MESH; PrepareCulling 0x46F100 (thiscall, world) writes world+0x758 = tan(game fov / 2) * K, which
// UpdateEntitiesCullingFlags turns into each entity's size-on-screen (+0x6C = dist^2 * factor^2) = the ANIMATION / skeleton detail.
// Scaling only the first drew finger bones the game never animated. After PrepareCulling, world+0x758 /= the same detail scale.
using Prep_t = uintptr_t(__fastcall*)(void* world, void* edx); Prep_t prepO{}; std::atomic<unsigned> animLods{};
uintptr_t __fastcall prep_h(void* world, void* edx) {
    const uintptr_t r = prepO(world, edx);
    const float sc = std::clamp(lodScale.load(), .25f, 4.f);
    if (world && lodFix.load() && sc != 1.f && stereo_active()) {
        float* f = reinterpret_cast<float*>(static_cast<char*>(world) + 0x758); float v = 0;
        if (read(f, &v, 4) && v > 0 && v < 100) { *f = v / sc; if (animLods.fetch_add(1) < 2) BVR_LOG("[acb lod] ANIMLOD: world detail factor %.4f -> %.4f (x%.2f)", v, v / sc, sc); }
    }
    return r;
}
bool __fastcall camUpdate_h(void* self, void* edx, void* viewport, void* cam) {
    // First camera update of the frame on the render camera = this frame's eye.
    if (eyeNow != 0 || usedCam) return camUpdateO(self, edx, viewport, cam);   // one eye camera per frame (the first)
    lastRenderCam = cam;
    haveGame = false; for (auto& g : gameCams) if (g.cam == cam) { memcpy(gameMatrix, g.m, 64); haveGame = true; }
    if (!haveGame) return camUpdateO(self, edx, viewport, cam);
    if (frameIsLeft || !poseValid) {
        vr::StereoPose s{};
        poseValid = vr::get_stereo_pose(s);
        if (poseValid) {
            if (recentre.exchange(false)) {
                yawRef = std::atan2(2 * (s.head.qx * s.head.qz + s.head.qw * s.head.qy), 1 - 2 * (s.head.qx * s.head.qx + s.head.qy * s.head.qy));
                posRef[0] = s.head.px; posRef[1] = s.head.py; posRef[2] = s.head.pz;
            }
            relative(s.head); relative(s.eyes[0]); relative(s.eyes[1]);
            AcquireSRWLockExclusive(&poseLock); pose = s; ReleaseSRWLockExclusive(&poseLock); generation = s.generation;
        }
    }
    // Menus and loads: no eye, no head pose (a flat screen in the headset); eyes only once the world has loaded.
    if (!stereo_active() || !world_loaded_steady()) { presentSequence.begin(0, 0); hud9::begin_eye(0, 0); return camUpdateO(self, edx, viewport, cam); }
    if (!frameIsLeft && !lastFrameLeft) { presentSequence.begin(0, 0); hud9::begin_eye(0, 0); return camUpdateO(self, edx, viewport, cam); }
    eyeNow = frameIsLeft ? -1 : 1;
    managed9::set_frame_eye(eyeNow);
    const int e = frameIsLeft ? 0 : 1;
    // R27 SAMEEYE (cape not fusing while running): both eyes drawn with the LEFT eye's camera and lens, so the two pictures must be
    // identical and any left-right difference is the scene changing between the two frames (VR_ESSENTIALS 10 same-camera test).
    const int ce = sameEye.load() ? 0 : e;
    alignas(16) float eyeCam[16]; eye_matrix(gameMatrix, pose.eyes[ce], worldScale.load(), eyeCam);
    usedCam = cam; apply_transform(cam, eyeCam);
    // Enclosing symmetric fov: covers the eye lens at the engine's aspect (render size), so culling sees everything.
    const float* a = pose.angles[ce];
    const float h = std::fmax(-std::tan(a[0]), std::tan(a[1])), v = std::fmax(std::tan(a[2]), -std::tan(a[3]));
    float aspect = 1; render_aspect(aspect);
    const float tanV = std::fmax(v, h / aspect) * fovScale.load();
    float* fov = reinterpret_cast<float*>(static_cast<char*>(cam) + 0x40);
    if (!fovOverridden) { gameFov = *fov; fovOverridden = true; }
    *fov = 2 * std::atan(tanV); enclosureFov = *fov;
    lod_update(cam);
    // R17 LENSPRE (JJ: splits facing the back of the Sistine Chapel): camUpdate itself calls the renderer's SetCamera (0xA7CB6B)
    // and on some views that is the ONLY call the frame draws with. Give that call the exact lens too, built from last frame's
    // engine projection (near / far) - the lens after the call is rebuilt from this frame's.
    if (!centredLens && haveLastLh) {
        Camera pc{}; pc.projection = math::projection(lastLh, a); unsigned pw{}, ph{}; render_dims(pw, ph); float jx = 0, jy = 0;
        if (dlss::jitter(generation, pw, ph, jx, jy)) { pc.projection.v[2][0] += 2 * jx / float(pw); pc.projection.v[2][1] -= 2 * jy / float(ph); }
        M rh = pc.projection; for (int j = 0; j < 4; ++j) rh.v[2][j] = -pc.projection.v[2][j]; exactRH = rh; patchProjection = lensPre.load();
    }
    inCamUpdate = true; const bool r = camUpdateO(self, edx, viewport, cam); inCamUpdate = false;
    // What the engine actually built (+0xE0, right-handed): read back, then describe the eye for the bridge.
    float prh[16]{}; read(static_cast<char*>(cam) + 0xE0, prh, 64);
    M p{}; memcpy(&p, prh, 64);
    M lh = p; for (int j = 0; j < 4; ++j) lh.v[2][j] = -p.v[2][j];       // S * P_rh: left-handed, w = +z
    lastLh = lh; haveLastLh = true;
    Camera c{};
    c.view = view_lh(eyeCam); c.projection = math::projection(lh, a);
    c.renderTan[0] = p.v[0][0] > 0 ? 1 / p.v[0][0] : h; c.renderTan[1] = p.v[1][1] > 0 ? 1 / p.v[1][1] : v;
    memcpy(c.angles, a, sizeof c.angles); c.unitsPerMetre = worldScale.load(); c.generation = generation; c.eye = e;
    unsigned w{}, hh{}; render_dims(w, hh);
    c.width = c.inputWidth = w; c.height = c.inputHeight = hh; c.valid = true; c.centred = centredLens.load();
    // Exact lens: the renderer's copy of the projection (SetCamera) gets the real off-centre lens (right-handed form).
    // DLSS (M4, 2026-11-20): Halton jitter in the projection the renderer uses, same index for both eyes of a pair (the pair
    // shares `generation`); exact lens only (the centred enclosure is cropped afterwards, which would rescale the jitter).
    if (!c.centred) { float jx = 0, jy = 0; if (dlss::jitter(generation, w, hh, jx, jy)) { c.jitterX = jx; c.jitterY = jy; c.projection.v[2][0] += 2 * jx / float(w); c.projection.v[2][1] -= 2 * jy / float(hh); } }
    patchProjection = !c.centred;
    if (patchProjection) { M rhExact = c.projection; for (int j = 0; j < 4; ++j) rhExact.v[2][j] = -c.projection.v[2][j]; exactRH = rhExact; c.renderTan[0] = c.renderTan[1] = 0; lens_remember(cam, rhExact, e); }
    // R17 LENSHOLD (split = the SCENE drawn with the centred enclosure in both eyes at some head positions while every SetCamera was
    // patched): some render path reads camera+0xE0 directly later in the frame. Keep the exact lens in the camera for the whole eye
    // frame; frame_edge puts the engine's own back.
    if (patchProjection && lensHold.load()) { float* pe = reinterpret_cast<float*>(static_cast<char*>(cam) + 0xE0);
        if (read(pe, lensHeldSaved, 64)) { memcpy(pe, &exactRH, 64); lensHeldCam = cam; } }
    current = c;
    if (frameIsLeft) {   // world markers: this pair's eye matrices + the head-free game camera (drawn into both eye layers on L)
        M eyeVP[2]; for (int k = 0; k < 2; ++k) { alignas(16) float ec[16]; eye_matrix(gameMatrix, pose.eyes[k], worldScale.load(), ec); eyeVP[k] = math::mul(view_lh(ec), math::projection(lh, pose.angles[k])); }
        float gfov = gameFov; { alignas(16) float gm[16]; float f = 0; if (game_cam(cam, gm, &f) && f > .1f) gfov = f; }
        const float layerFov = ui_fov(gfov), sizeScale = std::tan(gfov * .5f) / std::tan(layerFov * .5f);
        M bp = lh; const float t = std::tan(layerFov * .5f); bp.v[0][0] = 1 / (aspect * t); bp.v[1][1] = 1 / t; bp.v[2][0] = bp.v[2][1] = 0;
        bvr::acb::markers::set_stage_x(aspect / (16.f / 9.f));
        const M bv = view_lh(gameMatrix); bvr::acb::markers::publish_pass(generation, bv, math::mul(bv, bp), eyeVP, sizeScale);
    }
    ++slot; presentSequence.begin(eyeNow, generation, false); afw::set_render_slot(slot); hud9::begin_eye(eyeNow, generation);
    vr::set_rendered_hfov(2 * std::atan(c.renderTan[0] > 0 ? c.renderTan[0] : h) * 57.29578f); vr::publish_gameplay_view(true);
    static unsigned logs{}; if (logs++ < 4) BVR_LOG("[acb camera] eye %d gen %u game pos %.3f %.3f %.3f eye pos %.3f %.3f %.3f engine half-tans %.4f/%.4f lens l %.3f r %.3f u %.3f d %.3f",
        e, generation, gameMatrix[12], gameMatrix[13], gameMatrix[14], eyeCam[12], eyeCam[13], eyeCam[14], c.renderTan[0], c.renderTan[1], a[0], a[1], a[2], a[3]);
    return r;
}
// R17 LENSMISS (JJ 2026-11-20: rare split frames at specific spots, exact lens only, DLSS on or off): count, per eye frame, the
// renderer's SetCamera calls that got the exact lens and those with ANOTHER camera; frame_edge logs eye frames without a patch.
unsigned lensPatchedThisFrame{}, lensOtherThisFrame{}, lensCallsThisFrame{}; void* lensOtherCam{}; std::atomic<unsigned> lensMissFrames{}, lensOtherFrames{};
struct LensCall { DWORD tid; uintptr_t ret; int eye; bool matched; }; LensCall lensCalls[4]{};
// LENSMATCH (R17): the exact lens keyed on the eye VIEW the camera holds when the renderer reads it, not on per-frame flags, so a
// renderer call that comes early / late / from another path still gets the lens of the eye whose view it draws. Ring of the last
// 4 eye views (camera+0x00 as written by camUpdate) with their exact lens; game thread writes, any thread reads.
struct LensEntry { float view[16]; M exact; bool valid; int eye; }; LensEntry lensRing[4]{}; unsigned lensRingNext{}; SRWLOCK lensLock = SRWLOCK_INIT;
void* volatile lastRs{}; std::atomic<bool> lensMatch{true}; std::atomic<unsigned> lensMatched{}, lensUnmatched{};
void lens_remember(const void* cam, const M& exact, int eye) {
    LensEntry e{}; if (!read(cam, e.view, 64)) return; e.exact = exact; e.valid = true; e.eye = eye;
    AcquireSRWLockExclusive(&lensLock); lensRing[lensRingNext++ % 4] = e; ReleaseSRWLockExclusive(&lensLock);
}
bool lens_find(const void* cam, M& exact, int* eye = nullptr) {
    float v[16]; if (!read(cam, v, 64)) return false; bool ok = false;
    AcquireSRWLockShared(&lensLock);
    for (int i = 0; i < 4 && !ok; ++i) { const auto& e = lensRing[(lensRingNext + 3 - i) % 4]; if (e.valid && !memcmp(e.view, v, 64)) { exact = e.exact; if (eye) *eye = e.eye; ok = true; } }
    ReleaseSRWLockShared(&lensLock); return ok;
}
// R27 RAYFIX (JJ 2026-11-20: far sun shadows soft in the middle, sharp at the sides, "offset from the actual geometry" at the sides,
// sliding as the head turns; feet AO earlier): every screen pass that rebuilds positions from depth gets c0 = (cam+0x168, +0x16C,
// +0x160, +0x164) and c1 = (cam+0x170, +0x174) from the renderer's camera copy (SetCamera -> 0xB12F80 -> 0xB6FF10). The engine fills
// them from the fov = our CENTRED enclosure (c0.xy = -1.1709 / -1.2530, c1 = 0) while the picture uses the exact off-centre lens.
// Around each renderer SetCamera of an exact-lens eye they get that eye's real edges (same mapping as FEETAO, which JJ confirmed),
// so all those passes are right at once; FEETAO stands down while this is on. `aa acb rayfix on|off`.
std::atomic<bool> rayFix{false};   // R28: default OFF - suspected of corrupting the bone-palette pass (stretched characters, JJ)
 std::atomic<unsigned> rayFixes{};
bool ray_values(void* cam, int eye, float out[4]) {
    float m[4], c[4]; if (eye < 0 || eye > 1 || !lens_remap(eye, m) || !(m[0] > 0) || !(m[1] > 0)) return false;
    if (!read(static_cast<char*>(cam) + 0x168, c, 16) || !(c[0] < 0) || !(c[1] < 0)) return false;   // enclosure edges as the engine wrote them
    out[0] = c[0] * m[0]; out[1] = c[1] * m[1];
    out[2] = 1 + (2 * (m[2] - .5f) + c[2]) / m[0]; out[3] = (-2 * (m[3] - .5f) + c[3]) / m[1] - 1;
    return true;
}
struct RayPatch {
    float* at{}; float saved[4]{};
    RayPatch(void* cam, int eye) {
        if (!rayFix.load() || centredLens.load() || !cam) return;
        float v[4]; if (!ray_values(cam, eye, v)) return;
        at = reinterpret_cast<float*>(static_cast<char*>(cam) + 0x168); memcpy(saved, at, 16); memcpy(at, v, 16);
        if (rayFixes.fetch_add(1) < 2) BVR_LOG("[acb rayfix] eye %d: screen-ray edges c0.xy %.4f %.4f c1.xy %.4f %.4f -> %.4f %.4f %.4f %.4f", eye, saved[0], saved[1], saved[2], saved[3], v[0], v[1], v[2], v[3]);
    }
    ~RayPatch() { if (at) memcpy(at, saved, 16); }
};
void __fastcall setCamera_h(void* self, void* edx, void* rs, void* vp, void* cam) {
    lastRs = rs;   // R23: the renderer state that takes the camera copy (projection rs+0x230, view-projections rs+0x2F0 / +0x330)
    if (eyeNow != 0 && patchProjection && cam != usedCam) { ++lensOtherThisFrame; lensOtherCam = cam; }
    if (lensMatch && !centredLens && stereo_active()) {
        M exact; int matchEye = -1; const bool m = lens_find(cam, exact, &matchEye);
        if (lensCallsThisFrame < 4) lensCalls[lensCallsThisFrame] = {GetCurrentThreadId(), uintptr_t(_ReturnAddress()) - base + 0x400000, eyeNow, m};
        ++lensCallsThisFrame;
        if (!m && !(patchProjection && cam == usedCam && eyeNow != 0)) { ++lensUnmatched; setCameraO(self, edx, rs, vp, cam); return; }
        if (!m) exact = exactRH;   // the call inside camUpdate (LENSPRE): this eye's lens from the flags
        ++lensMatched; ++lensPatchedThisFrame;
        float* p = reinterpret_cast<float*>(static_cast<char*>(cam) + 0xE0); alignas(16) float saved[16]; memcpy(saved, p, 64);
        memcpy(p, &exact, 64); { RayPatch rp(cam, m ? matchEye : (eyeNow < 0 ? 0 : 1)); setCameraO(self, edx, rs, vp, cam); } memcpy(p, saved, 64); return;
    }
    if (!patchProjection || cam != usedCam || eyeNow == 0) { setCameraO(self, edx, rs, vp, cam); return; }
    ++lensPatchedThisFrame;
    float* p = reinterpret_cast<float*>(static_cast<char*>(cam) + 0xE0); alignas(16) float saved[16]; memcpy(saved, p, 64);
    memcpy(p, &exactRH, 64); { RayPatch rp(cam, eyeNow < 0 ? 0 : 1); setCameraO(self, edx, rs, vp, cam); } memcpy(p, saved, 64);
}

// End of an engine frame (after its Present): restore the game's camera, then set up the next frame's hold.
void frame_edge() {
    ++frames;
    if (!stereo_active()) lodFixActive = 0;
    if (lensHeldCam) { memcpy(static_cast<char*>(lensHeldCam) + 0xE0, lensHeldSaved, 64); lensHeldCam = nullptr; }   // LENSHOLD
    if (usedCam) for (auto& g : gameCams) if (g.cam == usedCam) apply_transform(usedCam, g.m);   // the LATEST game matrix (the game may have set a newer one this frame)
    if (cullCam && cullCam != usedCam) for (auto& g : gameCams) if (g.cam == cullCam) apply_transform(cullCam, g.m);
    void* fovCam = usedCam ? usedCam : cullCam;
    if (fovCam && fovOverridden) *reinterpret_cast<float*>(static_cast<char*>(fovCam) + 0x40) = gameFov;
    if (edgeWide && fovCam && stereo_active() && !menuNow && cullPose) {
        for (auto& g : gameCams) if (g.cam == fovCam) {
            alignas(16) float head[16]; eye_matrix(g.m, pose.head, worldScale.load(), head);
            float* f = reinterpret_cast<float*>(static_cast<char*>(fovCam) + 0x40); *f = wide_fov(); apply_transform(fovCam, head); ++edgeWides;
            fovOverridden = true; usedCam = nullptr; cullCam = fovCam; goto edge_done;   // gameFov kept: restored when edgewide is off
        }
    }
    fovOverridden = false; usedCam = nullptr; cullCam = nullptr;
edge_done:
    if (eyeNow && patchProjection && (!lensPatchedThisFrame || lensOtherThisFrame)) {
        const unsigned n = !lensPatchedThisFrame ? ++lensMissFrames : (++lensOtherFrames, lensMissFrames.load());
        static unsigned logs{}; if (logs++ < 40) { char calls[160]{}; int o = 0;
            for (unsigned i = 0; i < lensCallsThisFrame && i < 4 && o >= 0 && o < 140; ++i) o += sprintf_s(calls + o, sizeof calls - o, " [tid %lu from %X eye %d %s]", lensCalls[i].tid, unsigned(lensCalls[i].ret), lensCalls[i].eye, lensCalls[i].matched ? "matched" : "NO MATCH");
            BVR_LOG("[acb lens] eye %d frame: exact lens given %u time(s), other camera %p seen %u time(s) (eye camera %p) | frames without the lens %u, with another camera %u | renderer calls %u:%s | matched %u unmatched %u (render tid now %lu)",
            eyeNow, lensPatchedThisFrame, lensOtherCam, lensOtherThisFrame, lastRenderCam, n, lensOtherFrames.load(), lensCallsThisFrame, calls, lensMatched.load(), lensUnmatched.load(), GetCurrentThreadId()); }
    }
    lensPatchedThisFrame = lensOtherThisFrame = lensCallsThisFrame = 0; lensOtherCam = nullptr;
    const bool wasLeft = frameIsLeft && eyeNow < 0;
    if (eyeNow) ++stereoFrames; else ++flatFrames;
    eyeNow = 0; patchProjection = false;
    managed9::set_frame_eye(0);
    void* w = world.load(); const unsigned ran = condThisFrame.exchange(0);
    if (newWorld.exchange(false) && worldLoaded.exchange(false)) BVR_LOG("[acb load] new world appeared - stereo off until it has loaded");
    const bool steady = world_loaded_steady();
    // Next frame is L unless this frame was L (then it is R). Only a live world (its update ran this frame) is held.

    lastFrameLeft = wasLeft;
    {   const unsigned gameRan = gameRunThisFrame.exchange(0), gamePaused = gamePausedThisFrame.exchange(0);
        bool gPaused = false, gRan = false;
        AcquireSRWLockExclusive(&menuLock);
        if (resetG.exchange(false)) { gCount = 0; pCount = 0; }
        if (!gCount) for (unsigned i = 0; i < mCount; ++i) if (mRan[i]) gRan = true;   // no gameplay worlds known yet (after the title / a load)
        for (unsigned i = 0; i < mCount; ++i) for (unsigned j = 0; j < gCount; ++j) if (mWorld[i] == gWorlds[j]) { if (mPaused[i] && !mRan[i]) gPaused = true; if (mRan[i]) gRan = true; }
        {   const ULONGLONG now = GetTickCount64();
            for (unsigned i = 0; i < mCount; ++i) {
                unsigned k = 0; for (; k < pCount; ++k) if (pWorld[k] == mWorld[i]) break;
                if (k == pCount) { if (pCount == 8) continue; pWorld[pCount] = mWorld[i]; pSince[pCount] = 0; ++pCount; }
                if (mRan[i]) { if (!pSince[k]) pSince[k] = now; } else pSince[k] = 0;
            }
            // gameplay worlds = ran without a pause for 2 s outside a menu (the title's Animus world ran until the load: R12)
            // R21 STICKYG (JJ 2026-11-20: after the map menu the pause-menu world ran 2 s while the game's world paused, became the
            // "gameplay" world, and from then on menus were 3D and gameplay flat): gameplay worlds are chosen ONCE after a load.
            if (!menuNow && !gPaused && (!stickyG || !gCount)) { gCount = 0; for (unsigned k = 0; k < pCount; ++k) if (pSince[k] && now - pSince[k] >= 2000 && gCount < 8) gWorlds[gCount++] = pWorld[k]; }
        }
        char why[200]{}; { int o = sprintf_s(why, "gameplay worlds %u:", gCount); for (unsigned j = 0; j < gCount && o > 0 && o < 150; ++j) o += sprintf_s(why + o, sizeof why - o, " %p", gWorlds[j]);
            for (unsigned i = 0; i < mCount && o > 0 && o < 180; ++i) o += sprintf_s(why + o, sizeof why - o, " | %p%s%s", mWorld[i], mRan[i] ? " ran" : "", mPaused[i] ? " paused" : ""); }
        mCount = 0; ReleaseSRWLockExclusive(&menuLock);
        const bool pausedNow = menuAny ? (gPaused || (menuNow && !gRan)) : !gameRan;
        if (gPaused && !menuNow) ++anyPausedGameplayFrames;
        (void)gamePaused;
        if (ran) { if (!pausedNow) { ++runFrames; pausedFrames = 0; } else { ++pausedFrames; runFrames = 0; } }
        const bool title = loadEnds.load() == 0;
        const bool menu = title || (menus2d && (pausedFrames >= 3 || (menuNow && runFrames < 3)));   // R21: title always flat; pause / map 3D unless Menus2D=1
        if (menu != menuNow.exchange(menu)) BVR_LOG("[acb menu] %s (%s)", menu ? (title ? "title menu - flat screen" : "game paused (menu) - flat screen") : "gameplay - stereo", why);
    }
    holdAllowed = ready && wantNative && !failed && poseValid && w && ran && load_quiet() && steady && !menuNow && (!pauseBranches || branchesSafe); // R9: a zero-step held frame WITHOUT the branch pause makes NaN bones that never recover (JJ "some robes have gone missing again")
    if (frameIsLeft) ++holds;
}
void set_runtime_from_ini() {
    wchar_t ini[MAX_PATH]; GetModuleFileNameW(nullptr, ini, MAX_PATH); if (auto* s = wcsrchr(ini, L'\\')) s[1] = 0; wcscat_s(ini, L"acbvr\\launch.ini");
    char json[MAX_PATH]{}; char iniA[MAX_PATH]{}; WideCharToMultiByte(CP_ACP, 0, ini, -1, iniA, MAX_PATH, nullptr, nullptr);
    GetPrivateProfileStringA("ACBVR", "RuntimeJson", "", json, MAX_PATH, iniA);
    if (!json[0]) return;
    char dir[MAX_PATH]; strcpy_s(dir, json); if (char* s = strrchr(dir, '\\')) *s = 0;
    SetEnvironmentVariableA("XR_RUNTIME_JSON", json); SetEnvironmentVariableA("BVR_XRSIM_DIR", dir);
    _putenv_s("XR_RUNTIME_JSON", json); _putenv_s("BVR_XRSIM_DIR", dir);
    BVR_LOG("[acb] OpenXR runtime for this process: %s (launch.ini)", json);
}
struct Seam { uintptr_t va; const char* sig; void* hook; void** orig; };
bool sig_ok(uintptr_t at, const char* hex) {
    unsigned char want[16]{}, have[16]{}; const size_t n = strlen(hex) / 2;
    for (size_t i = 0; i < n; ++i) { unsigned v; sscanf_s(hex + 2 * i, "%2x", &v); want[i] = (unsigned char)v; }
    return read(reinterpret_cast<void*>(at), have, n) && !memcmp(want, have, n);
}
} // namespace

bool install() {
    base = uintptr_t(GetModuleHandleW(nullptr));
    set_runtime_from_ini();
    swprintf_s(settingsPath, L"%s\\acbvr.ini", log::data_dir());
    centredLens = GetPrivateProfileIntW(L"ACBVR", L"CentredLens", 0, settingsPath) != 0; // 2026-11-20: exact lens default (validated: 0 px vs centred+crop)
    keepPitch = GetPrivateProfileIntW(L"ACBVR", L"LevelHorizon", 0, settingsPath) == 0;
    { wchar_t sc[32]{}; GetPrivateProfileStringW(L"ACBVR", L"ShadowCover", L"1", sc, 32, settingsPath); const float v = float(wcstod(sc, nullptr)); shadowCover = (std::isfinite(v) && v >= .5f && v <= 3.f) ? v : 1.f; }
    { wchar_t ls[32]{}; GetPrivateProfileStringW(L"ACBVR", L"LodScale", L"1.5", ls, 32, settingsPath); const float v = float(wcstod(ls, nullptr)); lodScale = (std::isfinite(v) && v >= .25f && v <= 4.f) ? v : 1.5f; }   // default 1.5 = panel 1.00 (JJ)
    menus2d = GetPrivateProfileIntW(L"ACBVR", L"Menus2D", 0, settingsPath) != 0;
    load3d = GetPrivateProfileIntW(L"ACBVR", L"Load3D", 1, settingsPath) != 0;   // JJ 2026-11-20: loading room in 3D, option   // R21: JJ liked the 3D map / pause hologram
    wchar_t t[32]{}; GetPrivateProfileStringW(L"ACBVR", L"WorldScale", L"1", t, 32, settingsPath);
    const float s = float(wcstod(t, nullptr)); worldScale = (std::isfinite(s) && s >= .5f && s <= 2.f) ? s : 1.f;
    const Seam seams[] = {
        {0x591770, "33c039815c0600000f9ec0c3", (void*)cond_h, (void**)&condO},
        {0xB84510, "558bec83ec0c53568bf18b4678", (void*)timer_h, (void**)&timerO},
        {0xA399A0, "538bdc83ec0883e4f083c404", (void*)setTransform_h, (void**)&setTransformO},
        {0xA7CAB0, "558bec83ec08538b5d0880bbf4", (void*)camUpdate_h, (void**)&camUpdateO},
        {0xB6E750, "538bdc83ec0883e4f083c404", (void*)setCamera_h, (void**)&setCameraO},
        {0xA389C0, "558bec8b450c8b0083ec1483f804", (void*)viewRect_h, (void**)&viewRectO},
        {0xB49080, "568bf180be98000000007465", (void*)finalJob_h, (void**)&finalJobO},
        {0x4C40A0, "558bec83ec0c568bf16a008d", (void*)toLoad_h, (void**)&toLoadO},
        {0x4C54A0, "558bec83ec0c56578bf16a00", (void*)inLoad_h, (void**)&inLoadO},
        {0x4C4160, "558bec83ec0c568bf16a008d", (void*)leaveLoad_h, (void**)&leaveLoadO},
        {0x4C56F0, "558bec83ec0c568bf16a008d", (void*)fromLoad_h, (void**)&fromLoadO},
        {0x558EA0, "558bec83ec0c56578bf16a00", (void*)worldLoaded_h, (void**)&worldLoadedO},
        {0x58CD00, "568bf1e8a82bf3ffc70680d9", (void*)startEv_h, (void**)&startEvO},
        {0x58CC60, "568bf1e8482cf3ffc7065cd9", (void*)endEv_h, (void**)&endEvO},
        {0xA39620, "538bdc83ec0883e4f083c404558b6b04", (void*)frustum_h, (void**)&frustumO},
        {0xA177B0, "538bdc83ec0883e4f083c404558b6b04", (void*)uiCam_h, (void**)&uiCamO},
        {0xA3CD60, "538bdc83ec0883e4f083c404558b6b04", (void*)view_h, (void**)&viewO},
        {0xA3C0B0, "538bdc83ec0883e4f083c404558b6b04", (void*)proj_h, (void**)&projO},
        {0xA39800, "558bec83ec0cd981e4010000", (void*)camRebuild_h, (void**)&camRebuildO},
        {0xA17A10, "558bec6aff", (void*)layerRender_h, (void**)&layerRenderO},
        {0x47F0F0, "538bdc83ec0883e4f083c404558b6b04", (void*)project_h, (void**)&projectO},
        {0xA3DF50, "538bdc83ec0883e4f083c404558b6b04", (void*)fit_h, (void**)&fitO},   // R28 SHADOWFIT
        {0x46F100, "538bdc83ec0883e4f083c404558b6b04", (void*)prep_h, (void**)&prepO},   // R28e ANIMLOD
    };
    if (!sig_ok(va(0xA1798E), "e8cd530200") || !sig_ok(va(0xA17981), "e82a470200")) { BVR_LOG("[acb native] HUD layer call sites mismatch - stereo off"); return false; }
    if (!sig_ok(va(0x46F32E), "e8eda25c000f2800")) { BVR_LOG("[acb native] PrepareCulling call site mismatch - stereo off (different game build?)"); return false; }
    for (const auto& sm : seams) if (!sig_ok(va(sm.va), sm.sig)) { BVR_LOG("[acb native] engine signature mismatch at %08X - stereo off (different game build?)", unsigned(sm.va)); return false; }
    bool ok = true;
    for (const auto& sm : seams) { if (MH_CreateHook((void*)va(sm.va), sm.hook, sm.orig) != MH_OK) { ok = false; break; } MH_QueueEnableHook((void*)va(sm.va)); }
    if (ok) ok = MH_ApplyQueued() == MH_OK;
    uintptr_t lodHalfAt = 0; read(reinterpret_cast<void*>(va(0xA8440D)), &lodHalfAt, 4);
    if (ok && sig_ok(va(0xA84408), "d94740dc0d") && lodHalfAt == va(0x23811C8)) {   // R22 LODFIX seam (fld [edi+0x40] / fmul [0.5])
        lodResume = reinterpret_cast<void*>(va(0xA84411));
        if (MH_CreateHook(reinterpret_cast<void*>(va(0xA84408)), reinterpret_cast<void*>(&lodfix_stub), &lodTramp) == MH_OK && MH_EnableHook(reinterpret_cast<void*>(va(0xA84408))) == MH_OK)
            BVR_LOG("[acb lod] LODFIX seam at 0xA84408 installed (render-view detail from the game fov)");
        else BVR_LOG("[acb lod] LODFIX seam FAILED");
    } else if (ok) BVR_LOG("[acb lod] LODFIX seam signature mismatch - off");
    if (!ok) { for (const auto& sm : seams) MH_QueueDisableHook((void*)va(sm.va)); MH_ApplyQueued(); BVR_LOG("[acb native] hooks failed"); return false; }
    // DLSS needs the projection jitter (milestone M4): off until then unless the player chose a mode.
    if (int(GetPrivateProfileIntW(L"ACBVR", L"DLSSMode", -1, settingsPath)) < 0) WritePrivateProfileStringW(L"ACBVR", L"DLSSMode", L"0", settingsPath);
    ready = true;
    vr::set_load_stereo(load3d.load());
    // R25 OCCVIS (JJ "T-poses are gone"), P2 2026-11-20: default mode 3 (a left-frame zero reads visible only if the RIGHT eye saw the
    // object; mode 1 drew every hidden object in the right frame: ~4 ms). New key OccMode; the old OccVis key still counts if it is 0 (off).
    managed9::set_occ_mode(GetPrivateProfileIntW(L"ACBVR", L"OccVis", 1, settingsPath) == 0 ? 0 : std::clamp(int(GetPrivateProfileIntW(L"ACBVR", L"OccMode", 3, settingsPath)), 0, 3));
    vr::set_asym_fov(true); vr::set_exact_pose_tag(true); vr::sr_use_render_thread_eyes(true); vr::set_sr_pair_pacing(true); vr::set_pace_feed(true); vr::set_pace_sync(true); vr::set_camera_mode(false);
    BVR_LOG("[acb native] WORLDHOLD stereo installed (update branches paused + timer skip on L frames); lens %s; world scale %.2f", centredLens ? "centred enclosure" : "exact off-centre", worldScale.load());
    return true;
}
void begin_render(void*) {}
void on_present(IDXGISwapChain* sc) {
    DXGI_SWAP_CHAIN_DESC d{}; if (sc && SUCCEEDED(sc->GetDesc(&d))) window::observe_source(d.BufferDesc.Width, d.BufferDesc.Height);
    const bool valid = eyeNow != 0 && current.valid;
    if (valid) renderedCamera = current; else renderedCamera = {};
    const auto result = presentSequence.present(!failed && valid);
    if (result.fault != PresentSequence::Fault::None) BVR_LOG("[acb native] pair fault %d (eye %d) - pair dropped", int(result.fault), eyeNow);
    if (result.completedPair) { const auto n = ++completed; if (n <= 3) BVR_LOG("[acb native] completed paired frame %u, pose generation %u", n, result.generation); }
    renderEye = result.eye; lastPresent = GetTickCount64();
    vr::set_camera_mode(result.eye != 0); vr::sr_set_present_eye(result.eye); vr::sr_set_present_gen(result.generation); vr::sr_set_present_afw(false);
    frame_edge();
}
void discard_present() {
    renderedCamera = {}; presentSequence.reset(); renderEye = 0;
    vr::set_camera_mode(false); vr::sr_set_present_eye(0); vr::sr_set_present_gen(0);
    frame_edge();
}
bool camera(Camera& out) { out = renderedCamera; return renderEye != 0 && out.valid && out.eye == (renderEye < 0 ? 0 : 1); }
bool head_hud(uint32_t) { return false; }
bool afw_present() { return false; }
void set_centred(bool on) {
    centredLens = on; dlss::reset(); afw::reset();
    WritePrivateProfileStringW(L"ACBVR", L"CentredLens", on ? L"1" : L"0", settingsPath);
    BVR_LOG("[acb native] lens %s", on ? "centred enclosure" : "exact off-centre");
}
bool centred() { return centredLens; }
const char* rendering_status() {
    if (failed) return "Flat - stereo stopped (see log)";
    if (!ready) return "Flat - engine hooks unavailable";
    if (!wantNative) return "Flat - stereo switched off";
    if (renderEye && GetTickCount64() - lastPresent.load() < 500) return completed ? "Native stereo - both eyes from one game moment" : "Native stereo - first pair in progress";
    return "Flat - waiting for the 3D world";
}
unsigned completed_pairs() { return completed; }
void status() {
    BVR_LOG("[acb native] ready %u selected %u failed %u | frames %u stereo %u flat %u pairs %u holds %u timerSkips %u fullViews %u culls %u loads %u/%u loading %u engineLoads %u/%u%s world %p gen %u | %s",
        ready.load(), wantNative.load(), failed.load(), frames.load(), stereoFrames.load(), flatFrames.load(), completed.load(), holds.load(), timerSkips.load(), viewRectForced.load(), cullApplied.load(), loads.load(), loadedBursts.load(), unsigned(loading.load()), loadStarts.load(), loadEnds.load(), engineLoading ? " (LOADING)" : "", world.load(), generation, rendering_status());
    BVR_LOG("[acb menu] rule %s, gameplay frames where some world reported paused %u", menuAny ? "any world paused" : "no world runs", anyPausedGameplayFrames.load());
    BVR_LOG("[acb edge] wide camera between frames %u (switch %u)", edgeWides.load(), unsigned(edgeWide.load()));
    BVR_LOG("[acb hold] branch pauses %u, unsafe (world not stable) %u, safe %u", branchPauses.load(), branchUnsafe.load(), unsigned(branchesSafe.load()));
    { uint32_t st = 0, pr = 0, fr = 0, mi = 0; vr::load_stereo_stats(&st, &pr, &fr, &mi); BVR_LOG("[acb load] LOAD3D %u: left frames %u, stashed %u, pairs %u, stereo feed frames %u, pose misses %u", unsigned(load3d.load()), load3dFrames.load(), st, pr, fr, mi); }
    BVR_LOG("[acb shadowfit] switch %u: fit calls %u, substituted %u, other caller %u, no eye %u, no game camera %u (coverage %.2f) | rayfix %u", unsigned(shadowFit.load()), fitCalls.load(), shadowFits.load(), fitOtherCaller.load(), fitNoEye.load(), fitNoGame.load(), shadowCover.load(), unsigned(rayFix.load()));
    BVR_LOG("[acb lod] LODFIX %u active %d substitutions %u, game fov -> detail fov %.3f, scale %.2f", unsigned(lodFix.load()), int(lodFixActive), lodSubs.load(), float(lodFovValue), lodScale.load());
    { char t[400]{}; int o = 0; for (int i = 0; i < 10 && o >= 0 && o < 360; ++i) o += sprintf_s(t + o, sizeof t - o, " %s %u/%u", i < 9 ? branchShort[i] : "unknown", branchCalls[i].load(), branchRuns[i].load());
      BVR_LOG("[acb branch] calls/held-frame runs:%s | run on held frames mask %03X", t, branchRunMask.load()); }
    BVR_LOG("[acb ui3d] head-free reference %u: view subs %u, proj subs %u, misses %u", unsigned(uiRefGame.load()), uiViewSubs.load(), uiProjSubs.load(), uiMisses.load());
    bvr::acb::markers::status();
    BVR_LOG("[acb ui3d] layer %p calls %u (on held frames %u) tid %lu", uiLayer.load(), uiCalls.load(), uiHeld.load(), uiThread.load());
    BVR_LOG("[acb animcull] entity frustum widened %u, left as the game's %u (switch %u, fov scale %.2f)", animCulls.load(), animCullOther.load(), unsigned(animCull.load()), animFovScale.load());
    if (skipCount) BVR_LOG("[acb heldskip] skips per slot %u %u %u %u", heldSkips[0].load(), heldSkips[1].load(), heldSkips[2].load(), heldSkips[3].load());
}
bool command(const char* args) {
    if (!_strnicmp(args, "fovscale ", 9)) { fovScale = std::clamp(float(atof(args + 9)), .2f, 2.f); BVR_LOG("[acb test] fov tangent scale %.2f", fovScale.load()); return true; }
    if (!_stricmp(args, "animcull on")) { animCull = true; BVR_LOG("[acb test] entity visibility frustum = head pose + both eyes"); return true; }
    if (!_stricmp(args, "animcull off")) { animCull = false; BVR_LOG("[acb test] entity visibility frustum = the game camera's (old)"); return true; }
    if (!_strnicmp(args, "animfov ", 8)) { animFovScale = std::clamp(float(atof(args + 8)), .5f, 3.f); BVR_LOG("[acb test] entity frustum fov tangent scale %.2f", animFovScale.load()); return true; }
    if (!_stricmp(args, "pitch on")) { keepPitch = true; BVR_LOG("[acb test] eye keeps the game pitch"); return true; }
    if (!_stricmp(args, "pitch off")) { keepPitch = false; BVR_LOG("[acb test] eye level (head pitch only)"); return true; }
    if (!_stricmp(args, "lens exact")) { set_centred(false); return true; }
    if (!_stricmp(args, "lensplanes on")) { lensPlanes = true; lensPlanesVp = false; BVR_LOG("[acb lens] LENSPLANES on (planes only)"); return true; }
    if (!_stricmp(args, "lensplanes vp")) { lensPlanes = true; lensPlanesVp = true; BVR_LOG("[acb lens] LENSPLANES vp: planes AND the +0xA0 matrix kept wide"); return true; }
    if (!_stricmp(args, "lensplanes off")) { lensPlanes = false; BVR_LOG("[acb lens] LENSPLANES off (diff mask so far %08X)", planeDiffMask.load()); return true; }
    if (!_stricmp(args, "lensbuild on")) { lensBuild = true; BVR_LOG("[acb lens] LENSBUILD on"); return true; }
    if (!_stricmp(args, "lensbuild off")) { lensBuild = false; BVR_LOG("[acb lens] LENSBUILD off"); return true; }
    if (!_stricmp(args, "lenscallers")) { AcquireSRWLockShared(&projCallerLock); for (auto& c : projCallers) if (c.ret) BVR_LOG("[acb lens] builder caller %X calls %u patched %u", unsigned(c.ret), c.calls, c.patched); BVR_LOG("[acb lens] projections built inside the entity frustum: %u", entityFrustumProj.load()); ReleaseSRWLockShared(&projCallerLock); return true; }
    if (!_stricmp(args, "lenshold on")) { lensHold = true; BVR_LOG("[acb lens] exact lens kept in the camera for the whole eye frame (LENSHOLD)"); return true; }
    if (!_stricmp(args, "lenshold off")) { lensHold = false; BVR_LOG("[acb lens] LENSHOLD off"); return true; }
    if (!_stricmp(args, "lenspre on")) { lensPre = true; BVR_LOG("[acb lens] exact lens also inside the camera update (LENSPRE)"); return true; }
    if (!_stricmp(args, "lenspre off")) { lensPre = false; BVR_LOG("[acb lens] LENSPRE off"); return true; }
    if (!_stricmp(args, "lensmatch on")) { lensMatch = true; BVR_LOG("[acb lens] exact lens matched by the eye view the renderer reads (LENSMATCH)"); return true; }
    if (!_stricmp(args, "lensmatch off")) { lensMatch = false; BVR_LOG("[acb lens] exact lens by per-frame flags (old)"); return true; }
    if (!_stricmp(args, "lens centred")) { set_centred(true); return true; }
    if (!_stricmp(args, "cull on")) { cullPose = true; BVR_LOG("[acb test] culling camera = head + both eyes"); return true; }
    if (!_stricmp(args, "cull off")) { cullPose = false; BVR_LOG("[acb test] culling camera = game camera"); return true; }
    if (!_strnicmp(args, "heldstep ", 9)) { heldStep = std::clamp(float(atof(args + 9)), 0.f, .05f); BVR_LOG("[acb test] held frame clock step %.6f s", heldStep.load()); return true; }
    if (!_stricmp(args, "zerostep on")) { zeroStep = true; BVR_LOG("[acb test] held frame clock step 0"); return true; }
    if (!_stricmp(args, "zerostep off")) { zeroStep = false; BVR_LOG("[acb test] held frame clock step untouched"); return true; }
    // R21 HELDRUN (diagnosis only - the world moves between the eyes): the held (right) frame runs like a normal frame. If the
    // right-edge T-poses vanish, the characters only the right eye sees miss their pose because the held frame's update
    // branches are paused (they were posed by the left frame while its lens still covered that band). Order matters (R9).
    if (!_strnicmp(args, "branchrun ", 10)) {
        unsigned m = 0; char buf[128]; strcpy_s(buf, args + 10); char* ctx = nullptr;
        for (char* t = strtok_s(buf, " ", &ctx); t; t = strtok_s(nullptr, " ", &ctx)) for (int i = 0; i < 9; ++i) if (!_stricmp(t, branchShort[i])) m |= 1u << i;
        branchRunMask = m; BVR_LOG("[acb branch] run on held frames: mask %03X (%s)", m, args + 10); return true;
    }
    if (!_stricmp(args, "lodfix on")) { lodFix = true; BVR_LOG("[acb lod] LODFIX on: detail from the game fov x %.2f", lodScale.load()); return true; }
    if (!_stricmp(args, "lodfix off")) { lodFix = false; lodFixActive = 0; BVR_LOG("[acb lod] LODFIX off: detail from the eye enclosure (old)"); return true; }
    if (!_strnicmp(args, "lod ", 4)) { lodScale = std::clamp(float(atof(args + 4)), .25f, 4.f); WritePrivateProfileStringW(L"ACBVR", L"LodScale", std::to_wstring(lodScale.load()).c_str(), settingsPath); BVR_LOG("[acb lod] detail distance x %.2f", lodScale.load()); return true; }
    if (!_stricmp(args, "load3d on")) { set_load_3d(true); BVR_LOG("[acb load] LOAD3D on: loads in stereo (alternate frames)"); return true; }
    if (!_stricmp(args, "load3d off")) { set_load_3d(false); BVR_LOG("[acb load] LOAD3D off: loads as a floating screen"); return true; }
    if (!_strnicmp(args, "occ ", 4)) { const int m = std::clamp(atoi(args + 4), 0, 3); managed9::set_occ_mode(m); WritePrivateProfileStringW(L"ACBVR", L"OccVis", m ? L"1" : L"0", settingsPath); WritePrivateProfileStringW(L"ACBVR", L"OccMode", std::to_wstring(m).c_str(), settingsPath); return true; }
    if (!_stricmp(args, "sameeye on")) { sameEye = true; BVR_LOG("[acb test] SAMEEYE on: both eyes drawn with the left eye's camera + lens"); return true; }
    if (!_stricmp(args, "sameeye off")) { sameEye = false; BVR_LOG("[acb test] SAMEEYE off"); return true; }
    if (!_stricmp(args, "rayfix on")) { rayFix = true; BVR_LOG("[acb rayfix] on (screen passes get the exact lens edges; FEETAO stands down)"); return true; }
    if (!_stricmp(args, "rayfix off")) { rayFix = false; BVR_LOG("[acb rayfix] off"); return true; }
    if (!_stricmp(args, "shadowfit on")) { shadowFit = true; BVR_LOG("[acb shadowfit] on: cascades fitted from the head-free game camera"); return true; }
    if (!_stricmp(args, "shadowfit off")) { shadowFit = false; BVR_LOG("[acb shadowfit] off: cascades fitted from each eye camera (old)"); return true; }
    if (!_strnicmp(args, "shadowcover ", 12)) { cover_set(float(atof(args + 12))); BVR_LOG("[acb shadowfit] coverage x %.2f", shadowCover.load()); return true; }
    if (!_stricmp(args, "heldrun on")) { zeroStep = false; pauseBranches = false; BVR_LOG("[acb test] HELDRUN on: held frame = normal frame (clock step kept, branches run)"); return true; }
    if (!_stricmp(args, "heldrun off")) { pauseBranches = true; zeroStep = true; BVR_LOG("[acb test] HELDRUN off: held frame paused again (zero step + branches paused)"); return true; }
    if (!_stricmp(args, "branches on")) { pauseBranches = true; BVR_LOG("[acb test] held frame: update branches paused"); return true; }
    if (!_stricmp(args, "branches off")) { pauseBranches = false; BVR_LOG("[acb test] held frame: update branches run (zero step only)"); return true; }
    if (!_stricmp(args, "force on")) { forceLoaded = true; BVR_LOG("[acb test] load gate ignored"); return true; }
    if (!_stricmp(args, "force off")) { forceLoaded = false; BVR_LOG("[acb test] load gate active"); return true; }
    if (!_stricmp(args, "status")) { status(); return true; }
    if (!_stricmp(args, "edgewide on")) { edgeWide = true; BVR_LOG("[acb test] between frames the camera stays wide (head + both eyes)"); return true; }
    if (!_stricmp(args, "edgewide off")) { edgeWide = false; BVR_LOG("[acb test] between frames the game camera is restored (old)"); return true; }
    if (!_stricmp(args, "menurule any")) { menuAny = true; BVR_LOG("[acb menu] menu = any world paused"); return true; }
    if (!_stricmp(args, "menurule all")) { menuAny = false; BVR_LOG("[acb menu] menu = no world runs (old)"); return true; }
    if (!_stricmp(args, "menurule sticky")) { stickyG = true; BVR_LOG("[acb menu] gameplay worlds chosen once per load (STICKYG)"); return true; }
    if (!_stricmp(args, "menurule free")) { stickyG = false; BVR_LOG("[acb menu] gameplay worlds re-chosen continuously (old)"); return true; }
    if (!_stricmp(args, "menus 2d")) { menus2d = true; WritePrivateProfileStringW(L"ACBVR", L"Menus2D", L"1", settingsPath); BVR_LOG("[acb menu] menus as a flat screen"); return true; }
    if (!_stricmp(args, "menus 3d")) { menus2d = false; WritePrivateProfileStringW(L"ACBVR", L"Menus2D", L"0", settingsPath); BVR_LOG("[acb menu] menus in stereo"); return true; }
    if (!_stricmp(args, "freeloads on")) { freeLoads = true; BVR_LOG("[acb test] loads free-run (unpaced)"); return true; }
    if (!_stricmp(args, "freeloads off")) { freeLoads = false; vr::set_force_detach(false); BVR_LOG("[acb test] loads paced by the headset (old)"); return true; }
    if (!_strnicmp(args, "heldskip ", 9)) return heldskip_command(args + 9);
    // R2 (2026-11-20): which code reads the game clock's step (+0x18) / inverse step (+0x1C)? -> the cloth solver among them.
    if (!_strnicmp(args, "watchclock ", 11)) {
        void* clock = nullptr; read(reinterpret_cast<void*>(va(0x29B0668)), &clock, 4); if (!clock) return true;
        unsigned a1 = 0, a2 = 0; sscanf_s(args + 11, "%x %x", &a1, &a2);
        const uintptr_t base = uintptr_t(GetModuleHandleW(nullptr)); hw_watch::set_module(base, 0x2400000);
        // Arm from a helper thread: arm() skips the calling thread, and commands run on the RENDER thread (R3: 0 sites).
        static uintptr_t w1, w2; w1 = uintptr_t(clock) + a1; w2 = a2 ? uintptr_t(clock) + a2 : 0;
        HANDLE t = CreateThread(nullptr, 0, [](void*) -> DWORD { hw_watch::arm(w1, false, "clock", w2); return 0; }, nullptr, 0, nullptr); if (t) CloseHandle(t); return true;
    }
    // R13 (2026-11-20) MARKERS: which code reads the render camera (projection +0xE0, view +0x120) - the HUD's world-to-screen
    // is among the readers. aa acb watchcam <off hex> [off2 hex]; aa acb guardcam <off hex> <len hex> (every access, per offset).
    if (!_strnicmp(args, "watchcam ", 9) || !_strnicmp(args, "guardcam ", 9)) {
        if (!lastRenderCam) { BVR_LOG("[acb watch] no render camera yet"); return true; }
        unsigned a1 = 0, a2 = 0; sscanf_s(args + 9, "%x %x", &a1, &a2);
        hw_watch::set_module(uintptr_t(GetModuleHandleW(nullptr)), 0x2400000);
        static uintptr_t w1, w2; static bool guard; guard = !_strnicmp(args, "guardcam", 8);
        w1 = uintptr_t(lastRenderCam) + a1; w2 = guard ? a2 : (a2 ? uintptr_t(lastRenderCam) + a2 : 0);
        BVR_LOG("[acb watch] camera %p %s +%X +%X", lastRenderCam, guard ? "guard" : "hw", a1, a2);
        HANDLE t = CreateThread(nullptr, 0, [](void*) -> DWORD { if (guard) hw_watch::guard_arm(w1, w2 ? w2 : 4, "cam"); else hw_watch::arm(w1, false, "cam", w2); return 0; }, nullptr, 0, nullptr); if (t) CloseHandle(t); return true;
    }
    // R23: readers of the renderer's camera copy (SetCamera 0xB6E750 -> 0xB15A50: proj rs+0x230, VP rs+0x2F0 / +0x330); the draw
    // culling of the update (left) frame is among them. aa acb watchrs <off hex> [off2 hex]
    if (!_strnicmp(args, "watchrs ", 8)) {
        void* r = lastRs; if (!r) { BVR_LOG("[acb watch] no renderer state yet"); return true; }
        unsigned a1 = 0, a2 = 0; sscanf_s(args + 8, "%x %x", &a1, &a2);
        hw_watch::set_module(uintptr_t(GetModuleHandleW(nullptr)), 0x2400000);
        static uintptr_t r1, r2; r1 = uintptr_t(r) + a1; r2 = a2 ? uintptr_t(r) + a2 : 0;
        BVR_LOG("[acb watch] renderer state %p +%X +%X", r, a1, a2);
        HANDLE t = CreateThread(nullptr, 0, [](void*) -> DWORD { hw_watch::arm(r1, false, "rs", r2); return 0; }, nullptr, 0, nullptr); if (t) CloseHandle(t); return true;
    }
    if (!_stricmp(args, "uiwide on")) { uiWide = true; BVR_LOG("[acb ui3d] HUD layer covers both eyes"); return true; }
    if (!_stricmp(args, "uiwide off")) { uiWide = false; BVR_LOG("[acb ui3d] HUD layer = game fov (markers hidden past its edge)"); return true; }
    if (!_stricmp(args, "uiref game")) { uiRefGame = true; BVR_LOG("[acb ui3d] HUD layer from the game camera (head-free)"); return true; }
    if (!_stricmp(args, "uiref cam")) { uiRefGame = false; BVR_LOG("[acb ui3d] HUD layer from the camera as it is (old)"); return true; }
    if (!_strnicmp(args, "markers ", 8)) return bvr::acb::markers::command(args + 8);
    if (!_strnicmp(args, "watchui", 7)) {   // readers of the HUD 3D layer's VP (this+0x60 row 0, +0x90 row 3)
        void* l = uiLayer.load(); if (!l) { BVR_LOG("[acb watch] no ui layer yet"); return true; }
        hw_watch::set_module(uintptr_t(GetModuleHandleW(nullptr)), 0x2400000);
        static uintptr_t u1, u2; u1 = uintptr_t(l) + 0x60; u2 = uintptr_t(l) + 0x90; BVR_LOG("[acb watch] ui layer %p +60 +90", l);
        HANDLE t = CreateThread(nullptr, 0, [](void*) -> DWORD { hw_watch::arm(u1, false, "ui", u2); return 0; }, nullptr, 0, nullptr); if (t) CloseHandle(t); return true;
    }
    if (!_stricmp(args, "guard off")) { HANDLE t = CreateThread(nullptr, 0, [](void*) -> DWORD { hw_watch::guard_disarm(true); return 0; }, nullptr, 0, nullptr); if (t) CloseHandle(t); return true; }
    if (!_stricmp(args, "watch off")) { HANDLE t = CreateThread(nullptr, 0, [](void*) -> DWORD { hw_watch::disarm(); return 0; }, nullptr, 0, nullptr); if (t) CloseHandle(t); return true; }
    return false;
}
bool selected() { return wantNative; }
void select(bool on) { wantNative = on; dlss::reset(); afw::reset(); if (on) recentre = true; }
void recenter() { recentre = true; dlss::reset(); afw::reset(); }
int present_eye() { return renderEye; }
float world_scale() { return worldScale.load(); }
bool level_horizon() { return !keepPitch; }
void set_level_horizon(bool on) { keepPitch = !on; WritePrivateProfileStringW(L"ACBVR", L"LevelHorizon", on ? L"1" : L"0", settingsPath); }
void set_world_scale(float v) {
    if (!std::isfinite(v)) return; v = std::clamp(v, .5f, 2.f); worldScale = v;
    wchar_t t[32]; swprintf_s(t, L"%.3f", v); WritePrivateProfileStringW(L"ACBVR", L"WorldScale", t, settingsPath);
}
// R17 HAZEFIX: maps the exact-lens screen position of eye e onto the centred enclosure picture's (what the centred lens shows
// after its crop), as uv' = uv * (x, y) + (z, w). False with the centred lens (nothing to map).
float shadow_cover() { return shadowCover.load(); }
void set_shadow_cover(float x) { cover_set(x); }
bool rays_exact() { return rayFix.load() && !centredLens.load(); }
bool lens_remap(int e, float out[4]) {
    if (centredLens || e < 0 || e > 1) return false;
    float a[4]; AcquireSRWLockShared(&poseLock); memcpy(a, pose.angles[sameEye.load() ? 0 : e], sizeof a); ReleaseSRWLockShared(&poseLock);
    const float tl = std::tan(a[0]), tr = std::tan(a[1]), tu = std::tan(a[2]), td = std::tan(a[3]);
    const float h = std::fmax(-tl, tr), v = std::fmax(tu, -td); float aspect = 1; render_aspect(aspect);
    const float tanV = std::fmax(v, h / aspect) * fovScale.load(), tanH = tanV * aspect;
    if (!(tanV > 0) || !(tr > tl) || !(tu > td)) return false;
    out[0] = (tr - tl) / (2 * tanH); out[2] = (tl + tanH) / (2 * tanH);
    out[1] = (tu - td) / (2 * tanV); out[3] = (tanV - tu) / (2 * tanV);
    return true;
}
unsigned pairs_per_second() {   // completed stereo pairs over the last second (the panel's frame-rate line)
    static ULONGLONG at{}; static unsigned last{}, rate{}; const ULONGLONG now = GetTickCount64(); const unsigned c = completed.load();
    if (now - at >= 1000) { rate = at ? unsigned((c - last) * 1000ull / (now - at)) : 0; at = now; last = c; }
    return rate;
}
float lod_scale() { return lodScale.load(); }
void set_lod_scale(float v) { if (!std::isfinite(v)) return; lodScale = std::clamp(v, .25f, 4.f); WritePrivateProfileStringW(L"ACBVR", L"LodScale", std::to_wstring(lodScale.load()).c_str(), settingsPath); }
bool load_3d() { return load3d.load(); }
void set_load_3d(bool on) { load3d = on; vr::set_load_stereo(on); WritePrivateProfileStringW(L"ACBVR", L"Load3D", on ? L"1" : L"0", settingsPath); }
bool menus_3d() { return !menus2d; }
void set_menus_3d(bool on) { menus2d = !on; WritePrivateProfileStringW(L"ACBVR", L"Menus2D", on ? L"0" : L"1", settingsPath); }
void draw_horizon_ui();
void draw_world_scale_ui() {
    draw_horizon_ui();
    { float ls = lodScale.load(); if (overlay::SliderStep("Character detail distance  (1 = as the flat game)", &ls, .5f, 3.f, "%.2fx")) { lodScale = std::clamp(ls, .25f, 4.f); WritePrivateProfileStringW(L"ACBVR", L"LodScale", std::to_wstring(lodScale.load()).c_str(), settingsPath); } }
    float s = worldScale.load();
    bool changed = overlay::SliderStep("World scale  (higher = the world looks smaller)", &s, .5f, 2.f, "%.2fx");
    ImGui::SameLine(); if (ImGui::Button("Reset##world-scale")) { s = 1.f; changed = true; }
    if (changed && std::isfinite(s)) { s = std::clamp(s, .5f, 2.f); worldScale = s; wchar_t v[32]; swprintf_s(v, L"%.3f", s); WritePrivateProfileStringW(L"ACBVR", L"WorldScale", v, settingsPath); }
}
void draw_horizon_ui() {
    bool menus3d = !menus2d;
    if (ImGui::Checkbox("Pause menu and map in 3D (off = a flat screen)", &menus3d)) {
        menus2d = !menus3d; WritePrivateProfileStringW(L"ACBVR", L"Menus2D", menus3d ? L"0" : L"1", settingsPath);
    }
    bool level = !keepPitch;
    if (ImGui::Checkbox("Keep the horizon level (the game camera's up/down tilt is ignored)", &level)) {
        keepPitch = !level; WritePrivateProfileStringW(L"ACBVR", L"LevelHorizon", level ? L"1" : L"0", settingsPath);
    }
}
void draw_ui() {
    bool on = wantNative; if (ImGui::Checkbox("Use native stereo", &on)) select(on);
    ImGui::TextWrapped("Rendering: %s", rendering_status());
    if (failed) ImGui::TextWrapped("%s. Restart required.", failureReason.load());
    ImGui::Text("Completed pairs %u, holds %u, timer skips %u", completed.load(), holds.load(), timerSkips.load());
}
} // namespace bvr::aa::native


