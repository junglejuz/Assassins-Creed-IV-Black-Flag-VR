// AC4VR native stereo: WORLDHOLD (route C, the engine's own pause), ported from ACBVR acb_stereo.cpp (same engine line:
// Scimitar -> AnvilNext 1). Every engine frame renders ONE eye with the full pipeline. On the LEFT frame the world is held:
// the game timer update is skipped and the game clock gets a ZERO step, and the "...WorldIsPausedBranch" update branches
// report "paused" (ACB R5: a zero step that still RUNS systems makes NaN bones). The world drawn by a frame is the previous
// frame's update, so L and R show the same world; R's timer step covers both frames (game speed kept).
// Per-eye camera (B1, until the camera's own SetTransform is found live): at the renderer's SetCamera the camera's world rows
// (+0x00) and projection (+0xF0) are replaced by the eye's for the duration of the call, then restored.
// Addresses: AC4BFSP.exe Steam (pe-timestamp 0x64A8B7D4), static VAs, base 0x400000, no ASLR. AC4_PLAN.md §2 / run log.
#include "game/ac4/native_stereo.h"
#include "game/ac4/present_sequence.h"
#include "game/ac4/stereo_math.h"
#include "game/ac4/dlss.h"
#include "game/ac4/afw.h"
#include "game/ac4/window.h"
#include "game/ac4/acb_window.h"
#include "game/ac4/hw_watch.h"
#include "game/ac4/acb_perf.h"
#include "core/gfx/frame_inspector.h"
#include <smmintrin.h>
#include <vector>
#include "core/vr/openxr_runtime.h"
#include "core/input/xinput_bridge.h"
#include <climits>
#include <vector>
#include "game/ac4/ac4_fx.h"
#include "core/ui/overlay.h"
#include "core/util/log.h"
#include <windows.h>
#include <dxgi.h>
#include <MinHook.h>
#include <imgui.h>
#include <intrin.h>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <string>

namespace bvr::aa::native {
namespace {
using math::M;

// ---- AC4 engine addresses (STATIC 2026-11-20, ac4vr/re/ac4dis.py; ACB equivalents in brackets) ----
constexpr uintptr_t kTimer      = 0xA04700;   // game timer update, thiscall [ACB 0xB84510]
constexpr uintptr_t kClockPtr   = 0x4DD5F70;  // *ptr game clock [ACB 0x29B0668]
constexpr uintptr_t kClockStep  = 0x9F9460;   // clock step (clock, float dt, int 1), ret 8 [ACB 0xB92310 had ret 4: P0 crash]
constexpr uintptr_t kCond       = 0x5698C0;   // world update condition: world+0x8BC <= 0 [ACB 0x591770, +0x65C]
constexpr uintptr_t kSetCamera  = 0x858630;   // renderer SetCamera (this, rs, viewport, camera), ret 0xC [ACB 0xB6E750]
constexpr uintptr_t kStartLoad  = 0x4EE580;   // StartLoadingEvent ctor (vtable 0x1E49984) [ACB 0x58CD00]
constexpr uintptr_t kEndLoad    = 0x4EE550;   // EndLoadingEvent ctor (vtable 0x1E4995C) [ACB 0x58CC60]
constexpr uintptr_t kViewRect  = 0x8A9A40;   // (cam, float out[4], const int* mode), ret 8: mode 1/2/3 crop to 4:3 / 16:9 [ACB 0xA389C0]
constexpr uintptr_t kViewSetup = 0x8AB3B0;   // camera view rebuild (cam, 15 args), ret 0x3C: viewport +0x90, view +0x170, planes +0x1D0 (P0 hw watch)
constexpr uintptr_t kCamSysCopy = 0x413EBD;   // camera system 0x413B50: `call 0x63BD30` (generic 4x4 copy) = the game writes the render camera's transform (fov at 0x413EAF just before)
constexpr uintptr_t kMatCopy   = 0x63BD30;
constexpr uintptr_t kCullFrustSite = 0x718D80; // PrepareUpdateEntitiesCullingFlags job 0x718B60: `call 0x8ADA60` (cam, out, matrix, fov), ret 0xC [ACB 0x46F333 -> BuildFrustum 0xA39620]
constexpr uintptr_t kBuildFrustum  = 0x8ADA60;   // (dst ecx, const float* src), ret 4
constexpr unsigned  kCamFov     = 0x40;      // vertical fov (rad), written by the camera system 0x413EAF
constexpr unsigned  kCamAspect  = 0xA8;
constexpr unsigned  kCamProj    = 0xF0;       // camera projection (SetCamera passes camera+0xF0 to the renderer) [ACB +0xE0]
constexpr unsigned  kWorldPause = 0x8BC;

uintptr_t base{};
uintptr_t va(uintptr_t staticVa) { return base + staticVa - 0x400000; }
bool read(const void* p, void* out, size_t n) { __try { memcpy(out, p, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }

using Cond_t = unsigned(__fastcall*)(void* world);   // full EAX: the original is xor eax,eax / setle al
using Timer_t = void(__fastcall*)(void* self, void* edx);
using SetCamera_t = void(__fastcall*)(void* self, void* edx, void* rs, void* vp, void* cam);
using SetDelta_t = void(__fastcall*)(void* clock, void* edx, float dt, int flag);   // ret 8: the timer calls step(dt, 1) (ACB had ret 4)
using Ctor_t = void*(__fastcall*)(void*, void*);
using ViewRect_t = void(__fastcall*)(void* cam, void* edx, float* out, const int* mode);
#define A15 unsigned a1, unsigned a2, unsigned a3, unsigned a4, unsigned a5, unsigned a6, unsigned a7, unsigned a8, unsigned a9, unsigned a10, unsigned a11, unsigned a12, unsigned a13, unsigned a14, unsigned a15
#define P15 a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15
using ViewSetup_t = void(__fastcall*)(void* cam, void* edx, A15);
ViewRect_t viewRectO{}; ViewSetup_t viewSetupO{}; std::atomic<unsigned> viewRectForced{}, viewSetups{};
Cond_t condO{}; Timer_t timerO{}; SetCamera_t setCameraO{}; Ctor_t startEvO{}, endEvO{};

// ---- settings / state ----
std::atomic<bool> ready{false}, wantNative{true}, failed{false}, recentre{true}, centredLens{false};
std::atomic<bool> holdOn{true};          // `ac4 hold on|off`: WORLDHOLD (off = alternate frames without a hold = the AER diagnosis)
std::atomic<bool> pauseBranches{true};   // held frame: update branches report paused
std::atomic<bool> zeroStep{true};        // held frame: game clock step 0
std::atomic<bool> eyeApply{true};        // `ac4 eyes on|off`: per-eye camera at SetCamera
std::atomic<bool> sameEye{false};        // both eyes drawn with the left camera (same-camera test)
// LENS MODES (2026-11-21, ab4 captures: with the exact off-centre lens each eye's sun shadow is pushed OUTWARD, with a centred
// lens both sit at the feet - the screen-space shadow reconstruction assumes a centred lens, AKN's trap, VR_ESSENTIALS 3).
// 2 = TURNED (default, AKN TURNEDEYE): the eye camera is turned to the middle of the eye's field and renders a centred lens
// just enclosing it; the runtime is told that turn + those angles. 1 = exact off-centre. 3 = centred, not turned (diagnostic).
std::atomic<int> lensMode{2};
// MENULENS (2026-11-25, JJ: "the pause screen is broken again now that we are using a shifted lens ... not fusing ... warping and
// shearing when moving the head"): the pause / map panels are hologram objects the game draws with its own CENTRED lens; angled eyes
// declare exactly that lens, the shifted lens does not. While a menu is up the eyes use angled eyes; the lens is fixed once per eye
// frame (frameLens) so one frame never mixes the two. `aa ac4 menulens on|off` (ini MenuLens, default on).
std::atomic<int> frameLens{2}; std::atomic<bool> menuLens{true}, menuFlat{false}, pauseHoldWant{true}; std::atomic<unsigned> menuLensFrames{};   // MENUFLAT: flat pause screen, OFF (JJ 2026-11-26: wants the 3D hologram + HUD, "working fine with the angled lens") std::atomic<unsigned> menuLensFrames{};
std::atomic<bool> earlyPause{true};   // EARLYPAUSE `aa ac4 earlypause on|off`
std::atomic<bool> quitHoldCut{true}; uint64_t menuSinceMs = 0; bool holdCutDone = false;   // QUITHOLD (see the menu block)
// TURNMARGIN (2026-11-24, TPOSE2 LIVE HEADSET: shifted lens + centred lens removed the right-edge T-poses, angled eyes did not).
// Angled eyes write the camera a fov that covers the eye's window with NO margin; game workers snapshot camera fov (+0x40) every
// frame (hw read-watch: 0x95DF2B frustum snapshot, 0x95E2B4, 0x718C7A per-camera loop) and a character whose centre is just past
// the outer corner is "off screen" (not posed) while part of its mesh is drawn. A wider angled lens puts that band outside the
// headset's view. The runtime is told the rendered angles (finish_frame_camera reads them from the engine's projection).
std::atomic<float> turnMargin{1.2f};   // default 1.2 (JJ 2026-11-24: "20% wider seems to be the best setting")
std::atomic<bool> forceFull{true};       // `ac4 fullview on|off`: view rectangle mode 1/2/3 -> 0 (no 16:9 letterbox in the eye)
std::atomic<bool> lensHold{true};
std::atomic<bool> rayFix{true};          // RAYFIX: screen-ray constants of the exact lens (shadows offset from the character, JJ 2026-11-21)
float savedRays[4]{}; bool raysWritten{}; std::atomic<int> raySign{-1}; std::atomic<int> rayMode{0};   // RAYFIX offset sign (+1 / -1 / 0 = scales only); mode 1 = offsets only at +0x1B0        // exact lens kept in camera +0xF0 for the whole eye frame
std::atomic<float> markerTilt{1.f};   // MARKERTILT
std::atomic<bool> markerFacePos{true};   // MARKERFACEPOS
std::atomic<bool> keepPitch{true};
std::atomic<float> worldScale{1.f};
std::atomic<float> menuWorld{0.f};   // MENUWORLD (0 = auto: card at the panel's HUD distance) (2026-11-26): eye separation x this while a menu is up (the game parks the hologram card ~arm's length from its camera)
std::atomic<const char*> failureReason{"No validation failure"};
wchar_t settingsPath[MAX_PATH]{};

// Loads: free-run between the engine's StartLoadingEvent / EndLoadingEvent (ACB R6), no hold.
std::atomic<bool> loadRec{false};   // LOADREC (see load_capture_due)
std::atomic<bool> engineLoading{false}; std::atomic<unsigned> loadStarts{}, loadEnds{}; std::atomic<ULONGLONG> engineLoadAt{}, loadedAt{};
std::atomic<bool> freeLoads{false};   // LOADPACED (2026-11-29, sim): AC4 loads are not frame-bound (paced 4.8/8.3 s vs free 4.7/8.2 s); free-run only made the 3D-screen loading uneven. ini FreeLoads=1 = old
// LOADRECENTRE (2026-11-24, JJ: in the loading hologram "The main character is offset to the left. He should be in the middle"):
// the eyes keep the forward direction stored when gameplay was entered, so a load started while facing elsewhere shows Edward off to
// the side. Each load now re-centres on the current head direction. `aa ac4 loadrecentre on|off` (ini LoadRecentre, default on).
std::atomic<bool> loadRecentre{true};
// METARECENTRE (2026-11-27, JJ: "When I reset the view with the meta button, the character goes off to the left ... whereas the HUD
// stays centered"): the runtime's recentre re-placed the HUD / panels (openxr_runtime g_runtimeRecenters) but the eyes kept the OLD
// straight-ahead (yawRef, e.g. from a LOADRECENTRE taken with the head turned) - the new LOCAL space has the head at 0, so the world
// came out turned by that old yaw. Every runtime recentre now also takes a fresh straight-ahead from the next head sample.
bool meta_recentred() {
    static uint32_t seen = 0; const uint32_t n = vr::runtime_recenter_count();
    if (n == seen) return false;
    seen = n; BVR_LOG("[ac4 load] METARECENTRE: headset recentre -> eyes take the current head direction"); return true;
}
void forget_cams();   // AUDIT R3/R4 (defined after camsys_copy)
void* __fastcall startEv_h(void* c, void* e) {
    ++loadStarts; engineLoadAt = GetTickCount64(); forget_cams();
    if (loadRecentre.load() && !engineLoading.load()) { recentre = true; BVR_LOG("[ac4 load] LOADRECENTRE: hologram centred on the current head direction"); }
    vr::set_engine_loading(true);   // LOADBOXES v2
    if (!engineLoading.exchange(true)) { BVR_LOG("[ac4 load] StartLoadingEvent - %s", freeLoads.load() ? "game free-runs until EndLoadingEvent" : "paced (LOADPACED)"); if (freeLoads) vr::set_force_detach(true); }
    return startEvO(c, e);
}
// MENUS (port of ACBVR R11-R21, JJ 2026-11-21: "The map screen and the pause screen ... the HUD element for them is way too close to
// the camera and it's a bit skewed"): the game's own update condition per world. G = the worlds that ran without a pause for 2 s
// in gameplay, chosen ONCE after a load (STICKYG); a menu is up while a world of G reports paused (3 frames of hysteresis).
// The menu UI then goes on the runtime's MENU quad (further away, re-placed straight ahead when it opens: set_hud_menu_now).
std::atomic<int> menuSrc{0}; std::atomic<unsigned> pauseHoldMs{3000}; std::atomic<unsigned> msrcUpd{}, msrcSkip{};
SRWLOCK menuLock = SRWLOCK_INIT; void* mWorld[8]{}; bool mRan[8]{}, mPaused[8]{}; unsigned mCount{}; void* gWorlds[8]{}; unsigned gCount{};
std::atomic<bool> resetG{false}, menuNow{false}; unsigned pausedFrames{}, runFrames{};
// TITLEFLAT (2026-11-27, JJ: after "quit to the main menu" it "stays in a 3D environment" with the HUD split): the front-end world
// (seen PAUSED while a gameplay world ran, e.g. 1A0FD2D0) runs alone on the title screen; after 2 s STICKYG adopted it as gameplay and
// the hold came back. Such worlds are remembered (frontW) and never adopted; the hold needs a known gameplay world (gKnown).
void* frontW[8]{}; unsigned frontN{}; std::atomic<bool> gKnown{false}, titleFlat{true}, frontOnly{false};   // frontOnly: only front-end worlds ran last frame (TITLEFLAT v3)   // `aa ac4 titleflat on|off`
void* pWorld[8]{}; ULONGLONG pSince[8]{}, pLastRun[8]{}, pRunEnd[8]{}; unsigned pCount{};   // pLastRun: EARLYPAUSE
void menu_note(void* w, bool run) {
    AcquireSRWLockExclusive(&menuLock);
    unsigned i = 0; for (; i < mCount; ++i) if (mWorld[i] == w) break;
    if (i == mCount && mCount < 8) { mWorld[mCount] = w; mRan[mCount] = mPaused[mCount] = false; ++mCount; }
    if (i < 8) { if (run) mRan[i] = true; else mPaused[i] = true; }
    ReleaseSRWLockExclusive(&menuLock);
}
void* __fastcall endEv_h(void* c, void* e) {
    ++loadEnds; resetG = true;
    vr::set_engine_loading(false);   // LOADBOXES v2
    if (engineLoading.exchange(false)) { BVR_LOG("[ac4 load] EndLoadingEvent after %.1f s - paced again", (GetTickCount64() - engineLoadAt.load()) / 1000.0); vr::set_force_detach(false); loadedAt = GetTickCount64(); }
    return endEvO(c, e);
}
// Title / boot: no hold until the first load has finished (ACB "title = loadEnds == 0"; P0 crashed holding at the title).
std::atomic<bool> titleGate{true};
bool load_quiet() { return !engineLoading && (!titleGate || loadEnds.load() > 0) && GetTickCount64() - loadedAt.load() > 1000; }   // was 3000: JJ saw ~5 s flat after loads (2026-11-21)

// World set stability (ACB: pausing branches while worlds are being created/destroyed crashed a load).
SRWLOCK frameLock = SRWLOCK_INIT; void* frameWorlds[8]{}; unsigned frameWorldCount{}; void* stableSet[8]{}; unsigned stableCount{}; ULONGLONG stableSince{};
std::atomic<bool> branchesSafe{false}; std::atomic<unsigned> branchPauses{}, branchUnsafe{}, condCalls{};
std::atomic<unsigned> gameRunThisFrame{}, gamePausedThisFrame{};
std::atomic<void*> world{};
std::atomic<bool> holdFrame{}, holdAllowed{};
// FREEZE (2026-12-01, JJ: "a way of freezing the motion of the water so I could see exactly what's going on"): every gameplay frame is
// treated like the held frame for the CLOCK (no timer, step 0) and the update BRANCHES (paused) - never one without the other (ACB
// NaN bones) - while the eyes keep alternating and the head keeps working. Not during loads. `aa ac4 freeze on|off` (not saved).
std::atomic<bool> freezeWorld{false}, freezeNow{};
// REFLCULL (2026-12-01, JJ: "The most obvious thing is still the reflection pop when rolling the head"; trace level 29 vs rolled 39
// reflection draws at one spot): the planar reflection has its own culling job ("ReflectionsCulling" -> 0x916280 -> 0x915E90), which
// tests every object with 0x8B6470 against the reflection view's frustum (view+0x2BC, not built by 0x8ADA60) and skips it at
// 0x915F6C `test [ebp-0x1C], eax; je +9`. `aa ac4 reflcull off` = those 5 bytes -> `mov eax, [ebp-0x1C]; nop; nop` (every object
// goes into the reflection with the full pass mask: no pop, more draws); `on` = the game's bytes. Default on (as the game).
struct CullSite { uintptr_t at; unsigned char orig[5], all[5]; };
// site 1 = the "ReflectionsCulling" job loop (0x915E90); site 2 = the list-culling loop 0x8BAF60 (same visibility test 0x8B6470, a
// list of objects against any view - may serve the main view too: test switch, costs draws). FROZEN world, island (03:09): culling on
// level 31 vs rolled 49 reflection draws; site 1 off: level 64 vs rolled 45 -> a second stage still depends on the roll.
const CullSite kCullSites[2]{{0x915F6C, {0x85, 0x45, 0xE4, 0x74, 0x09}, {0x8B, 0x45, 0xE4, 0x90, 0x90}},
                             {0x8BB01A, {0x85, 0x45, 0xE4, 0x74, 0x0C}, {0x8B, 0x45, 0xE4, 0x90, 0x90}}};
bool cull_site_set(const CullSite& c, bool all) {
    unsigned char* p = reinterpret_cast<unsigned char*>(va(c.at)); unsigned char cur[5]{}; if (!read(p, cur, 5)) return false;
    if (memcmp(cur, c.orig, 5) && memcmp(cur, c.all, 5)) { BVR_LOG("[ac4 reflcull] bytes at %08X unexpected (%02X %02X %02X %02X %02X) - not patched", unsigned(c.at), cur[0], cur[1], cur[2], cur[3], cur[4]); return false; }
    DWORD old = 0; if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(p, all ? c.all : c.orig, 5); VirtualProtect(p, 5, old, &old); FlushInstructionCache(GetCurrentProcess(), p, 5); return true;
}
// REFLSIZE (2026-12-01): the pop on head roll = the visibility test 0x8B6470's SCREEN-SIZE cull: it projects the object's 8 box corners
// through view+0x410, takes the screen-aligned rectangle and culls when its area < (view+0x3FC)^2. A rolled reflection camera tilts
// every box on screen -> bigger rectangle -> small objects pass only while rolled (frozen counts 28 -> 46, only additions). Hooks on the
// reflection culling job loop 0x915E90(view, idx, list) and the list loop 0x8BAF60(begin, end, view, idx) scale view+0x3FC on the
// REFLECTION view only (learned from 0x915E90) by `aa ac4 reflsize <factor>` (0 = no size cull, 1 = the game; ini ReflSize, default 1).
// The game's own value is kept and re-learned whenever the game rewrites it (no save/restore race between worker threads).
std::atomic<float> reflSize{0.f};   /* REFLSIZE-1 HEADSET: "A was popping, B wasnt" -> default 0 */ std::atomic<uintptr_t> reflView{}; std::atomic<unsigned> reflSizeCalls{};
float reflSizeGame{-1.f}, reflSizeOurs{-1.f}; SRWLOCK reflSizeLock = SRWLOCK_INIT;
void refl_size_apply(uintptr_t view) {
    if (!view || view != reflView.load(std::memory_order_relaxed)) return;
    float* t = reinterpret_cast<float*>(view + 0x3FC); float cur = 0; if (!read(t, &cur, 4)) return;
    AcquireSRWLockExclusive(&reflSizeLock);
    if (cur != reflSizeOurs) reflSizeGame = cur;   // the game wrote a new value (or first time)
    const float want = reflSizeGame * reflSize.load(std::memory_order_relaxed);
    if (cur != want) { *t = want; } reflSizeOurs = want;
    ReleaseSRWLockExclusive(&reflSizeLock); ++reflSizeCalls;
}
using ReflJob_t = void(__stdcall*)(uintptr_t view, int idx, uintptr_t list); ReflJob_t reflJobO{};
void __stdcall refl_job_h(uintptr_t view, int idx, uintptr_t list) { if (view && reflView.load() != view) { reflView = view; BVR_LOG("[ac4 reflsize] reflection view %08X", unsigned(view)); } refl_size_apply(view); reflJobO(view, idx, list); }
using ListCull_t = void(__stdcall*)(uintptr_t b, uintptr_t e, uintptr_t view, int idx); ListCull_t listCullO{};
void __stdcall list_cull_h(uintptr_t b, uintptr_t e, uintptr_t view, int idx) { refl_size_apply(view); listCullO(b, e, view, idx); }
void refl_size_set(float f) { if (!std::isfinite(f)) return; f = std::clamp(f, 0.f, 1.f); reflSize = f; wchar_t t[16]; swprintf_s(t, L"%.2f", f); WritePrivateProfileStringW(L"AC4VR", L"ReflSize", t, settingsPath);
    BVR_LOG("[ac4 reflsize] factor %.2f (%s) | game threshold %.4f, reflection view %08X, applied %u", f, f >= 1.f ? "the game" : f <= 0.f ? "no size cull in the reflection" : "smaller objects kept", reflSizeGame, unsigned(reflView.load()), reflSizeCalls.load()); }
bool refl_cull_set(int mode) {   // 0 = the game, 1 = reflection loop off, 2 = both loops off
    const bool a = cull_site_set(kCullSites[0], mode >= 1), b = cull_site_set(kCullSites[1], mode >= 2);
    BVR_LOG("[ac4 reflcull] %s (sites %s/%s)", mode == 0 ? "on: the game's culling" : mode == 1 ? "OFF: every object into the water reflection" : "ALL OFF: reflection loop + list loop 0x8BAF60", a ? "ok" : "FAIL", b ? "ok" : "FAIL"); return a && b;
}
bool frameIsLeft{}, lastFrameLeft{}, lastUpdateHeld{};
// AFW (JJ 2026-11-23 "install AFW", port of ACBVR D13): no held frames, the world runs every frame, the eyes alternate L / R and
// the undrawn eye is rebuilt at Present from this frame's picture + depth (afw.cpp; one present = a whole pair).
bool afwFrame{}, afwLeftLast{}; std::atomic<unsigned> afwFrames{}; uint32_t afwSlot{};
// AFWSHADOW (JJ 2026-11-23: "AFW is working, but sun shadows are resolving at the incorrect depth") diagnostics:
//   afwPosePair: one head sample per L/R pair (as native) instead of one per frame;
//   afwHold:     AFW presentation but the native world hold (L held, R updates) = both eyes from one game moment.
// AFWSHADOW RESULT (JJ HEADSET 2026-11-23 23:16, run_afwshadow): only native (1) and pose-per-pair (4) had the shadows at the right
// depth -> one head sample per pair is the AFW default.
std::atomic<bool> afwPosePair{true}, afwHold{false};
// MENUSHAPE (JJ 2026-11-23: main menu logo + 3D "stretched horizontally ... I can tell by the bokeh"): the flat screen is shown 16:9
// (right for the UI, squeezed into the square picture), but the 3D was rendered for the square picture's own shape. Menu / title frames
// get a 16:9 projection: 1 = the camera's aspect field before the rebuild, 2 = the built projection's P00 after it. `aa ac4 menushape 0|1|2`.
std::atomic<int> menuShape{2}; const float menuAspect = 16.f / 9.f;   // mode 1 had no effect (aspect 0.933 on the frames it reached, LIVE 23:26)
float menuSavedAspect{}, menuSavedProj[16]{}; bool menuAspectWritten{}, menuProjWritten{}; std::atomic<unsigned> menuFrames{}, menuShaped{};
std::atomic<unsigned> timerCalls{}, timerSkips{}, holds{};
std::atomic<bool> load3d{true}; bool loadLeftLast{}; std::atomic<unsigned> load3dFrames{};
// LOADCAM (2026-11-24, JJ: "When spinning the camera in the loading screen during the hologram, why does everything seem to get
// smaller? Only happens in the loading screen"): LOAD3D pairs two consecutive free-running frames, so a turning game camera gives
// the two eyes different headings = a false convergence (scene looks small / near). The right frame of a load pair now reuses the
// left frame's game camera (the world still runs; only the camera is shared). `aa ac4 loadcam on|off` (ini LoadCam).
std::atomic<int> loadSynthLast{-1};   // LOADFOLLOW v2: last hook state; the loadafw command resets it (AUDIT 4)
std::atomic<bool> loadAfw{true};   // LOADAFW (2026-11-26, JJ: Edward's running limbs fuse strangely on loading screens = eyes from consecutive frames)
std::atomic<bool> loadCam{true}; bool loadFrame{}; alignas(16) float loadLeftMatrix[16]{}; float loadLeftFov{}; bool haveLoadLeft{}; alignas(16) float loadOwnMatrix[16]{}; float loadOwnFov{}; bool loadOwnSaved{}; std::atomic<unsigned> loadCamShared{};   // loadOwn*: the game's own camera, restored after the frame

// HELDRUN (2026-11-21, JJ B1 test D: birds / far people come back in the right eye only when the held frame UPDATES - "Test D
// worked"): census of the update branches by the condition's call site; `aa ac4 heldrun <n>` lets census entry n run on the held
// frame too (zero clock step, like the left frame's view of it), `aa ac4 heldrun off`; `aa ac4 branchlist` logs the census.
// Stepped by tools/Run-B2.ps1 with spoken numbers (JJ names the step that brings the birds back).
struct Site { uintptr_t ret; unsigned calls, held; };
SRWLOCK siteLock = SRWLOCK_INIT; Site sites[96]{}; unsigned siteCount{};
std::atomic<int> heldRunIdx{-1}; std::atomic<unsigned> heldRuns{};
int site_index(uintptr_t ret, bool held) {
    AcquireSRWLockShared(&siteLock); int i = -1; for (unsigned k = 0; k < siteCount; ++k) if (sites[k].ret == ret) { i = int(k); break; } ReleaseSRWLockShared(&siteLock);
    if (i < 0) { AcquireSRWLockExclusive(&siteLock); for (unsigned k = 0; k < siteCount; ++k) if (sites[k].ret == ret) i = int(k);
                 if (i < 0 && siteCount < 96) { sites[siteCount] = Site{ret, 0, 0}; i = int(siteCount++); } ReleaseSRWLockExclusive(&siteLock); }
    if (i >= 0) { InterlockedIncrement(reinterpret_cast<volatile LONG*>(&sites[i].calls)); if (held) InterlockedIncrement(reinterpret_cast<volatile LONG*>(&sites[i].held)); }
    return i;
}
void log_branches();
void log_sites() {
    log_branches();
    AcquireSRWLockShared(&siteLock);
    BVR_LOG("[ac4 branch] %u update-branch call sites (index: site, calls, held-frame pauses):", siteCount);
    for (unsigned k = 0; k < siteCount; ++k) BVR_LOG("[ac4 branch]   %2u: %08X  calls %u  held %u", k, unsigned(sites[k].ret), sites[k].calls, sites[k].held);
    ReleaseSRWLockShared(&siteLock);
}
// HELDBRANCH (B6, 2026-11-22): the nine branch nodes share ONE call site (0xA41F09, node function 0xA41EF0), so HELDRUN by
// site could not pick one. The node is known from the delegate it passes: stack arg 1 = node + 0xC0; its name = char* at node
// +0xB0. `aa ac4 heldbranch <name>[,<name>]` lets those branches run on the held frame; `aa ac4 heldbranch off`.
struct BranchStat { const char* name; unsigned calls, held, ranHeld; };
SRWLOCK brLock = SRWLOCK_INIT; BranchStat brStats[16]{}; unsigned brCount{};
SRWLOCK hbLock = SRWLOCK_INIT; char heldBranches[256]{}; std::atomic<bool> anyHeldBranch{false};
const char* branch_name_at(void* const* retSlot) {
    char* functor = nullptr; const char* nm = nullptr; char probe[2]{};
    if (!read(retSlot + 1, &functor, 4) || !functor || !read(functor - 0xC0 + 0xB0, &nm, 4) || !nm || !read(nm, probe, 1)) return nullptr;
    return nm;
}
bool branch_listed(const char* nm) {
    if (!nm || !anyHeldBranch.load(std::memory_order_relaxed)) return false;
    char n[64]{}; if (!read(nm, n, 63)) return false;
    AcquireSRWLockShared(&hbLock); bool hit = false; const char* p = heldBranches;
    while (*p) { const char* e = strchr(p, ','); const size_t len = e ? size_t(e - p) : strlen(p);
        if (len && ((p[len - 1] == '*' && !_strnicmp(n, p, len - 1)) || (strlen(n) == len && !_strnicmp(n, p, len)))) { hit = true; break; }
        if (!e) break; p = e + 1; }
    ReleaseSRWLockShared(&hbLock); return hit;
}
BranchStat* branch_stat(const char* nm) {
    if (!nm) return nullptr; AcquireSRWLockExclusive(&brLock); BranchStat* r = nullptr;
    for (unsigned i = 0; i < brCount; ++i) if (brStats[i].name == nm) { r = &brStats[i]; break; }
    if (!r && brCount < 16) { brStats[brCount] = BranchStat{nm, 0, 0, 0}; r = &brStats[brCount++]; }
    ReleaseSRWLockExclusive(&brLock); return r;
}
void log_branches() {
    AcquireSRWLockShared(&brLock); char n[64];
    BVR_LOG("[ac4 branch] %u named branches (name: calls, held-frame pauses, held-frame runs):", brCount);
    for (unsigned i = 0; i < brCount; ++i) { n[0] = 0; read(brStats[i].name, n, 63); n[63] = 0; BVR_LOG("[ac4 branch]   %-44s calls %u  held %u  ranHeld %u", n, brStats[i].calls, brStats[i].held, brStats[i].ranHeld); }
    ReleaseSRWLockShared(&brLock);
}
unsigned __fastcall cond_h(void* w) {
    ++condCalls; world = w;
    const uintptr_t site = uintptr_t(_ReturnAddress()) - base + 0x400000;
    const char* brName = site == 0xA41F09 ? branch_name_at(static_cast<void* const*>(_AddressOfReturnAddress())) : nullptr;
    BranchStat* bs = branch_stat(brName); if (bs) InterlockedIncrement(reinterpret_cast<volatile LONG*>(&bs->calls));
    { bool have = false; AcquireSRWLockShared(&frameLock); for (unsigned i = 0; i < frameWorldCount; ++i) if (frameWorlds[i] == w) { have = true; break; } ReleaseSRWLockShared(&frameLock);
      if (!have) { AcquireSRWLockExclusive(&frameLock); bool again = false; for (unsigned i = 0; i < frameWorldCount; ++i) if (frameWorlds[i] == w) again = true;
                   if (!again && frameWorldCount < 8) frameWorlds[frameWorldCount++] = w; ReleaseSRWLockExclusive(&frameLock); } }
    const unsigned run = condO(w) & 0xFF;
    if (menuSrc.load(std::memory_order_relaxed) && (holdFrame || freezeNow)) ++msrcSkip; else { menu_note(w, run != 0); if (menuSrc.load(std::memory_order_relaxed)) ++msrcUpd; }   // MENUSRC: the game's own answer on update frames only
    if (run) ++gameRunThisFrame; else ++gamePausedThisFrame;
    const bool hf = holdFrame || freezeNow;
    const int si = site_index(site, hf && pauseBranches && run && branchesSafe);
    if (hf && pauseBranches && run) {
        if (si >= 0 && si == heldRunIdx.load()) { ++heldRuns; return 1u; }   // HELDRUN: this branch also updates on the held frame
        if (branchesSafe && branch_listed(brName)) { ++heldRuns; if (bs) InterlockedIncrement(reinterpret_cast<volatile LONG*>(&bs->ranHeld)); return 1u; }   // HELDBRANCH
        if (bs && branchesSafe) InterlockedIncrement(reinterpret_cast<volatile LONG*>(&bs->held));
        if (branchesSafe) { ++branchPauses; return 0u; } ++branchUnsafe;
    }
    return run ? 1u : 0u;
}
void judge_world_stability() {
    void* set[8]{}; unsigned n = 0; AcquireSRWLockExclusive(&frameLock); n = frameWorldCount; memcpy(set, frameWorlds, sizeof(set)); frameWorldCount = 0; ReleaseSRWLockExclusive(&frameLock);
    if (!n) return;
    std::sort(set, set + n); const ULONGLONG now = GetTickCount64();
    if (n != stableCount || memcmp(set, stableSet, n * sizeof(void*))) {
        if (branchesSafe) BVR_LOG("[ac4 hold] world set changed (%u worlds, first %p): branch pause off for 2 s", n, set[0]);
        memcpy(stableSet, set, sizeof(set)); stableCount = n; stableSince = now; branchesSafe = false; return;
    }
    if (!branchesSafe && now - stableSince > 1000) { branchesSafe = true; BVR_LOG("[ac4 hold] %u worlds stable: held frames pause the update branches", n); }
}

// Event order trace for the first frames (P0 T1: does the timer run before this frame's SetCamera, on which threads?).
std::atomic<int> traceLeft{40};
void trace(const char* what, uintptr_t a = 0, uintptr_t b = 0) {
    if (traceLeft.load() <= 0) return; --traceLeft;
    BVR_LOG("[ac4 order] %-10s tid %5lu %08X %08X", what, GetCurrentThreadId(), unsigned(a), unsigned(b));
}

// SLOTFIX (B7, 2026-11-22; JJ "birds missing / frozen in the right eye"): the bulk renderer (birds) double-buffers on the game
// clock's frame counter (clock +0x2C): the update's writer 0x9178A0 fills slot counter&1 (and keeps it at +0x88), the per-view draw
// 0x91A580 reads slot ~counter&1 (or +0x88 when the world is paused). Our held frame still steps the clock, so the counter advanced
// EVERY frame: the update (right-eye frames only) always wrote the same slot and the right eye's draw read the other one, which
// nothing refreshed while the hold runs = missing / frozen birds. Other readers use the same rule (0x87E613, 0x8BF012).
// slot 2 (default): the counter advances once per PAIR and both eye frames see the same value (L = last R + 1, R = L): both draw the
// last update's slot and the update writes the other. slot 1: the counter counts only update frames (L keeps the last R value).
std::atomic<int> slotMode{2}; std::atomic<int> slotLog{0}; uint32_t slotLastR{}, slotL{}; bool slotPrevHeld{}, slotHaveR{};
std::atomic<unsigned> slotSets{};
uint32_t* clock_counter() { void* c = nullptr; if (!read(reinterpret_cast<void*>(va(kClockPtr)), &c, 4) || !c) return nullptr; return reinterpret_cast<uint32_t*>(static_cast<char*>(c) + 0x2C); }
void slot_log(const char* what) {
    if (slotLog.load() <= 0) return; uint32_t* p = clock_counter(); uint32_t v = 0; if (p) read(p, &v, 4);
    BVR_LOG("[ac4 slot] %-14s held %u counter %u", what, unsigned(holdFrame.load()), v); if (!strcmp(what, "present")) --slotLog;
}
void slot_after_timer() {
    uint32_t* p = clock_counter(); if (!p) return; uint32_t v = 0; if (!read(p, &v, 4)) return;
    const int m = slotMode.load(); const bool held = holdFrame.load();
    if (!m || !holdOn.load() || !(held || slotPrevHeld)) { slotHaveR = false; slotPrevHeld = held; return; }   // not holding: leave the game alone
    __try {
        if (held) {
            if (!slotHaveR) { slotLastR = v; slotHaveR = true; }
            const uint32_t want = m == 2 ? slotLastR + 1 : slotLastR;
            if (v != want) { *p = want; ++slotSets; } slotL = want;
        } else {   // the update (right-eye) frame right after a held frame
            const uint32_t want = m == 2 ? slotL : slotL + 1;
            if (v != want) { *p = want; ++slotSets; } slotLastR = want; slotHaveR = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    slotPrevHeld = held;
}
void parity_begin(bool left);
void eyepos_frame_start();   // EYEPOS (below)
// NOCAP (2026-11-26): the Steam exe's timer sleeps until a deadline 15.67 ms after the last tick (timer +0x70/+0x74, set from the
// ticks-per-ms global 0x4DD3E80 in modes 2/4, frame cap ~64 fps). JJ's own exe (rewritten 2023-11-15 by an unknown tool) had that cut
// to ~4 ms, so every pairs/s figure up to 0.1.1 was measured uncapped; players with the untouched Steam file were capped. The runtime
// owns pacing (VR_ESSENTIALS §4): clear the deadline after each tick so the next tick never sleeps. `aa ac4 nocap on|off` (ini NoCap).
std::atomic<bool> noCap{true}; std::atomic<unsigned> capClears{};
void nocap_after(void* self) {
    if (!noCap.load(std::memory_order_relaxed) || !self) return;
    __try { auto* d = reinterpret_cast<volatile uint32_t*>(static_cast<char*>(self) + 0x70); if (d[0] | d[1]) { d[0] = 0; d[1] = 0; ++capClears; } }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}
void __fastcall timer_h(void* self, void* edx) {
    ++timerCalls; trace("timer", uintptr_t(self));
    judge_world_stability();
    afwFrame = afw::on() && holdOn && holdAllowed && ready && wantNative && !failed;
    { // LOADFOLLOW v2 (2026-11-25, JJ: loading-screen Edward "low resolution": with AFW off the runtime still DLSS-captured each load frame
      // for the synth path, the synth refused, and the fallback captured the SAME frame again -> DLSS fallback 635 / pairs 0). The load synth
      // hook is now registered only while LOADAFW AND the panel AFW switch are on.
      const int want = (loadAfw.load(std::memory_order_relaxed) && (afw::on() || afw::load_always())) ? 1 : 0;   /* LOADALWAYS (JJ 2026-11-27 chose: rebuild load frames even with AFW off) */
      if (want != loadSynthLast) { loadSynthLast = want; vr::set_load_synth_hook(want ? &afw::synth_load : nullptr); } }
    if (afwFrame && !afwHold.load()) {
        holdFrame = false; lastUpdateHeld = false; frameIsLeft = !afwLeftLast; afwLeftLast = frameIsLeft; ++afwFrames;
        parity_begin(frameIsLeft); eyepos_frame_start(); timerO(self, edx); nocap_after(self); slot_after_timer(); return;
    }
    holdFrame = holdOn && !lastUpdateHeld && holdAllowed; lastUpdateHeld = holdFrame; frameIsLeft = holdFrame;
    // LOAD3D (ACB; JJ 2026-11-21: "the game should enter 3d as soon as clicking into a save"): between StartLoadingEvent and
    // EndLoadingEvent nothing is held (holding during loads crashed ACB) - frames alternate left / right and the runtime pairs
    // them (vr::set_load_stereo); the same through the short wait after EndLoadingEvent until the hold is allowed.
    if (!holdFrame) {
        const bool afterLoad = loadEnds.load() > 0 && GetTickCount64() - loadedAt.load() < 5000 && !holdAllowed && !(titleFlat.load() && frontOnly.load());   // TITLEFLAT v3: no 5 s of 3D on the title
        const bool l3 = load3d.load() && (engineLoading.load() || afterLoad) && ready && wantNative && !failed;
        frameIsLeft = l3 && !loadLeftLast; loadLeftLast = frameIsLeft; if (l3 && frameIsLeft) ++load3dFrames;
        loadFrame = l3;
    } else loadFrame = false;
    parity_begin(frameIsLeft);
    eyepos_frame_start();
    slot_log("timer start");
    freezeNow = freezeWorld.load() && holdAllowed.load() && !loadFrame && !engineLoading.load();
    if (holdFrame || freezeNow) {
        ++timerSkips;
        void* clock = nullptr; read(reinterpret_cast<void*>(va(kClockPtr)), &clock, 4);
        if (clock && zeroStep) reinterpret_cast<SetDelta_t>(va(kClockStep))(clock, nullptr, 0.f, 1);
        slot_log("after step(0)"); slot_after_timer(); slot_log("slot set");
        return;
    }
    timerO(self, edx); nocap_after(self);
    slot_log("after timer"); slot_after_timer(); slot_log("slot set");
}

// ---- pose ----
// CAMOFFSET (JJ 2026-11-23: "controls in the VR panel for adjusting the camera, offsetting it in 6 axes"): a rigid transform applied to
// the re-centred head + eye poses before the eyes are built: 0 sideways (m, + right), 1 up (m), 2 forward (m), 3 look up (deg),
// 4 turn right (deg), 5 tilt right (deg). Saved in ac4vr.ini CamOff0..5 (cm / deg).
std::atomic<float> camOff[6]{};
void quat_mul(const float a[4], const float b[4], float o[4]) {   // (x, y, z, w)
    o[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    o[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    o[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    o[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}
void offset_pose(vr::HeadPose& p) {
    float o[6]; bool any = false; for (int i = 0; i < 6; ++i) { o[i] = camOff[i].load(std::memory_order_relaxed); any |= o[i] != 0; }
    if (!any) return;
    const float d = 3.14159265f / 360.f;   // half-angle per degree
    const float qy[4] = {0, std::sin(-o[4] * d), 0, std::cos(-o[4] * d)};   // turn right = negative about +Y
    const float qx[4] = {std::sin(o[3] * d), 0, 0, std::cos(o[3] * d)};     // look up = positive about +X
    const float qz[4] = {0, 0, std::sin(-o[5] * d), std::cos(-o[5] * d)};   // tilt right = negative about +Z
    float t[4], r[4]; quat_mul(qy, qx, t); quat_mul(t, qz, r);
    // position: v' = r v r* + offset (forward = -Z)
    const float v[4] = {p.px, p.py, p.pz, 0}, rc[4] = {-r[0], -r[1], -r[2], r[3]}; float a[4], b[4]; quat_mul(r, v, a); quat_mul(a, rc, b);
    p.px = b[0] + o[0]; p.py = b[1] + o[1]; p.pz = b[2] - o[2];
    const float q[4] = {p.qx, p.qy, p.qz, p.qw}; float n[4]; quat_mul(r, q, n);
    p.qx = n[0]; p.qy = n[1]; p.qz = n[2]; p.qw = n[3];
}
vr::StereoPose pose{}; bool poseValid{}; uint32_t generation{};
// SAMECAM (2026-11-26, diagnostic for LANTERN: per-eye lantern light on NPCs at a distance, steady, resolves up close): both eyes take
// the head's POSITION (orientation and lens untouched; add `aa ac4 lens centred` for a fully identical camera). Same light in both eyes
// then = a per-eye decision from the eye's position; still different = tied to each eye's own frame. `aa ac4 samecam on|off`, not saved.
std::atomic<bool> sameCam{false};
// POSFREEZE (2026-12-03, JJ: near the ground "the ground texture ... moving around just a little bit"; CAMSTEADY: the game camera does not
// move = not the game). Test switch: the head POSITION is held where it was when switched on (each eye keeps its offset from the head);
// rotation stays live. Swim gone = head-position timing / tracking noise. `aa ac4 posfreeze on|off` (not saved).
std::atomic<bool> posFreeze{false}, posFreezeTake{false}; float pfHead[3]{};
void pos_freeze(vr::StereoPose& s) {
    if (!posFreeze.load(std::memory_order_relaxed)) return;
    if (posFreezeTake.exchange(false)) { pfHead[0] = s.head.px; pfHead[1] = s.head.py; pfHead[2] = s.head.pz; }
    const float dx = pfHead[0] - s.head.px, dy = pfHead[1] - s.head.py, dz = pfHead[2] - s.head.pz;
    s.head.px += dx; s.head.py += dy; s.head.pz += dz; for (auto& e : s.eyes) { e.px += dx; e.py += dy; e.pz += dz; }
}
void same_cam(vr::StereoPose& s) { if (!sameCam.load(std::memory_order_relaxed)) return; for (auto& e : s.eyes) { e.px = s.head.px; e.py = s.head.py; e.pz = s.head.pz; } }
SRWLOCK poseLock = SRWLOCK_INIT;
float yawRef{}, posRef[3]{};
void relative(vr::HeadPose& p) {
    float ay = std::sin(-yawRef * .5f), aw = std::cos(-yawRef * .5f), x = p.qx, y = p.qy, z = p.qz, w = p.qw;
    p.qw = aw * w - ay * y; p.qx = aw * x + ay * z; p.qy = aw * y + ay * w; p.qz = aw * z - ay * x;
    float c = std::cos(-yawRef), s = std::sin(-yawRef), dx = p.px - posRef[0], dz = p.pz - posRef[2];
    p.px = c * dx + s * dz; p.py -= posRef[1]; p.pz = -s * dx + c * dz;
}
struct V3 { float x, y, z; };
V3 add(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 mulv(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 norm(V3 a) { const float l = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); return l > 1e-6f ? mulv(a, 1 / l) : V3{0, 1, 0}; }
// CAMSTEADY (2026-12-03, JJ: Edward's "whole geometry ... very minutely trembling"; MVCHECK: Edward still within 0.1 px while the world
// behind jumps 1.2-1.9 px every few frames = the GAME camera turning about him - third-person look-at following his idle sway; in VR the game
// camera is the head's place in the world). One-euro filter (strong at rest, none when it really moves) on the game camera's heading and
// position used to build the EYES only (the game's own camera, aim and markers keep the raw one). `aa ac4 camsteady <min Hz> [beta]` (0 = off;
// try 1.0 2), ini CamSteady / CamSteadyBeta. Log "[ac4 camsteady]".
std::atomic<float> csMin{0.f}, csBeta{2.f}; std::atomic<unsigned> csFrames{}; std::atomic<float> csLastCorrDeg{0.f};
struct OneEuro { bool init = false; double x = 0, dx = 0; double step(double v, double dt, double minc, double beta, double dcut = 1.0) {
    if (!init || dt <= 0) { init = true; x = v; dx = 0; return x; }
    auto a = [&](double fc) { const double tau = 1.0 / (6.2831853 * fc); return 1.0 / (1.0 + tau / dt); };
    const double d = (v - x) / dt; dx += a(dcut) * (d - dx); const double fc = minc + beta * std::fabs(dx); x += a(fc) * (v - x); return x; } };
OneEuro csH, csX, csY, csZ; double csHRaw = 0, csHUnw = 0; bool csHave = false; LARGE_INTEGER csLast{}; float csRawLast[16]{}; float csOut[16]{};
const float* steady_camera(const float* g) {
    const float mc = csMin.load(std::memory_order_relaxed);
    if (mc <= 0.f) { csHave = false; csH.init = csX.init = csY.init = csZ.init = false; return g; }
    if (csHave && !memcmp(g, csRawLast, 64)) return csOut;   // same game camera (held frame / second eye) = same output
    LARGE_INTEGER now, fq; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&fq);
    const double dt = csHave ? std::clamp(double(now.QuadPart - csLast.QuadPart) / double(fq.QuadPart), 0.0, .25) : 0.0; csLast = now;
    const double h = std::atan2(g[5], g[4]);
    if (!csHave) { csHRaw = h; csHUnw = h; } else { double d = h - csHRaw; while (d > 3.14159265) d -= 6.2831853; while (d < -3.14159265) d += 6.2831853; csHUnw += d; csHRaw = h; }
    const double beta = csBeta.load();
    const double hf = csH.step(csHUnw, dt, mc, beta);
    const double px = csX.step(g[12], dt, mc, beta), py = csY.step(g[13], dt, mc, beta), pz = csZ.step(g[14], dt, mc, beta);
    const float r = float(hf - csHUnw), c = std::cos(r), sn = std::sin(r);
    memcpy(csOut, g, 64);
    for (int row = 0; row < 3; ++row) { const float x = g[row * 4], y = g[row * 4 + 1]; csOut[row * 4] = c * x - sn * y; csOut[row * 4 + 1] = sn * x + c * y; }
    csOut[12] = float(px); csOut[13] = float(py); csOut[14] = float(pz);
    memcpy(csRawLast, g, 64); csHave = true; ++csFrames; csLastCorrDeg = r * 57.2958f;
    return csOut;
}
// Game camera rows (right / forward / up / position, Z up, metres) + XR eye pose -> eye camera rows, same layout (ACB).
// STEADYHEAD (2026-11-26, JJ: on desync the camera "floats up into the sky looking down at your body ... it sort of jumps a couple of
// times"; no mod event in the log then): the level heading was the flattened FORWARD row, which shrinks to noise when the game camera
// looks nearly straight down/up -> the heading swings. Exact for a roll-free camera at any pitch: heading = fwd_h * cos(pitch) -
// up_h * sin(pitch) (sin(pitch) = fwd.z). Same result as before at ordinary pitches. `aa ac4 steadyhead on|off` (ini SteadyHead).
std::atomic<bool> steadyHead{true};
void eye_matrix(const float g[16], const vr::HeadPose& e, float units, float out[16]) {
    V3 f{g[4], g[5], 0};
    if (steadyHead.load(std::memory_order_relaxed)) { const float sp = std::clamp(g[6], -1.f, 1.f), cp = std::sqrt(std::max(0.f, 1 - sp * sp)); f = {g[4] * cp - g[8] * sp, g[5] * cp - g[9] * sp, 0}; }
    if (std::fabs(f.x) + std::fabs(f.y) < 1e-4f) f = {g[8], g[9], 0};
    f = norm(f); V3 u{0, 0, 1}; V3 r = cross(f, u);
    // MAPPITCH (2026-11-25, JJ: the map's 3D "appears to be looking up from the ground surface of the hologram up into the sky"): the map
    // camera looks straight down; the level-horizon rule flattened it. In menus the eyes keep the game camera's own tilt.
    // (MAPPITCH tried 2026-11-25: no change in the headset - the map camera itself looks up; reverted.)
    if (keepPitch && !bvr::aa::native::map_now()) { f = norm(V3{g[4], g[5], g[6]});   /* MAPLEVEL map only (JJ 2026-11-25: after the pause "as if keep level horizon") */   /* MAPLEVEL kept (JJ 01:11 "leave this camera view" = level) */   /* MAPLEVEL (2026-11-25, JJ: map 3D "looking straight across ... instead of looking up"): menus always level */ u = norm(V3{g[8], g[9], g[10]}); r = cross(f, u); }
    auto map = [&](float x, float y, float z) { return add(add(mulv(r, x), mulv(u, y)), mulv(f, -z)); };
    const float x = e.qx, y = e.qy, z = e.qz, w = e.qw;
    const V3 ex = map(1 - 2 * (y * y + z * z), 2 * (x * y + z * w), 2 * (x * z - y * w));
    const V3 ey = map(2 * (x * y - z * w), 1 - 2 * (x * x + z * z), 2 * (y * z + x * w));
    const V3 ez = map(2 * (x * z + y * w), 2 * (y * z - x * w), 1 - 2 * (x * x + y * y));
    const V3 fwd = mulv(ez, -1);
    const V3 pos = add(V3{g[12], g[13], g[14]}, mulv(map(e.px, e.py, e.pz), units));
    const float rows[16] = {ex.x, ex.y, ex.z, 0, fwd.x, fwd.y, fwd.z, 0, ey.x, ey.y, ey.z, 0, pos.x, pos.y, pos.z, 1};
    memcpy(out, rows, sizeof rows);
}
M view_lh(const float c[16]) {
    const V3 r{c[0], c[1], c[2]}, f{c[4], c[5], c[6]}, u{c[8], c[9], c[10]}, p{c[12], c[13], c[14]};
    auto dot = [](V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
    M v{}; const V3 axes[3] = {r, u, f};
    for (int j = 0; j < 3; ++j) { v.v[0][j] = (&axes[j].x)[0]; v.v[1][j] = (&axes[j].x)[1]; v.v[2][j] = (&axes[j].x)[2]; v.v[3][j] = -dot(p, axes[j]); }
    v.v[3][3] = 1; return v;
}
bool render_dims(unsigned& w, unsigned& h) { return bvr::acb::render_size(w, h); }

// ---- per-frame camera state (render thread) ----
int eyeNow{};                         // -1 L, +1 R, 0 flat: set at the frame's first SetCamera
bool frameStarted{};                  // first SetCamera of this frame seen
void* frameCam{};                     // the camera given the eye this frame
alignas(16) float gameMatrix[16]{}; float gameProj[16]{}; bool haveGame{};
alignas(16) float eyeCam[16]{}; M exactRH{}; bool havePatch{};
bool preSampled{}; int predEye{}; alignas(16) float predMat[16]{}; float predFov{}; std::atomic<unsigned> predOk{}, predBad{};   // MENUEYECAM v2
Camera current{}, renderedCamera{};
PresentSequence presentSequence;
std::atomic<int> renderEye{};
std::atomic<unsigned> completed{}, frames{}, stereoFrames{}, flatFrames{}, setCameraCalls{}, eyeCalls{}, otherCamCalls{};
std::atomic<ULONGLONG> lastPresent{};
std::atomic<void*> lastCam{}, lastRs{};

// SetCamera callers (P0 T1): which code hands the camera to the renderer, per frame.
struct Caller { uintptr_t ret; unsigned calls; DWORD tid; void* cam; }; Caller callers[16]{}; SRWLOCK callerLock = SRWLOCK_INIT;
void note_caller(uintptr_t ret, void* cam) {
    AcquireSRWLockExclusive(&callerLock); int i = 0; for (; i < 16 && callers[i].ret && callers[i].ret != ret; ++i) {}
    if (i < 16) { const bool fresh = !callers[i].ret; callers[i].ret = ret; ++callers[i].calls; callers[i].tid = GetCurrentThreadId(); callers[i].cam = cam;
        if (fresh) BVR_LOG("[ac4 camera] SetCamera caller %08X tid %lu camera %p", unsigned(ret - base + 0x400000), GetCurrentThreadId(), cam); }
    ReleaseSRWLockExclusive(&callerLock);
}
bool stereo_active() { return ready && wantNative && !failed && poseValid; }

// The frame's eye (first view rebuild 0x8AB3B0 of a frame, else the first SetCamera): sample the pose on L, put the eye
// transform + a symmetric fov enclosing the eye's lens into the camera BEFORE the engine rebuilds view, projection and frustum
// planes from them (ACB camUpdate design). After the rebuild the camera's projection (+0xF0) gets the exact off-centre lens and
// keeps it for the whole frame (ACB LENSHOLD); the game's transform / fov / projection go back after the Present.
float gameFov{}; float engineProj[16]{}; bool camWritten{}, viaSetup{}; float reflMap[4]{1, 0, 1, 0}; bool reflMapOk{};
struct Turn { float q[4]; float tanH, tanV; };   // eye-local turn (xyzw) + half tangents of the centred lens that encloses the eye
Turn turn_for(const float a[4]) {
    const float yaw = (a[0] + a[1]) * .5f, pitch = (a[2] + a[3]) * .5f;   // angles: left < 0 < right, down < 0 < up
    // XR eye space: +X right, +Y up, -Z forward. Turning right by yaw = rotation about +Y by -yaw; up by pitch = about +X by pitch.
    const float hy = -yaw * .5f, hp = pitch * .5f;
    const float qy[4] = {0, std::sin(hy), 0, std::cos(hy)}, qx[4] = {std::sin(hp), 0, 0, std::cos(hp)};
    Turn t{}; // q = qy * qx (pitch first in the eye frame, then yaw)
    t.q[3] = qy[3] * qx[3] - qy[0] * qx[0] - qy[1] * qx[1] - qy[2] * qx[2];
    t.q[0] = qy[3] * qx[0] + qy[0] * qx[3] + qy[1] * qx[2] - qy[2] * qx[1];
    t.q[1] = qy[3] * qx[1] - qy[0] * qx[2] + qy[1] * qx[3] + qy[2] * qx[0];
    t.q[2] = qy[3] * qx[2] + qy[0] * qx[1] - qy[1] * qx[0] + qy[2] * qx[3];
    // Enclose the four corner rays of the eye's frustum in the turned frame (rotate by the inverse turn).
    const float x = -t.q[0], y = -t.q[1], z = -t.q[2], w = t.q[3];
    const float m[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                           {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                           {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
    const float tx[2] = {std::tan(a[0]), std::tan(a[1])}, ty[2] = {std::tan(a[3]), std::tan(a[2])};
    for (float cx : tx) for (float cy : ty) {
        const float v[3] = {cx, cy, -1.f}; float r[3];
        for (int i = 0; i < 3; ++i) r[i] = m[i][0] * v[0] + m[i][1] * v[1] + m[i][2] * v[2];
        if (r[2] < -1e-4f) { t.tanH = std::fmax(t.tanH, std::fabs(r[0] / -r[2])); t.tanV = std::fmax(t.tanV, std::fabs(r[1] / -r[2])); }
    }
    return t;
}
vr::HeadPose turned_pose(const vr::HeadPose& e, const Turn& t) {
    vr::HeadPose o = e; const float ax = e.qx, ay = e.qy, az = e.qz, aw = e.qw, bx = t.q[0], by = t.q[1], bz = t.q[2], bw = t.q[3];
    o.qw = aw * bw - ax * bx - ay * by - az * bz; o.qx = aw * bx + ax * bw + ay * bz - az * by;
    o.qy = aw * by - ax * bz + ay * bw + az * bx; o.qz = aw * bz + ax * by - ay * bx + az * bw; return o;
}
// EYEPOS (2026-11-24, JJ: window reflections of clouds move "in the opposite direction as my head"). CBPROBE LIVE 02:32: the
// lighting passes get ONE camera position for both eyes (PS g_EyePosition c40 = VS g_EyeWorldPosition_Resolve c16 = the same
// value in left and right frames): the engine latches it from the camera before our per-eye write (first view setup), when the
// camera still holds the game / head pose. The deferred sun PS 2108434D reflects V = c40 - world into a world-space cube map,
// so the reflection stays as seen from that point = painted on the glass, sliding against the head. Fix: the eye's own position
// is written into the camera at the START of its frame (timer) and the camera-system write (update frames, CULLHEAD) uses this
// frame's eye position instead of the head centre. `aa ac4 eyepos on|off` (ini EyePos, default on). Verify: cbprobe c40 per eye.
std::atomic<bool> eyePos{true}; std::atomic<unsigned> eyePosWrites{}, eyePosSys{};
Turn frameTurn{}; float frameTanV{}, frameAspect{1}; float frameTh{}, frameTv{};   // MENUSHIFT: half tangents the engine rendered this eye frame with
// CULLHEAD (JJ 2026-11-21: "a lot of visible culling left, right, up and down of the camera centre"): the engine culls in
// its update with the camera the camera system just wrote (narrow game fov, head-free) - before our eye camera exists. As in
// ACB (setTransform_h cull), that one write gets the HEAD pose and a fov enclosing both eyes; the game's own matrix and fov
// are recorded here and used to build the eyes. Call-site rewrite of 0x413EBD (the copy function itself is shared).
void* sysCam{}; alignas(16) float sysMatrix[16]{}; float sysFov{}; bool haveSys{};
std::atomic<bool> menuCullOff{true};   // MENUCULL
std::atomic<int> cullAimMs{0};   /* 2026-12-05 AIMLIGHT: 400 made lighting/haze/shadows change on every aim press (JJ); INHERIT covers the aim-start jump */ std::atomic<ULONGLONG> cullAimEdge{0}; std::atomic<bool> cullAimLt{false}; std::atomic<unsigned> cullAimSkips{};   /* CULLAIM (2026-12-04, JJ: jump at aim start; cull off test = no jump): the aim camera initialises from the camera object CULLHEAD fills with the head -> no head there for cullAimMs after the LT press */
std::atomic<bool> cullUnturn{true}; const float* ha_unturn(const float* m, float* tmp);   /* v19 CULLUNTURN (`aa ac4 cullunturn on|off`) */
std::atomic<bool> cullHead{true}; std::atomic<float> cullScale{1.3f}; std::atomic<unsigned> cullWrites{}, sysWrites{};   // cullScale 1.1 -> 1.3 (2026-11-23, JJ: T-poses "out of the periphery of my right eye"; turned eyes show corners past the 1.1 margin)
using MatCopy_t = void(__fastcall*)(void* dst, void* edx, const float* src);
float wide_fov_for(void* cam) {
    float h = 0, v = 0; for (int e = 0; e < 2; ++e) { const float* a = pose.angles[e];
        h = std::fmax(h, std::fmax(-std::tan(a[0]), std::tan(a[1]))); v = std::fmax(v, std::fmax(std::tan(a[2]), -std::tan(a[3]))); }
    unsigned w{}, hh{}; float aspect = 1; if (render_dims(w, hh) && hh) aspect = float(w) / hh;
    return 2 * std::atan(std::fmax(v, h / aspect) * cullScale.load());
}
// CULLPROJ (2026-11-24, TPOSE2 / TURNMARGIN / FOVLATE LIVE: shifted + centred lens fix the right-edge T-poses, the angled lens +10 %
// half fixes them, a wide fov FIELD does nothing): a reader combines the head pose with the camera's STORED projection (+0xF0, left
// over from the last eye frame = the angled eye's narrow centred lens), missing the turn at the outer edge. At the camera-system write
// (the update's camera) the stored projection also gets a centred lens of the wide fov; every eye frame rebuilds its own afterwards.
std::atomic<bool> cullProj{false}; std::atomic<unsigned> cullProjWrites{};
void widen_stored_projection(void* cam, float wideFov) {
    float p[16]; if (!read(static_cast<char*>(cam) + kCamProj, p, 64) || p[0] == 0 || p[5] == 0) return;
    const float t = std::tan(wideFov * .5f); if (!(t > 0)) return;
    const float n11 = (p[5] < 0 ? -1.f : 1.f) / t, k = n11 / p[5];
    if (!(k > 0 && k < 1.f)) return;   // only ever widen
    p[0] *= k; p[5] = n11; p[8] = 0; p[9] = 0;   // centred: no lens shift, no jitter
    memcpy(static_cast<char*>(cam) + kCamProj, p, 64);
    if (cullProjWrites.fetch_add(1) < 2) BVR_LOG("[ac4 cull] CULLPROJ: stored projection widened x%.3f (P11 %.4f) at the camera-system write", 1.f / k, n11);
}
void eyepos_frame_start() {
    if (!eyePos.load(std::memory_order_relaxed) || !stereo_active() || !haveGame) return;
    void* cam = lastCam.load(); if (!cam) return;
    const int e = frameIsLeft ? 0 : 1;
    alignas(16) float em[16]; eye_matrix(gameMatrix, pose.eyes[e], worldScale.load(), em);
    float* c = static_cast<float*>(cam); __try { c[12] = em[12]; c[13] = em[13]; c[14] = em[14]; ++eyePosWrites; } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
std::atomic<bool> sysHeadWritten{false};   // AUDIT R4
// AUDIT R3/R4 (2026-11-25 audit): kept engine camera pointers are forgotten at every load start (a load can free them; the next write
// would land in freed heap - SKVR TRAVELSAFE). They are learned again from the game's own next call.
void forget_cams() { lastCam = nullptr; sysCam = nullptr; haveSys = false; sysHeadWritten = false; BVR_LOG("[ac4 load] camera pointers forgotten (load start)"); }
// CULLHOLD (2026-12-03, JJ: "a minute amount of wobble" on Edward; A/B head feed (CULLHEAD) on/off: off = "better shadows in his
// clothing" but the shadows are missing when he looks round = the sun shadow fit uses this camera). The fit re-ran with every small head
// movement and, through EYEPOS, from the LEFT and RIGHT eye position on alternate frames (6 cm apart). CULLHOLD gives the camera-system
// write a HELD head orientation, re-taken only when the live head is more than `cullhold <deg>` away (the 1.3 fov margin covers the slack),
// and with `cullholdpos 1` the head CENTRE instead of the frame's eye position. `aa ac4 cullhold <deg>` (0 = off, ini CullHold),
// `aa ac4 cullholdpos 0|1` (ini CullHoldPos).
std::atomic<float> cullHoldDeg{0.f}; std::atomic<int> cullHoldPos{0}; float chQ[4]{0, 0, 0, 1}; bool chHave = false; std::atomic<unsigned> chRetakes{}, chHeld{};
vr::HeadPose cull_head() {
    vr::HeadPose h = pose.head; const float deg = cullHoldDeg.load(std::memory_order_relaxed);
    if (deg <= 0.f) { chHave = false; return h; }
    const float d = std::fabs(h.qx * chQ[0] + h.qy * chQ[1] + h.qz * chQ[2] + h.qw * chQ[3]);
    const float ang = 2.f * std::acos(std::clamp(d, 0.f, 1.f)) * 57.2958f;
    if (!chHave || ang > deg) { chQ[0] = h.qx; chQ[1] = h.qy; chQ[2] = h.qz; chQ[3] = h.qw; chHave = true; ++chRetakes; } else ++chHeld;
    h.qx = chQ[0]; h.qy = chQ[1]; h.qz = chQ[2]; h.qw = chQ[3]; return h;
}
void __fastcall camsys_copy(void* cam, void* edx, const float* m) {
    auto copy = reinterpret_cast<MatCopy_t>(va(kMatCopy));
    ++sysWrites;
    if (!cam || !m) { copy(cam, edx, m); return; }
    sysCam = cam; memcpy(sysMatrix, m, 64); read(static_cast<char*>(cam) + kCamFov, &sysFov, 4); haveSys = true;
    // MENUCULL (2026-11-25, JJ: pause "resume simulation" line tilts / moves with the head; live `aa ac4 cull off` fixed it - the game
    // swings that line by the camera system's pose, which CULLHEAD fills with the head): no head pose in the camera system while a menu
    // is up (the world is paused). `aa ac4 menucull off` = old.
    const bool aimStarting = cullAimMs.load(std::memory_order_relaxed) > 0 && cullAimLt.load(std::memory_order_relaxed) && GetTickCount64() - cullAimEdge.load(std::memory_order_relaxed) < ULONGLONG(cullAimMs.load(std::memory_order_relaxed));
    if (aimStarting) ++cullAimSkips;
    if (cullHead && !aimStarting && stereo_active() && sysFov > .1f && sysFov < 3.f && !(menuCullOff.load(std::memory_order_relaxed) && bvr::aa::native::menu_now())) {
        alignas(16) float mu[16]; const float* mc = cullUnturn.load(std::memory_order_relaxed) ? ha_unturn(m, mu) : m;   /* v19 CULLUNTURN */
        alignas(16) float head[16]; eye_matrix(mc, cull_head(), worldScale.load(), head);
        if (eyePos.load(std::memory_order_relaxed) && cullHoldPos.load(std::memory_order_relaxed) == 0) { alignas(16) float em[16]; eye_matrix(mc, pose.eyes[frameIsLeft ? 0 : 1], worldScale.load(), em); head[12] = em[12]; head[13] = em[13]; head[14] = em[14]; ++eyePosSys; }
        const float wide = std::fmax(sysFov, wide_fov_for(cam));
        memcpy(static_cast<char*>(cam) + kCamFov, &wide, 4); ++cullWrites; sysHeadWritten = true;
        copy(cam, edx, head); if (cullProj.load()) widen_stored_projection(cam, wide); return;
    }
    copy(cam, edx, m);
}
// HEADSTICK (2026-12-03, JJ: head aim - "keep the target reticle centred and move the camera as we look left and right ... because the
// character also moves with the camera"; HEADAIM rig: the only live camera-getter caller (0x506017) moved our mark, not the character).
// While the pistol reticle is up: the head's yaw (relative to the straight-ahead) and its pitch minus the game camera's pitch drive the
// RIGHT STICK (added to the player's), so the GAME camera - and Edward with it - turns to where the head looks; each frame the game camera's
// heading change is added to the head's straight-ahead (yawRef), so the view does not turn twice and the camera converges on the gaze
// (release: the camera stays turned = new forward). The eyes keep a level horizon, so camera pitch never shows. `aa ac4 headstick on|off`
// (ini HeadStick, default off until JJ's verdict), `headstick gain <g>` (full stick at 1/g rad), `headstick sign <x> <y> <c>` (live sign
// checks), `headstick dz <0..0.4>` (jump past the game's stick dead zone), `headstick status`.
std::atomic<bool> headStick{false}; std::atomic<int> hdOn{0}; /* HEADDIRECT: 1 = write the found camera angle(s) instead of the stick */ std::atomic<float> hsGain{2.5f}, hsSignX{1.f}, hsSignY{1.f}, hsSignC{1.f}, hsDz{.24f};
std::atomic<float> hsYawErr{0.f}, hsPitchErr{0.f}; std::atomic<bool> hsActive{false}; std::atomic<unsigned> hsFrames{}, hsInjected{}; std::atomic<float> hsCompSum{0.f};
void head_direct_write(); /* HEADDIRECT (defined with the pad route) */ float hsPrevHeading = 0; bool hsHavePrev = false; std::atomic<float> hsTau{.045f}; float hsFy = 0, hsFp = 0; ULONGLONG hsLastMs = 0; bool hsFilt = false;   // Head_Aim_Guide §7: time-based tremor filter
float wrap_pi(float a) { while (a > 3.14159265f) a -= 6.2831853f; while (a < -3.14159265f) a += 6.2831853f; return a; }
// frame start, before the head sample is made relative: compensate the camera's turn, then measure the errors
void head_stick_pre() {
    if (!haveGame) { hsHavePrev = false; return; }
    const float heading = std::atan2(gameMatrix[5], gameMatrix[4]);
    const bool on = (headStick.load(std::memory_order_relaxed) || hdOn.load(std::memory_order_relaxed)) && stereo_active() && !menuNow.load() && !engineLoading.load() && bvr::ac4::fx::aim_seen(250);
    if (on && hsHavePrev) { const float d = wrap_pi(heading - hsPrevHeading); if (std::fabs(d) < .5f) { yawRef = wrap_pi(yawRef + hsSignC.load() * d); hsCompSum = hsCompSum.load() + d; } }
    hsPrevHeading = heading; hsHavePrev = true;
    if (!on) hsActive = false;
}
void head_stick_post(const vr::HeadPose& h) {   // h already relative to the straight-ahead
    if (!(headStick.load(std::memory_order_relaxed) || hdOn.load(std::memory_order_relaxed)) || !haveGame || !stereo_active() || menuNow.load() || engineLoading.load() || !bvr::ac4::fx::aim_seen(250)) { hsActive = false; hsFilt = false; return; }
    const float yaw = std::atan2(2 * (h.qx * h.qz + h.qw * h.qy), 1 - 2 * (h.qx * h.qx + h.qy * h.qy));
    const float pitch = std::asin(std::clamp(2 * (h.qx * h.qw - h.qy * h.qz), -1.f, 1.f));
    const float gp = std::asin(std::clamp(gameMatrix[6], -1.f, 1.f));
    const ULONGLONG now = GetTickCount64(); const float dt = std::clamp((now - hsLastMs) / 1000.f, 0.f, .25f); hsLastMs = now;
    const float ey = yaw, ep = pitch - gp, tau = hsTau.load();
    if (!hsFilt || tau < .001f) { hsFy = ey; hsFp = ep; hsFilt = true; }
    else if (dt > 0.f) { const float k = 1.f - std::exp(-dt / tau); hsFy += (ey - hsFy) * k; hsFp += (ep - hsFp) * k; }
    hsYawErr = hsFy; hsPitchErr = hsFp; hsActive = true; ++hsFrames;
}
void head_stick_apply(void* st, DWORD* packet) {
    if (!hsActive.load(std::memory_order_relaxed) || hdOn.load(std::memory_order_relaxed)) return;
    int16_t* rx = reinterpret_cast<int16_t*>(static_cast<char*>(st) + 4 + 8); int16_t* ry = rx + 1;
    const float g = hsGain.load(), dz = hsDz.load();
    auto shape = [&](float v) { v = std::clamp(v, -1.f, 1.f); const float a = std::fabs(v); if (a < .02f) return 0.f; return (v < 0 ? -1.f : 1.f) * (dz + a * (1.f - dz)); };
    const float x = shape(-hsSignX.load() * g * hsYawErr.load()), y = shape(hsSignY.load() * g * hsPitchErr.load());
    if (x == 0.f && y == 0.f) return;
    const int nx = std::clamp(int(*rx) + int(x * 32767.f), -32768, 32767), ny = std::clamp(int(*ry) + int(y * 32767.f), -32768, 32767);
    *rx = int16_t(nx); *ry = int16_t(ny);
    static DWORD bump = 0; *packet += (++bump) << 20;   // a changed stick must look like a new packet
    ++hsInjected;
}
// HEADCAM moved to a RELOADABLE plugin (2026-12-03, JJ: "You need me to close the game every time you see the result of your last fix").
// ac4vr_headaim.dll in the game folder is copied to %LOCALAPPDATA%\AC4VR\ha\ and loaded; when the game-folder file changes (checked once a
// second on the game thread) or on `aa ac4 headcam reload`, the plugin is swapped under an exclusive lock. The plugin owns every headcam
// switch and its state; the host keeps the two unlock-call thunks (0x410108 copy, 0x410661 compute) and the view hook.
#include "game/ac4/headaim_api.h"
SRWLOCK haLock = SRWLOCK_INIT; HMODULE haMod = nullptr; HaPlugin haPlug{}; FILETIME haStamp{}; ULONGLONG haCheckMs = 0; unsigned haLoads = 0;
std::atomic<int> haPadLt{-1}; std::atomic<ULONGLONG> haPadLtMs{0};   // v16 RELTRIG: written by pad_slot_h (the game's own pad reads)
int ha_pad_lt(unsigned* age) { const int v = haPadLt.load(); if (age) *age = unsigned(std::min<ULONGLONG>(GetTickCount64() - haPadLtMs.load(), 0xFFFFFFFFull)); return v; }
HaHost haHost{};
bool ha_head(float* q, float* p) { vr::HeadPose h; AcquireSRWLockShared(&poseLock); h = pose.head; ReleaseSRWLockShared(&poseLock);
    q[0] = h.qx; q[1] = h.qy; q[2] = h.qz; q[3] = h.qw; p[0] = h.px; p[1] = h.py; p[2] = h.pz; return poseValid; }
bool ha_aim_seen(unsigned ms) { return bvr::ac4::fx::aim_seen(ms); }
bool ha_stereo() { return stereo_active(); }
bool ha_have_game() { return haveGame; }
bool ha_menu() { return menuNow.load(); }
bool ha_loading() { return engineLoading.load(); }
void ha_log(const char* m) { BVR_LOG("%s", m); }
void ha_path(wchar_t* out, size_t n, bool src) {
    if (src) { GetModuleFileNameW(nullptr, out, DWORD(n)); wchar_t* sl = wcsrchr(out, L'\\'); if (sl) *(sl + 1) = 0; wcscat_s(out, n, L"ac4vr_headaim.dll"); }
    else { swprintf_s(out, n, L"%s\\ha", bvr::log::data_dir()); CreateDirectoryW(out, nullptr); } }
bool ha_load(const char* why) {   // caller holds haLock exclusively (or init)
    wchar_t src[MAX_PATH], dir[MAX_PATH], dst[MAX_PATH]; ha_path(src, MAX_PATH, true); ha_path(dir, MAX_PATH, false);
    WIN32_FILE_ATTRIBUTE_DATA fa{}; if (!GetFileAttributesExW(src, GetFileExInfoStandard, &fa)) { BVR_LOG("[ac4 headaim-plugin] %s: ac4vr_headaim.dll not found next to the game", why); return false; }
    if (haPlug.shutdown) haPlug.shutdown(); haPlug = HaPlugin{}; if (haMod) { FreeLibrary(haMod); haMod = nullptr; }
    swprintf_s(dst, L"%s\\ha_%u_%llu.dll", dir, ++haLoads, (unsigned long long)GetTickCount64());
    if (!CopyFileW(src, dst, FALSE)) { BVR_LOG("[ac4 headaim-plugin] %s: copy failed (%lu)", why, GetLastError()); return false; }
    haStamp = fa.ftLastWriteTime; haMod = LoadLibraryW(dst);
    auto init = haMod ? reinterpret_cast<HaInit_t>(GetProcAddress(haMod, "ha_init")) : nullptr;
    HaPlugin pl{}; const bool ok = init && init(&haHost, &pl) && pl.version == HA_VERSION;
    if (ok) haPlug = pl; else if (haMod) { FreeLibrary(haMod); haMod = nullptr; }
    BVR_LOG("[ac4 headaim-plugin] %s: load %u %s", why, haLoads, ok ? "OK" : "FAILED (init / version)"); return ok; }
void ha_check_reload();
void ha_init_host() {
    haHost.version = HA_VERSION; haHost.head = ha_head; haHost.aim_seen = ha_aim_seen; haHost.stereo_active = ha_stereo; haHost.have_game = ha_have_game;
    haHost.menu_now = ha_menu; haHost.engine_loading = ha_loading; haHost.log = ha_log; haHost.game_matrix = gameMatrix; haHost.yaw_ref = &yawRef;
    haHost.settings = settingsPath; haHost.pad_lt = ha_pad_lt;
    AcquireSRWLockExclusive(&haLock); ha_load("start"); ReleaseSRWLockExclusive(&haLock);
    CreateThread(nullptr, 0, [](LPVOID) -> DWORD { for (;;) { Sleep(1000); ha_check_reload(); } }, nullptr, 0, nullptr); }   // own watcher thread (never under the game's camera lock)
void ha_check_reload() {   // watcher thread, once a second: a newer plugin in the game folder is loaded
    wchar_t src[MAX_PATH]; ha_path(src, MAX_PATH, true); WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(src, GetFileExInfoStandard, &fa) || CompareFileTime(&fa.ftLastWriteTime, &haStamp) == 0) return;
    Sleep(200);   // let the copy finish
    AcquireSRWLockExclusive(&haLock); ha_load("file changed"); ReleaseSRWLockExclusive(&haLock); }
float haOut[16];
const float* headcam_view(const float* g) {   // render thread
    AcquireSRWLockShared(&haLock); const float* r = haPlug.view ? haPlug.view(g) : g; if (r != g) { memcpy(haOut, r, 64); r = haOut; } ReleaseSRWLockShared(&haLock); return r; }
// v19 CULLUNTURN: the game camera with our head-aim turn taken out (any thread; plugin v2), for the culling writes that add the head again.
const float* ha_unturn(const float* m, float* tmp) { AcquireSRWLockShared(&haLock); const bool ok = haPlug.unturn && haPlug.unturn(m, tmp); ReleaseSRWLockShared(&haLock); return ok ? tmp : m; }
uintptr_t hc3Unlock = 0;
void ha_on_pad(int lt) { AcquireSRWLockShared(&haLock); if (haPlug.on_pad) haPlug.on_pad(lt); ReleaseSRWLockShared(&haLock); }
void __stdcall hc3_site(float* cs, int site) { AcquireSRWLockShared(&haLock); if (haPlug.on_write) haPlug.on_write(cs, site); ReleaseSRWLockShared(&haLock); }
__declspec(naked) void hc3_thunk_copy() {
    __asm {
        pushad
        pushfd
        push 1
        push esi
        call hc3_site
        popfd
        popad
        jmp dword ptr [hc3Unlock]
    }
}
__declspec(naked) void hc3_thunk() {
    __asm {
        pushad
        pushfd
        push 2
        push esi
        call hc3_site
        popfd
        popad
        jmp dword ptr [hc3Unlock]
    }
}
bool patch_call(uintptr_t site, void* target);   // defined below
// HEADAIM (2026-12-02, JJ: "head aiming, so when holding the trigger, the target reticle moves with your head movement, and then that's
// where it fires"). STATIC (Ghidra): 0x40BD20(this = camera system, out pos +0x10, out target +0x20, out fov +0x34) is the camera system's
// position / look-at getter; 7 call sites (0x718D09 = the culling job, CULLFRUST's). Census + steer, ACU CROWDVIEW recipe: each other site's
// rel32 is re-pointed at its own wrapper that counts calls (all / while the pistol reticle is up) and, for sites in the live mask, returns the
// target turned by the head (target - pos expressed in the head-free camera's axes, rebuilt on the head's axes) while aiming (mode 1) or
// always (mode 2, test). `aa ac4 headaim 0|1|2`, `aa ac4 headaim mask <hex>`, `aa ac4 headaim status`. Not saved (test rig).
constexpr uintptr_t kCamGet = 0x40BD20;
constexpr uintptr_t kCamGetSites[6] = {0x45E954, 0x10DC947, 0x10E5F2F, 0x13AA647, 0x506017, 0x1062202};
std::atomic<unsigned> haCalls[6]{}, haAimCalls[6]{}, haSteered[6]{}; std::atomic<uintptr_t> haSelf[6]{}; std::atomic<unsigned> haMask{0}; std::atomic<int> haMode{1}; bool haPatched[6]{};
using CamGet_t = void(__fastcall*)(void* self, void* edx, float* pos, float* tgt, float* fov);
void head_steer(const float* pos, float* tgt) {
    if (!haveGame || !stereo_active()) return;
    alignas(16) float h[16]; eye_matrix(gameMatrix, pose.head, worldScale.load(), h);
    float g[9], e[9];
    for (int r = 0; r < 3; ++r) { const float* gr = gameMatrix + r * 4; const float* hr = h + r * 4;
        const float gl = std::sqrt(gr[0] * gr[0] + gr[1] * gr[1] + gr[2] * gr[2]), hl = std::sqrt(hr[0] * hr[0] + hr[1] * hr[1] + hr[2] * hr[2]);
        if (!(gl > 1e-6f && hl > 1e-6f)) return; for (int k = 0; k < 3; ++k) { g[r * 3 + k] = gr[k] / gl; e[r * 3 + k] = hr[k] / hl; } }
    const float v[3] = {tgt[0] - pos[0], tgt[1] - pos[1], tgt[2] - pos[2]};
    float c[3]; for (int r = 0; r < 3; ++r) c[r] = v[0] * g[r * 3] + v[1] * g[r * 3 + 1] + v[2] * g[r * 3 + 2];
    float o[3]; for (int k = 0; k < 3; ++k) o[k] = pos[k] + c[0] * e[k] + c[1] * e[3 + k] + c[2] * e[6 + k];
    if (std::isfinite(o[0] + o[1] + o[2])) { tgt[0] = o[0]; tgt[1] = o[1]; tgt[2] = o[2]; }
}
template <int K> void __fastcall camget_site(void* self, void* edx, float* pos, float* tgt, float* fov) {
    reinterpret_cast<CamGet_t>(va(kCamGet))(self, edx, pos, tgt, fov);
    ++haCalls[K]; haSelf[K].store(uintptr_t(self), std::memory_order_relaxed); const bool aiming = bvr::ac4::fx::aim_seen(250); if (aiming) ++haAimCalls[K];
    const int mode = haMode.load(std::memory_order_relaxed);
    if (!pos || !tgt || !(haMask.load(std::memory_order_relaxed) >> K & 1) || !mode || (mode == 1 && !aiming) || bvr::aa::native::menu_now()) return;
    __try { head_steer(pos, tgt); ++haSteered[K]; } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
void* const kCamGetThunks[6] = {reinterpret_cast<void*>(&camget_site<0>), reinterpret_cast<void*>(&camget_site<1>), reinterpret_cast<void*>(&camget_site<2>),
                                reinterpret_cast<void*>(&camget_site<3>), reinterpret_cast<void*>(&camget_site<4>), reinterpret_cast<void*>(&camget_site<5>)};
void headaim_install() {
    for (int k = 0; k < 6; ++k) { const uintptr_t site = va(kCamGetSites[k]); int32_t rel = 0; unsigned char op = 0; read(reinterpret_cast<void*>(site), &op, 1); read(reinterpret_cast<void*>(site + 1), &rel, 4);
        haPatched[k] = op == 0xE8 && site + 5 + rel == va(kCamGet) && patch_call(site, kCamGetThunks[k]);
        BVR_LOG("[ac4 headaim] camera getter call site %d at %08X: %s", k, unsigned(kCamGetSites[k]), haPatched[k] ? "re-pointed (counting)" : "MISMATCH - left alone"); }
}
// FINDCAM (2026-12-03, JJ: stick-driven head aim lags or "stops all of a sudden, like it's moving on a grid" - the game's stick curve).
// Find the game's own camera angle: `aa ac4 findcam 1` snapshots private read-write memory within +-8 MB of the known camera objects
// (camera systems seen by the getter, the render camera); JJ turns the camera with the STICK; `findcam 2` keeps every float that changed by
// exactly the camera's heading change (radians or degrees, either sign, wrapped) - and separately by the pitch change; `findcam 3` after
// another turn keeps those that match again and logs them. HEADDIRECT: `aa ac4 headdirect yaw <hex addr> <0 rad|1 deg> <sign>` /
// `pitch ...` / `on|off`: while the reticle is up, each pair adds the head's remaining yaw / pitch error straight into that value (the
// camera's turn joins the straight-ahead as with HEADSTICK, so the error falls to ~0 the next pair). Cut-out: if 30 deg have been written
// but the camera turned less than half of that, the writer switches itself off and logs it.
struct FcRegion { uintptr_t base; size_t size; unsigned char* snap; };
std::vector<FcRegion> fcRegions; struct FcCand { uintptr_t a; uint8_t kind, axis; int8_t sign; float last; }; std::vector<FcCand> fcCands;
float fcH = 0, fcP = 0; int fcStep = 0;
float wrapd(float a, float per) { while (a > per * .5f) a -= per; while (a < -per * .5f) a += per; return a; }
void fc_free() { for (auto& r : fcRegions) if (r.snap) VirtualFree(r.snap, 0, MEM_RELEASE); fcRegions.clear(); }
void fc_add_window(uintptr_t center) {
    if (!center) return; const uintptr_t lo = center > (8u << 20) ? center - (8u << 20) : 0x10000, hi = center + (8u << 20);
    for (uintptr_t a = lo & ~uintptr_t(0xFFF); a < hi;) { MEMORY_BASIC_INFORMATION mi{}; if (!VirtualQuery(reinterpret_cast<void*>(a), &mi, sizeof mi)) break;
        const uintptr_t rb = uintptr_t(mi.BaseAddress), re = rb + mi.RegionSize; const uintptr_t b0 = std::max(rb, lo), b1 = std::min(re, hi);
        const bool ok = mi.State == MEM_COMMIT && mi.Type == MEM_PRIVATE && mi.Protect == PAGE_READWRITE && b1 > b0;
        if (ok) { bool dup = false; for (auto& r : fcRegions) if (b0 < r.base + r.size && r.base < b1) { dup = true; break; }
            if (!dup) fcRegions.push_back({b0, b1 - b0, nullptr}); }
        if (re <= rb) break; a = re; }
}
float game_heading() { return std::atan2(gameMatrix[5], gameMatrix[4]); }
float game_pitch() { return std::asin(std::clamp(gameMatrix[6], -1.f, 1.f)); }
bool fc_copy(void* dst, const void* src, size_t n) { __try { memcpy(dst, src, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
void fc_scan_region(const FcRegion& r, float dh, float dp) {
    const float* old = reinterpret_cast<const float*>(r.snap); const size_t n = r.size / 4;
    std::vector<float> cur(n); if (!fc_copy(cur.data(), reinterpret_cast<const void*>(r.base), n * 4)) return;
    for (size_t i = 0; i < n; ++i) { const float v1 = old[i], v2 = cur[i]; if (!(std::fabs(v1) < 1e5f) || !(std::fabs(v2) < 1e5f) || v1 == v2) continue;
        for (int axis = 0; axis < 2; ++axis) { const float d = axis ? dp : dh; if (std::fabs(d) < (axis ? .08f : .15f)) continue;
            const float dr = wrapd(v2 - v1, 6.2831853f), dd = wrapd(v2 - v1, 360.f);
            for (int sg = -1; sg <= 1; sg += 2) {
                if (std::fabs(dr - sg * d) < .02f + .03f * std::fabs(d)) fcCands.push_back({r.base + i * 4, 0, uint8_t(axis), int8_t(sg), v2});
                if (std::fabs(dd - sg * d * 57.2958f) < 1.5f + .03f * std::fabs(d * 57.2958f)) fcCands.push_back({r.base + i * 4, 1, uint8_t(axis), int8_t(sg), v2}); } } }
}
void findcam(int step) {
    if (step == 1) { fc_free(); fcCands.clear();
        for (int k = 0; k < 6; ++k) fc_add_window(haSelf[k].load()); fc_add_window(uintptr_t(sysCam)); fc_add_window(uintptr_t(lastCam.load()));
        size_t total = 0; for (auto& r : fcRegions) { r.snap = static_cast<unsigned char*>(VirtualAlloc(nullptr, r.size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (r.snap && fc_copy(r.snap, reinterpret_cast<const void*>(r.base), r.size)) total += r.size; else if (r.snap) { VirtualFree(r.snap, 0, MEM_RELEASE); r.snap = nullptr; } }
        fcH = game_heading(); fcP = game_pitch(); fcStep = 1;
        BVR_LOG("[ac4 findcam] 1: %zu regions, %.1f MB snapshot | camera heading %.2f deg pitch %.2f deg - now turn the camera with the STICK, then `findcam 2`", fcRegions.size(), total / 1048576.0, fcH * 57.2958f, fcP * 57.2958f); return; }
    const float h = game_heading(), p = game_pitch(), dh = wrapd(h - fcH, 6.2831853f), dp = p - fcP;
    if (step == 2 && fcStep == 1) {
        for (auto& r : fcRegions) if (r.snap) fc_scan_region(r, dh, dp);
        fc_free(); fcH = h; fcP = p; fcStep = 2;
        BVR_LOG("[ac4 findcam] 2: turn %.1f deg heading, %.1f deg pitch -> %zu candidates - turn again (another amount), then `findcam 3`", dh * 57.2958f, dp * 57.2958f, fcCands.size()); return; }
    if (step == 3 && fcStep >= 2) {
        std::vector<FcCand> keep;
        for (auto& c : fcCands) { float v2 = 0; if (!fc_copy(&v2, reinterpret_cast<const void*>(c.a), 4)) continue;
            const float d = c.axis ? dp : dh; if (std::fabs(d) < (c.axis ? .08f : .15f)) { keep.push_back(c); continue; }   // this axis did not move this time: kept, untested
            const float diff = c.kind ? wrapd(v2 - c.last, 360.f) : wrapd(v2 - c.last, 6.2831853f), want = c.sign * d * (c.kind ? 57.2958f : 1.f);
            if (std::fabs(diff - want) < (c.kind ? 1.5f + .03f * std::fabs(want) : .02f + .03f * std::fabs(want))) { c.last = v2; keep.push_back(c); } }
        fcCands.swap(keep); fcH = h; fcP = p; fcStep = 3;
        BVR_LOG("[ac4 findcam] 3: turn %.1f deg heading, %.1f deg pitch -> %zu candidates left:", dh * 57.2958f, dp * 57.2958f, fcCands.size());
        const uintptr_t objs[8] = {haSelf[0].load(), haSelf[1].load(), haSelf[2].load(), haSelf[3].load(), haSelf[4].load(), haSelf[5].load(), uintptr_t(sysCam), uintptr_t(lastCam.load())};
        for (size_t i = 0; i < fcCands.size() && i < 40; ++i) { const auto& c = fcCands[i];
            uintptr_t nearest = 0; long long best = LLONG_MAX;
            for (uintptr_t o : objs) if (o) { const long long dd = (long long)c.a - (long long)o; if (std::llabs(dd) < std::llabs(best)) { best = dd; nearest = o; } }
            BVR_LOG("[ac4 findcam]   %08X %s %s sign %+d value %.4f | %+lld bytes from object %08X", unsigned(c.a), c.axis ? "PITCH" : "YAW", c.kind ? "deg" : "rad", int(c.sign), c.last, best, unsigned(nearest)); }
        return; }
    BVR_LOG("[ac4 findcam] step %d out of order (at step %d) - start with `findcam 1`", step, fcStep);
}
struct HdAxis { uintptr_t a = 0; int kind = 0; float sign = 1; std::atomic<float> written{0}, moved{0}; };
HdAxis hdYaw, hdPitch; std::atomic<unsigned> hdWrites{}, hdCuts{}; float hdPrevH = 0, hdPrevP = 0; bool hdHavePrev = false;
bool hd_add(uintptr_t a, float add) { __try { float* v = reinterpret_cast<float*>(a); *v = *v + add; return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
void head_direct_write() {   // render thread, once per pair after head_stick_post
    if (!hdOn.load(std::memory_order_relaxed) || !hsActive.load()) { hdHavePrev = false; return; }
    const float h = game_heading(), p = game_pitch();
    if (hdHavePrev) { hdYaw.moved = hdYaw.moved.load() + std::fabs(wrapd(h - hdPrevH, 6.2831853f)); hdPitch.moved = hdPitch.moved.load() + std::fabs(p - hdPrevP); }
    hdPrevH = h; hdPrevP = p; hdHavePrev = true;
    auto write = [&](HdAxis& ax, float err) {
        if (!ax.a || !(std::fabs(err) < 1.2f) || std::fabs(err) < 1e-4f) return;
        if (ax.written.load() > .52f && ax.moved.load() < .5f * ax.written.load()) { hdOn = 0; ++hdCuts; BVR_LOG("[ac4 headdirect] CUT-OUT: wrote %.1f deg into %08X but the camera turned only %.1f deg - off", ax.written.load() * 57.2958f, unsigned(ax.a), ax.moved.load() * 57.2958f); return; }
        if (hd_add(ax.a, ax.sign * err * (ax.kind ? 57.2958f : 1.f))) { ax.written = ax.written.load() + std::fabs(err); ++hdWrites; }
        else { hdOn = 0; BVR_LOG("[ac4 headdirect] address %08X not writable - off", unsigned(ax.a)); }
    };
    write(hdYaw, hsYawErr.load()); write(hdPitch, hsPitchErr.load());
}
// CULLFRUST (JJ 2026-11-21: "characters are in t-poses at the left and right. same issue as brotherhood"): the job that
// decides who is animated rebuilds its frustum from the camera SYSTEM's own position / target / fov (0x40BD20 -> look-at
// 0x5B9DB0 -> 0x8ADA60), never from the render camera, so our wide camera never reaches it. That one call gets the HEAD pose
// and a fov enclosing both eyes (ACB frustum_h). Its inner view rebuild must not start our eye frame (inCullPrep).
std::atomic<int> fullMode{1};
void* tsCam{}; float tsFull[4]{}, tsBand[4]{}; std::atomic<unsigned> tsSwaps{};
struct RectSwap {   // TIMESPLIT: full rectangle in the camera for the duration of one engine call
    void* cam{}; float saved[4]{};
    explicit RectSwap(void* c) { if (fullMode.load() == 3 && forceFull && c && c == tsCam) { float* r = reinterpret_cast<float*>(static_cast<char*>(c) + 0x74);
        if (!memcmp(r, tsBand, 16)) { memcpy(saved, r, 16); memcpy(r, tsFull, 16); cam = c; ++tsSwaps; } } }
    ~RectSwap() { if (cam) memcpy(reinterpret_cast<float*>(static_cast<char*>(cam) + 0x74), saved, 16); }
};
thread_local bool inCullPrep{}; std::atomic<bool> cullFrust{true};   /* AUDIT R1: per thread - the culling job runs on workers (ACB FLAGTLS) */ std::atomic<unsigned> cullFrusts{}, cullFrustOther{};
using BuildFrustum_t = void*(__fastcall*)(void* cam, void* edx, void* out, const float* m, float fov);
void* __fastcall cullfrust(void* cam, void* edx, void* out, const float* m, float fov) {
    auto orig = reinterpret_cast<BuildFrustum_t>(va(kBuildFrustum));
    struct Flag { Flag() { inCullPrep = true; } ~Flag() { inCullPrep = false; } } flag;
    RectSwap rs(cam);
    if (!cullFrust || !stereo_active() || !m || !(fov > .1f && fov < 3.f)) { ++cullFrustOther; return orig(cam, edx, out, m, fov); }
    alignas(16) float mu[16]; const float* mc = cullUnturn.load(std::memory_order_relaxed) ? ha_unturn(m, mu) : m;   /* v19 CULLUNTURN: no double head turn (T-pose / shadows) */
    alignas(16) float hm[16]; eye_matrix(mc, pose.head, worldScale.load(), hm);
    const float wide = std::fmax(fov, wide_fov_for(cam));
    const unsigned n = ++cullFrusts;
    if (n <= 2) BVR_LOG("[ac4 cull] entity frustum: fov %.3f -> %.3f, fwd %.2f %.2f %.2f -> head %.2f %.2f %.2f", fov, wide, m[4], m[5], m[6], hm[4], hm[5], hm[6]);
    return orig(cam, edx, out, hm, wide);
}
// SAFEMAP (2026-11-23, JJ headset crash 01:04:41, dump crash/bvr_20261123_010441.dmp): 0x91D660 maps a GPU buffer for reading
// (0x8C6AE0 -> context Map, READ, flags 0) and copies from the returned pointer without checking it; the map failed as the session
// dropped to VISIBLE and memcpy read address 0. The call site 0x91D6BF (memcpy 0xF18000) goes through this guard.
std::atomic<unsigned> safeMapSkips{};
// UIBAND (2026-11-23, JJ: minimap / map "cropped at the bottom"): 0x1051AD0 (HUD screen-size helper, UI thread) stores the camera
// rectangle's width / height fractions (+0x7C / +0x80) at obj +0x340 / +0x344, the screen size at +0x348 / +0x34C and the visible
// area in pixels at obj +0x40 (x = w*W, y = h*H, scaled). FULLVIEW widens the rectangle to the whole eye, so the minimap and the map
// anchor to the eye's bottom edge, half below the HUD sheet. After the helper runs, the height becomes the game's own 16:9 band
// (tsBand[3], recorded at the rectangle call); the HUD quad shows that band (vr::set_hud_crop_to_aspect). `aa ac4 uiband on|off`.
std::atomic<bool> uiBand{false}; std::atomic<unsigned> uiBandFixes{};   // UIBAND superseded by UIVIEW (default off)
using UiSize_t = void(__fastcall*)(void* self, void* edx); UiSize_t uiSizeO{};
void __fastcall uiSize_h(void* self, void* edx) {
    uiSizeO(self, edx);
    if (!uiBand.load() || !forceFull || !self) return;
    __try {
        float* o = static_cast<float*>(self); float& h = o[0x344 / 4]; const float bh = tsBand[3];
        if (bh > 0.05f && bh < h - 1e-3f && h > 0.f) { o[0x40 / 4 + 1] *= bh / h; h = bh; ++uiBandFixes; }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
// UIVIEW (2026-11-23, minimap / map cut at the bottom): the HUD matrix 0x7F5BD0 (thiscall, 1 arg = out matrix, ret 4) sizes the HUD
// from the camera viewport (+0x94 x, +0x98 y, +0x9C w, +0xA0 h px, +0xA8 aspect). FULLVIEW makes it the whole eye, so the HUD fits
// its 16:9 box in the middle but anchors the minimap / map to the eye's bottom edge. With the game's letterbox (fullview 0) every
// piece sat in the band. For the duration of this call the camera shows the letterbox viewport (y, h, aspect of the band).
std::atomic<bool> uiView{true}; std::atomic<unsigned> uiViewSwaps{};
using UiMat_t = void*(__fastcall*)(void* self, void* edx, void* out); UiMat_t uiMatO{};
// MENUTALL (2026-11-25, JJ: the map in "a squarer container. Without it cutting off the bottom ... expand its window, not crop it"): in
// menus (MENUSHEET) the HUD box keeps the eye's WIDTH and gets taller - aspect menuTall (16:9 = as before) - centred in the eye picture,
// and the runtime's menu panel takes the same shape. `aa ac4 menuaspect <w/h>` (1.778 = old, 1.333 = 4:3, 1 = square), ini MenuAspect x1000.
// MENUSRC (2026-12-03, JJ: tutorial banner - "the game pauses ... I can hear the sound effect. But the visuals pause and it waits a few
// seconds"; map opens split ~1 s; "band-aids ... whack-a-mole. So how can we fix this properly?"). Warnings_and_Fixes_to_Framework.pdf
// §4 "engine first" + "stillness tests read the GAME's state, never what the mod changed": the world's own run/pause answer (cond_h,
// before our override) was dropped in v8 because it read "paused" in gameplay every other frame - our HELD frames (timer skipped, zero
// step) make the game itself answer "paused". Mode 1/2 records it on UPDATE frames only: 1 = text rule OR world paused (2 update frames),
// 2 = world paused only. `aa ac4 menusrc 0|1|2` (ini MenuSrc, default 0 = text rule). PAUSEHOLDMS: how long world-less frames show the
// last 3D picture before a menu has settled (was a fixed 3000 ms = the banner's "few seconds"): `aa ac4 pauseholdms <ms>` (ini PauseHoldMs).
std::atomic<unsigned> menuTextThr{30}, mapPanelThr{15}; std::atomic<bool> mapNow{false};   // MAPSHAPE v2: mapPanelThr = map terrain draws (ps B44DE891) per frame
std::atomic<float> menuTall{1.333f};   /* 2026-11-25: square stretched the map (the game lays out no narrower than 4:3) */   /* 2026-11-25: 4:3 stretched the pause card (its own 16:9 lens) - default 16:9 */ std::atomic<unsigned> menuTallSwaps{};
void* __fastcall uiMat_h(void* self, void* edx, void* out) {
    void* cam = tsCam; float saved[5]{}; bool sw = false;
    const float A = menuTall.load();
    if (uiView.load() && forceFull && cam && bvr::aa::native::menu_sheet_mode() && bvr::aa::native::menu_now() && mapNow.load() && A > .5f && A < 1.77f) {
        float* v = reinterpret_cast<float*>(static_cast<char*>(cam) + 0x98);   // y, w, h, (pad), aspect
        if (read(v, saved, 20) && saved[2] > 1.f && saved[1] > 1.f) {
            const float hb = std::min(saved[2], saved[1] / A);
            __try { v[0] = saved[0] + (saved[2] - hb) * .5f; v[2] = hb; v[4] = saved[1] / hb; sw = true; ++menuTallSwaps; } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        void* r = uiMatO(self, edx, out);
        if (sw) { __try { memcpy(static_cast<char*>(cam) + 0x98, saved, 20); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
        return r;
    }
    if (uiView.load() && forceFull && cam && tsBand[3] > 0.05f && tsBand[3] < 0.999f) {
        float* v = reinterpret_cast<float*>(static_cast<char*>(cam) + 0x98);   // y, w, h, (pad), aspect
        if (read(v, saved, 20) && saved[2] > 1.f && saved[1] > 1.f) {
            const float hb = saved[2] * tsBand[3];
            __try { v[0] = saved[0] + saved[2] * tsBand[1]; v[2] = hb; v[4] = saved[1] / hb; sw = true; ++uiViewSwaps; } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
    }
    void* r = uiMatO(self, edx, out);
    if (sw) { __try { memcpy(static_cast<char*>(cam) + 0x98, saved, 20); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
    return r;
}
// UIREF (B9, JJ: "HUD markers that should be attached to world space objects like people are floating around and not attached"):
// 0x8064B0 (thiscall, no args; called once per engine frame from the main loop 0x46FF31) is the HUD's 3D layer - the ACB 0xA177B0
// shape: camera manager camera [0x2ABE4D0] -> 0x634F00, projection 0x8C7A00(out, aspect, near, fov(+0x40), far, rect, 0) cdecl
// into layer +0x100 (call 0x80656D), view 0x8CF1B0(out, cam) cdecl (call 0x8065CF), VP = view x proj at layer +0x100 (and a second
// projection at +0x140). That camera is the camera SYSTEM's camera, which CULLHEAD fills with the head pose and a wide fov, so the
// game lays markers out from the head: they float and hop. With `aa ac4 uiref game` (default) the two calls get the head-free game
// camera (sysMatrix / sysFov, recorded in camsys_copy). Menus keep the camera as it is (pause hologram). `aa ac4 uiwatch` = hw read
// watch on layer +0x100 / +0x140 (finds the marker projection).
std::atomic<bool> menuEyeCam{true}; std::atomic<unsigned> menuEyeCamSubs{}, menuEyeCamMiss{}, menuEyeProjSubs{}; float frameEyeFov{}, menuUiFov{}; std::atomic<bool> menuAspectFix{true}; std::atomic<unsigned> menuAspectLogs{};   // MENUEYECAM
bool predict_menu_cam(const void* cam, float m[16], float& fov);
// MENUWORLD auto (AUTO1 2026-11-26, sim re/b8_043203): with the eye lens on the card's projection (v3) the card sits ~18.7 m away in
// the hologram (disparity 1.57 px per unit of separation). Separation x (18.7 / HUD distance) puts it at the panel's HUD distance.
constexpr float kMenuCardDepth = 18.7f;
// MENUZOOM (2026-11-27, JJ: the pause card "is now hanging in space correctly and not warping. But it's small and very low resolution"):
// the UI layer's view (menu eye camera) is moved toward the card along the head-free game camera's forward by 18.7 x (1 - 1/zoom):
// the card looks zoom x bigger (more pixels too), stays straight ahead and world-steady; MENUWORLD auto divides by zoom so it
// still sits at the HUD distance. `aa ac4 menuzoom <1-3>` (1 = off), ini MenuZoom x100, default 1.6.
std::atomic<float> menuZoom{1.25f};
std::atomic<bool> menuSheetMode{false};   // MENUSHEET (ac4_hud): pause / map pieces on the floating panel; MENUZOOM then sets the panel's width
constexpr float kMenuQuadPerZoom = 6.1f;   // menu panel width (m) at 6 m per unit of the pause size slider (1.25 = the old 7.64 m)
float menu_world_now() {
    const float v = menuWorld.load(); if (v > 0) return v;
    if (menuSheetMode.load()) return 1.f;   // MENUSHEET (2026-11-25, JJ: the hologram terrain "is miniature in the map mode"): the card / map sit on the
                                            // floating panel now, so the hologram keeps the normal eye separation
    float d = 4.f, w = 0, u = 0; vr::get_hud_quad(&d, &w, &u); if (!(d > .3f)) d = 4.f;
    return std::clamp(kMenuCardDepth / (menuSheetMode.load() ? 1.f : std::max(1.f, menuZoom.load())) / d, .3f, 8.f);
}
// MENUTAG (2026-11-26 AUTO1 discriminator): the LEFT eye's menu camera moved sideways by menuTag game units -> the eye picture whose
// card moves is the one that consumed it (same frame or a frame late). `aa ac4 menutag <units>` (0 = off).
std::atomic<float> menuTag{0.f}; std::atomic<bool> menuNextEye{false};
void tag_menu_cam(int eye, float m[16]) { const float k = menuTag.load(); if (k == 0 || eye >= 0) return; m[12] += m[0] * k; m[13] += m[1] * k; m[14] += m[2] * k; }
std::atomic<bool> uiRefGame{true}; std::atomic<void*> uiLayer{}; std::atomic<unsigned> uiLayerCalls{}, uiViewSubs{}, uiProjSubs{}, uiCamSys{}, uiCamOther{};
using UiLayer_t = void(__fastcall*)(void* self, void* edx);
void __fastcall uiLayer_h(void* self, void* edx) {
    uiLayer = self; const unsigned n = ++uiLayerCalls;
    reinterpret_cast<UiLayer_t>(va(0x8064B0))(self, edx);
    if (n <= 2 || n % 5000 == 0) { float m[16]{}; read(static_cast<char*>(self) + 0x100, m, 64);
        BVR_LOG("[ac4 uiref] layer #%u %p tid %lu | VP %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f", n, self, GetCurrentThreadId(),
            m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]); }
}
// MENUEYECAM v3 (2026-11-26 AUTO1, fake headset). The layer function 0x8064B0 builds TWO projections with 0x8C7A00(out, near, far, fov,
// aspect, rect, flag) - +0x100 at call 0x80656D (camera fov, 16:9 aspect) and +0x140 at call 0x8065BF (a FIXED 0.768 rad fov [0x1E40294],
// aspect 16:9 [0x1E73C30]) - and only THEN the view (0x8065CF). The pause / map card is projected through +0x140: with the eye's view but
// that narrow lens, a 10 deg head turn moved the card 213 px where the world moved 77 (sim rotation check, re/b8_041726) = the card
// swims / skews with every head turn and roll and fills the view (JJ). All three calls now take one prediction, made at the first of
// them: the view = the coming eye frame's camera, both lenses = that frame's fov and the eye picture's aspect.
bool menuPredValid{}; alignas(16) float menuPredM[16]{}; float menuPredF{};
bool menu_cam_now() {
    if (!menuEyeCam.load() || menuSheetMode.load() || !bvr::aa::native::menu_now()) { menuPredValid = false; return false; }   // MENUSHEET: the game's own card
    if (menuPredValid) return true;
    bool ok = false;
    if (eyeNow != 0 && camWritten) { memcpy(menuPredM, eyeCam, 64); menuPredF = frameEyeFov; ok = true; tag_menu_cam(eyeNow, menuPredM); }
    else if (sysCam) ok = predict_menu_cam(sysCam, menuPredM, menuPredF);
    if (!ok && menuEyeCamMiss.fetch_add(1) < 4) BVR_LOG("[ac4 menueyecam] no eye camera for the UI layer (eye %d) - left as the game", eyeNow);
    menuPredValid = ok && menuPredF > .1f && menuPredF < 3.f; return menuPredValid;
}
using UiView_t = void*(__cdecl*)(float* out, const void* cam);
void* __cdecl uiView_c(float* out, const void* cam) {
    auto orig = reinterpret_cast<UiView_t>(va(0x8CF1B0));
    if (cam == sysCam) ++uiCamSys; else ++uiCamOther;
    if (cam && menu_cam_now()) {
        alignas(16) unsigned char copy[0x200];
        if (read(cam, copy, sizeof copy)) { memcpy(copy, menuPredM, 64); menuPredValid = false;   // the view is the layer's last call
            const float z = menuZoom.load(); if (z > 1.001f && haveSys) { const float dz = kMenuCardDepth * (1.f - 1.f / z); float* p = reinterpret_cast<float*>(copy);   // MENUZOOM
                for (int k = 0; k < 3; ++k) p[12 + k] += sysMatrix[4 + k] * dz; }
            if (menuEyeCamSubs.fetch_add(1) < 2) BVR_LOG("[ac4 menueyecam] UI layer view = eye camera (%s, fov %.4f)", eyeNow ? "inside the frame" : "predicted for the next frame", menuPredF);
            return orig(out, copy); }
        menuPredValid = false;
    }
    // MENUSHEET v2 (2026-11-25, JJ: pause card "moving around with my head movements"): in menus the layer also needs the head-free
    // game camera - the camera object carries CULLHEAD's head pose.
    if (uiRefGame.load() && haveSys && cam && cam == sysCam && (!bvr::aa::native::menu_now() || menuSheetMode.load())) {
        alignas(16) unsigned char copy[0x200]; if (read(cam, copy, sizeof copy)) { memcpy(copy, sysMatrix, 64); ++uiViewSubs; return orig(out, copy); }
    }
    return orig(out, cam);
}
using UiProj_t = void*(__cdecl*)(float* out, float nearZ, float farZ, float fov, float aspect, void* rect, int flag);
void* menu_proj(UiProj_t orig, int which, float* out, float nearZ, float farZ, float fov, float aspect, void* rect, int flag) {
    unsigned w{}, h{}; const float ea = render_dims(w, h) && h ? float(w) / float(h) : aspect;
    const float a2 = menuAspectFix.load() ? ea : aspect;
    if (menuEyeProjSubs.fetch_add(1) < 4) BVR_LOG("[ac4 menueyecam] UI projection %d: fov %.4f aspect %.3f -> eye fov %.4f aspect %.3f", which, fov, aspect, menuPredF, a2);
    return orig(out, nearZ, farZ, menuPredF, a2, rect, flag);
}
// UIWIDE (2026-11-27, JJ: markers "past the limits of the 2D HUD towards the edge of the field of view ... snap back into 2D HUD"):
// the game pins markers that leave ITS 16:9 view; the headset sees much more. The marker layer's lens is widened by this tangent
// factor so nothing is pinned inside the headset's view; MARKEREYES keeps the game's angular size (eye_ndc uses sysFov). 1 = off.
// `aa ac4 uiwide <x>`, ini UiWide (x100).
std::atomic<float> uiWide{2.6f};
void* __cdecl uiProj_c(float* out, float nearZ, float farZ, float fov, float aspect, void* rect, int flag) {
    auto orig = reinterpret_cast<UiProj_t>(va(0x8C7A00));
    if (menu_cam_now()) return menu_proj(orig, 1, out, nearZ, farZ, fov, aspect, rect, flag);
    if (uiRefGame.load() && haveSys && sysFov > .1f && sysFov < 3.f && (!bvr::aa::native::menu_now() || menuSheetMode.load())) { const unsigned k = ++uiProjSubs;
        if (k <= 2) BVR_LOG("[ac4 uiref] HUD layer projection: fov %.4f -> game %.4f (aspect %.3f near %.3f far %.1f)", fov, sysFov, aspect, nearZ, farZ);
        fov = sysFov;
        const float kw = bvr::aa::native::menu_now() ? 1.f : uiWide.load(); if (kw > 1.001f) fov = 2.f * std::atan(std::tan(sysFov * .5f) * kw); }
    return orig(out, nearZ, farZ, fov, aspect, rect, flag);
}
std::atomic<bool> menuProj2{true};   // `aa ac4 menuproj2 on|off`: the card's own (second) projection gets the eye lens too
void* __cdecl uiProj2_c(float* out, float nearZ, float farZ, float fov, float aspect, void* rect, int flag) {
    auto orig = reinterpret_cast<UiProj_t>(va(0x8C7A00));
    if (menuProj2.load() && menu_cam_now()) return menu_proj(orig, 2, out, nearZ, farZ, fov, aspect, rect, flag);
    return orig(out, nearZ, farZ, fov, aspect, rect, flag);
}
// ANCHORS (B9): 0x6B6670(VP*, world*, out*) cdecl -> bool (on screen) projects a world point; with the HUD layer's VP (+0x100 /
// +0x140) it is a marker anchor (the ACB 0x47F0F0 role). Callers 0x859200, 0x8AA950, 0x8B6470, 0x1123600, 0x112A960, 0x1C46A30.
// `aa ac4 anchors` lists the last frame's anchors (world point, layer NDC, caller).
using Project_t = unsigned char(__cdecl*)(const float* vp, const float* world, float* out); Project_t projectO{};
struct Anchor { float w[3], ndc[3]; uintptr_t ret; unsigned char on; int which; unsigned frame; };
std::atomic<bool> mkNewest{true};   // MKNEWEST (see marker_anchors)
std::atomic<float> lastJx{0.f}, lastJy{0.f}; unsigned lastJw = 0, lastJh = 0;   // TAGJIT: this eye frame's DLSS nudge (picture pixels)
Anchor anchors[256]{};   /* 2026-11-25: was 64 - a crowd can wrap the ring within one frame */ std::atomic<unsigned> anchorN{}, anchorCalls{}, projectCalls{}; SRWLOCK anchorLock = SRWLOCK_INIT;
unsigned char __cdecl project_h(const float* vp, const float* world, float* out) {
    const unsigned char r = projectO(vp, world, out); ++projectCalls;
    char* l = static_cast<char*>(uiLayer.load());
    if (l && (vp == reinterpret_cast<const float*>(l + 0x100) || vp == reinterpret_cast<const float*>(l + 0x140))) {
        float w[3]{}, o[3]{}; if (read(world, w, 12) && read(out, o, 12)) {
            const unsigned k = anchorCalls++ % 256; AcquireSRWLockExclusive(&anchorLock);
            anchors[k] = Anchor{{w[0], w[1], w[2]}, {o[0], o[1], o[2]}, uintptr_t(_ReturnAddress()) - base + 0x400000, r, vp == reinterpret_cast<const float*>(l + 0x100) ? 0 : 1, uiLayerCalls.load()};
            if (anchorN < 256) ++anchorN; ReleaseSRWLockExclusive(&anchorLock);
        }
    }
    return r;
}
void* __cdecl safe_copy(void* dst, const void* src, size_t n) {
    if (!src || !dst) { if (dst && n) memset(dst, 0, n); if (safeMapSkips++ < 5) BVR_LOG("[ac4 safemap] the game's buffer read failed (null mapping) - copy skipped"); return dst; }
    return memcpy(dst, src, n);
}
bool patch_call(uintptr_t site, void* target) {
    unsigned char* p = reinterpret_cast<unsigned char*>(site); DWORD old{};
    if (p[0] != 0xE8 || !VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old)) return false;
    const int32_t rel = int32_t(uintptr_t(target) - (site + 5)); memcpy(p + 1, &rel, 4);
    VirtualProtect(p, 5, old, &old); FlushInstructionCache(GetCurrentProcess(), p, 5); return true;
}
float frame_aspect(void* cam) { unsigned w{}, h{}; if (render_dims(w, h) && h) return float(w) / float(h); float a = 1; read(static_cast<char*>(cam) + kCamAspect, &a, 4); return a > .2f && a < 5.f ? a : 1.f; }
// MENUEYECAM v2: the UI layer is built just BEFORE each eye frame's SetCamera (log 03:54: "outside an eye frame"). Predict that frame's
// camera exactly as begin_frame_camera will build it (same head sample: taken here and reused there; same lens / turn / fov).
bool predict_menu_cam(const void* cam, float m[16], float& fov) {
    if (!stereo_active() || !haveSys || !(sysFov > .1f && sysFov < 3.f)) return false;
    const bool alt = !holdOn.load();
    if (!frameIsLeft && !lastFrameLeft && !alt && !afwFrame) return false;
    if (afwFrame) return false;
    if ((frameIsLeft || !poseValid) && !preSampled) {
        vr::StereoPose s{}; poseValid = vr::get_stereo_pose(s);
        if (poseValid) {
            if (meta_recentred() | recentre.exchange(false)) { yawRef = std::atan2(2 * (s.head.qx * s.head.qz + s.head.qw * s.head.qy), 1 - 2 * (s.head.qx * s.head.qx + s.head.qy * s.head.qy)); posRef[0] = s.head.px; posRef[1] = s.head.py; posRef[2] = s.head.pz; }
            relative(s.head); relative(s.eyes[0]); relative(s.eyes[1]); offset_pose(s.head); offset_pose(s.eyes[0]); offset_pose(s.eyes[1]); same_cam(s);
            AcquireSRWLockExclusive(&poseLock); pose = s; ReleaseSRWLockExclusive(&poseLock); generation = s.generation;
        }
        preSampled = true;
    }
    if (!poseValid) return false;
    int en = alt ? (lastFrameLeft ? 1 : -1) : (frameIsLeft ? -1 : 1);
    const int predFor = en; if (menuNextEye.load()) en = -en;   // MENUNEXT: build for the eye AFTER the coming frame (card built a frame late?)
    const int e = en < 0 ? 0 : 1, ce = sameEye.load() ? 0 : e;
    int lm = lensMode.load(); if (lm == 1 && menuLens.load()) lm = 2;
    const Turn tn = turn_for(pose.angles[ce]);
    eye_matrix(sysMatrix, lm == 2 ? turned_pose(pose.eyes[ce], tn) : pose.eyes[ce], worldScale.load() * (menuNow.load() ? menu_world_now() : 1.f), m);
    const float* a = pose.angles[ce];
    float h = std::fmax(-std::tan(a[0]), std::tan(a[1])), v = std::fmax(std::tan(a[2]), -std::tan(a[3]));
    if (lm == 2) { h = tn.tanH; v = tn.tanV; }
    float tv = std::fmax(v, h / frame_aspect(const_cast<void*>(cam))); if (lm == 2) tv *= turnMargin.load();
    fov = 2 * std::atan(tv);
    predEye = menuNextEye.load() ? 0 : predFor; memcpy(predMat, m, 64); predFov = fov;
    tag_menu_cam(en, m); return true;
}
void begin_frame_camera(void* cam, bool setup) {
    frameStarted = true; frameCam = cam; havePatch = false; eyeNow = 0; camWritten = false; viaSetup = setup;
    haveGame = read(cam, gameMatrix, 64) && read(static_cast<char*>(cam) + kCamFov, &gameFov, 4) && read(static_cast<char*>(cam) + kCamProj, gameProj, 64);
    const bool fromSys = haveGame && haveSys && cam == sysCam;
    if (fromSys) { memcpy(gameMatrix, sysMatrix, 64); gameFov = sysFov; }   // CULLHEAD: the camera holds the head pose now
    {   // CAMJUMP recorder (2026-11-26, JJ: death camera "jumps a couple of times", horizon NOT kept level): any frame whose game camera
        // forward turns > 12 deg from the previous frame's is logged with the camera object, its source (system copy or read) and the
        // frame kind. Cheap: one dot product per frame; at most 40 lines a minute.
        static float pf[3]{}; static void* pcam = nullptr; static bool pSys = false, have = false; static ULONGLONG winAt = 0; static unsigned inWin = 0;
        if (haveGame) {
            const float f[3] = {gameMatrix[4], gameMatrix[5], gameMatrix[6]};
            if (have) { const float d = std::clamp(f[0] * pf[0] + f[1] * pf[1] + f[2] * pf[2], -1.f, 1.f); const float deg = std::acos(d) * 57.2958f;
                if (deg > 12.f) { const ULONGLONG t = GetTickCount64(); if (t - winAt > 60000) { winAt = t; inWin = 0; }
                    if (inWin++ < 40) BVR_LOG("[ac4 camjump] %.1f deg | cam %p%s (prev %p) | source %s (prev %s) | pitch %.1f -> %.1f | frame %s%s%s",
                        deg, cam, cam != pcam ? " CHANGED" : "", pcam, fromSys ? "system copy" : "read", pSys ? "system copy" : "read",
                        std::asin(std::clamp(pf[2], -1.f, 1.f)) * 57.2958f, std::asin(std::clamp(f[2], -1.f, 1.f)) * 57.2958f,
                        frameIsLeft ? "held(L)" : "update(R)", loadFrame ? " load" : "", afwFrame ? " afw" : ""); } }
            memcpy(pf, f, sizeof f); pcam = cam; pSys = fromSys; have = true;
        }
    }
    if (haveGame && loadFrame && loadCam.load()) {   // LOADCAM: one game camera per load pair
        if (frameIsLeft) { memcpy(loadLeftMatrix, gameMatrix, 64); loadLeftFov = gameFov; haveLoadLeft = true; }
        else if (haveLoadLeft) { memcpy(loadOwnMatrix, gameMatrix, 64); loadOwnFov = gameFov; loadOwnSaved = true;
            memcpy(gameMatrix, loadLeftMatrix, 64); gameFov = loadLeftFov; haveLoadLeft = false;
            if (loadCamShared.fetch_add(1) < 2) BVR_LOG("[ac4 load] LOADCAM: right frame of a load pair uses the left frame's game camera"); }
    } else if (!loadFrame) haveLoadLeft = false;
    if ((frameIsLeft || (afwFrame && !afwPosePair.load()) || !poseValid) && !preSampled) {   // AFW: every frame is a whole pair -> its own head sample
        vr::StereoPose s{};
        poseValid = vr::get_stereo_pose(s);
        if (poseValid) {
            if (meta_recentred() | recentre.exchange(false)) {
                yawRef = std::atan2(2 * (s.head.qx * s.head.qz + s.head.qw * s.head.qy), 1 - 2 * (s.head.qx * s.head.qx + s.head.qy * s.head.qy));
                posRef[0] = s.head.px; posRef[1] = s.head.py; posRef[2] = s.head.pz;
            }
            head_stick_pre();   // HEADSTICK: the camera's turn joins the straight-ahead
            relative(s.head); relative(s.eyes[0]); relative(s.eyes[1]);
            head_stick_post(s.head); head_direct_write();   // HEADSTICK / HEADDIRECT
            offset_pose(s.head); offset_pose(s.eyes[0]); offset_pose(s.eyes[1]);   // CAMOFFSET
            same_cam(s); pos_freeze(s);
            AcquireSRWLockExclusive(&poseLock); pose = s; ReleaseSRWLockExclusive(&poseLock); generation = s.generation;
        }
    }
    const bool hadPre = preSampled; preSampled = false;   // MENUEYECAM: the UI call before this frame already took this frame's head sample
    const bool alt = !holdOn.load();   // diagnosis mode without a hold: plain alternate frames
    const bool flatMenu = menuFlat.load(std::memory_order_relaxed) && menuNow.load(std::memory_order_relaxed);   // MENUFLAT
    if (flatMenu || !stereo_active() || !haveGame || !(gameFov > .1f && gameFov < 3.f) || (!frameIsLeft && !lastFrameLeft && !alt && !afwFrame)) {
        if (haveGame && setup && menuShape.load() == 1) {   // every flat frame (= shown on the 16:9 flat screen)   // MENUSHAPE 1: the camera's aspect before the rebuild
            read(static_cast<char*>(cam) + kCamAspect, &menuSavedAspect, 4);
            const float a = menuAspect; memcpy(static_cast<char*>(cam) + kCamAspect, &a, 4); menuAspectWritten = true;
        }
        presentSequence.begin(0, 0); return;
    }
    eyeNow = alt ? (lastFrameLeft ? 1 : -1) : (frameIsLeft ? -1 : 1);
    const int e = eyeNow < 0 ? 0 : 1, ce = sameEye.load() ? 0 : e;
    int lm = lensMode.load();
    if (lm == 1 && menuLens.load(std::memory_order_relaxed) && menuNow.load(std::memory_order_relaxed)) { lm = 2; ++menuLensFrames; }   // MENULENS
    frameLens = lm;
    frameTurn = turn_for(pose.angles[ce]); frameAspect = frame_aspect(cam);
    eye_matrix(menuNow.load() ? gameMatrix : headcam_view(steady_camera(gameMatrix)), lm == 2 ? turned_pose(pose.eyes[ce], frameTurn) : pose.eyes[ce], worldScale.load() * (menuNow.load() ? menu_world_now() : 1.f), eyeCam);   // MENUWORLD + CAMSTEADY
    havePatch = eyeApply.load();
    if (havePatch && setup) {
        const float* a = pose.angles[ce];
        float h = std::fmax(-std::tan(a[0]), std::tan(a[1])), v = std::fmax(std::tan(a[2]), -std::tan(a[3]));
        if (lm == 2) { h = frameTurn.tanH; v = frameTurn.tanV; }
        frameTanV = std::fmax(v, h / frameAspect);
        if (lm == 2) frameTanV *= turnMargin.load();   // TURNMARGIN: angled eyes rendered slightly wider; the runtime is told the wider lens
        const float fov = 2 * std::atan(frameTanV);
        memcpy(cam, eyeCam, 64); memcpy(static_cast<char*>(cam) + kCamFov, &fov, 4); camWritten = true; frameEyeFov = fov;
    }
    if (predEye) {   // MENUEYECAM self-check: the camera given to the menu ahead of this frame = the one this frame uses
        const bool same = predEye == eyeNow && !memcmp(predMat, eyeCam, 64) && std::fabs(predFov - frameEyeFov) < 1e-5f;
        if (same) ++predOk; else if (predBad.fetch_add(1) < 4) BVR_LOG("[ac4 menueyecam] prediction MISSED: predicted eye %d, frame eye %d, fov %.4f vs %.4f, presampled %d", predEye, eyeNow, predFov, frameEyeFov, int(hadPre));
        predEye = 0;
    }
    presentSequence.begin(eyeNow, generation, afwFrame);
    ::bvr::acb::perf::frame_begin(eyeNow);   // PERF ledger: the eye's camera is set up
}
// EYERAYS (2026-11-24, JJ: "fix shifted lens now. Fix the shadows in each eye. They're different in each eye and they move around
// independently as you move your head"). STATIC: the full-screen lighting vertex shaders (vs 015F06AE, 4D9EF1AF; FNV of the dumped
// bytecode) build each pixel's world ray as ndc.x * g_EyeXAxis + ndc.y * g_EyeYAxis + g_EyeZAxis ($Globals c23 / c24 / c25 = bytes
// 368 / 384 / 400): a CENTRED lens only. The deferred sun shadow PS then reads world = ray * linear depth + eye (geo-11 dump
// 00588b508c9769a4). With the shifted lens the engine still sized the axes for its centred enclosure, so every eye's reconstructed
// ground was off by its lens shift (2026-11-21: shadows pushed OUTWARD). Fix, by value in every constant upload of this frame:
// X' = X * P00enc / P00ex, Y' = Y * P11enc / P11ex, Z' = Z + gx P20ex X' + gy P21ex Y' (x/d = (ndc.x + P20) / P00 for w = -z).
// Fingerprint: X, Y, Z mutually perpendicular and |X| / |Y| = P11enc / P00enc (+-3 %). Shifted lens + eye frames only.
// `aa ac4 eyerays 0|1|2|3|4` = off | shift signs ++ | -- | +- | -+ (ini EyeRays, default 1).
std::atomic<int> eyeRays{1}; std::atomic<unsigned> erSeen{}, erPatched{}, erRatioMiss{}, erExact{}, erEnclosure{};
// UVEYE (2026-11-24, JJ with the shifted lens + EYERAYS: "a texture layer missing or ... not being dark enough. I can see it in the
// ground surface"). The game's HBAO-style passes (ps 31FC6E72, 3B0A86EC, 4D334B9B, ED4F7B3A, CB814BD1, 900FBAEA ...) rebuild view
// positions as (uv * g_UVToEye.xy + g_UVToEye.zw) * depth ($Globals byte 2112): zw = -xy / 2 = view axis at the screen CENTRE.
// For the exact lens the axis sits at uv ((1 - P20) / 2, (1 + P21) / 2): zw' = zw + xy.x P20 / 2, zw.y - xy.y P21 / 2.
// Fingerprint: zw = -xy/2 (+-0.1 %) and |xy| = 2 / |P00|, 2 / |P11| of the exact lens (or the enclosure: then xy rescaled too).
std::atomic<unsigned> uvPatched{}, uvOther{}; std::atomic<bool> uvEye{false};   // `aa ac4 uveye on|off` (ini UvEye, default OFF: never matched live, and byte 2112 is a material value (Layer1SpecGloss) in the ground PS)
// WCREAD (2026-11-26 PERF2: EYEDIR +2.1, EYERAYS +2.2 pairs/s when off): the constant patches read the MAPPED (write-combined) upload
// memory at ~460 000 uploads/s, one uncached bus read per small load. Streaming loads (SSE4.1 MOVNTDQA) fetch whole 64-byte lines
// through the WC read buffer. Mapped constant memory is 16-byte aligned and sized in 16-byte steps, so aligned 16-byte loads that
// cover the range stay inside the buffer. `aa ac4 wcread on|off`.
std::atomic<bool> wcRead{true};
inline void wc_read(void* dst, const void* src, unsigned n) {
    if (!wcRead.load(std::memory_order_relaxed)) { memcpy(dst, src, n); return; }
    const uintptr_t a = uintptr_t(src) & ~uintptr_t(15), e = (uintptr_t(src) + n + 15) & ~uintptr_t(15);
    alignas(16) unsigned char tmp[128]; if (e - a > sizeof tmp) { memcpy(dst, src, n); return; }
    for (uintptr_t q = a; q < e; q += 16) _mm_store_si128(reinterpret_cast<__m128i*>(tmp + (q - a)), _mm_stream_load_si128(reinterpret_cast<__m128i*>(q)));
    memcpy(dst, tmp + (uintptr_t(src) - a), n);
}
bool uveye_patch(void* data, unsigned bytes) {
    if (bytes < 2128 || !uvEye.load(std::memory_order_relaxed)) return false;
    float u[4]; wc_read(u, static_cast<char*>(data) + 2112, 16);
    if (!(std::fabs(u[0]) > 1e-4f && std::fabs(u[1]) > 1e-4f) || !std::isfinite(u[0] + u[1] + u[2] + u[3])) return false;
    if (std::fabs(u[2] + u[0] * .5f) > 1e-3f * std::fabs(u[0]) || std::fabs(u[3] + u[1] * .5f) > 1e-3f * std::fabs(u[1])) return false;
    const float ax = std::fabs(u[0]) * .5f, ay = std::fabs(u[1]) * .5f;
    const float exX = 1.f / std::fabs(exactRH.v[0][0]), exY = 1.f / std::fabs(exactRH.v[1][1]);
    const float enX = 1.f / std::fabs(engineProj[0]), enY = 1.f / std::fabs(engineProj[5]);
    float k[2] = {1.f, 1.f};
    if (std::fabs(ax / exX - 1.f) < .02f && std::fabs(ay / exY - 1.f) < .02f) {}
    else if (std::fabs(ax / enX - 1.f) < .02f && std::fabs(ay / enY - 1.f) < .02f) { k[0] = exX / enX; k[1] = exY / enY; }
    else { if (uvOther.fetch_add(1) < 3) BVR_LOG("[ac4 uveye] g_UVToEye-like %.4f %.4f %.4f %.4f matches neither lens - left", u[0], u[1], u[2], u[3]); return false; }
    const float a0 = u[0] * k[0], a1 = u[1] * k[1];
    const float o[4] = {a0, a1, -a0 * .5f + a0 * exactRH.v[2][0] * .5f, -a1 * .5f - a1 * exactRH.v[2][1] * .5f};
    memcpy(static_cast<char*>(data) + 2112, o, 16);
    if (uvPatched.fetch_add(1) < 3) BVR_LOG("[ac4 uveye] eye %d: UVToEye %.4f %.4f %.4f %.4f -> %.4f %.4f %.4f %.4f", eyeNow < 0 ? 0 : 1, u[0], u[1], u[2], u[3], o[0], o[1], o[2], o[3]);
    return true;
}
bool eyerays_patch(ID3D11Resource*, void* data, unsigned bytes) {
    const int m = eyeRays.load(std::memory_order_relaxed);
    if (!m || frameLens.load(std::memory_order_relaxed) != 1 || !eyeNow || !havePatch || bytes < 416 || engineProj[0] == 0 || exactRH.v[0][0] == 0) return false;
    const bool uv = uveye_patch(data, bytes);
    float v[12]; wc_read(v, static_cast<char*>(data) + 368, 48);
    const float* X = v; const float* Y = v + 4; const float* Z = v + 8;
    auto dot = [](const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    const float lx = std::sqrt(dot(X, X)), ly = std::sqrt(dot(Y, Y)), lz = std::sqrt(dot(Z, Z));
    if (!(lx > 1e-6f && ly > 1e-6f && lz > 1e-6f) || !std::isfinite(lx + ly + lz)) return uv;
    if (std::fabs(dot(X, Z)) > 2e-3f * lx * lz || std::fabs(dot(Y, Z)) > 2e-3f * ly * lz || std::fabs(dot(X, Y)) > 2e-3f * lx * ly) return uv;
    ++erSeen;
    // SHADOWSIM CBPROBE (LIVE sim 01:24): the shadow pass's axes are ALREADY the exact lens's half-sizes (|X| 1.171 = (tanR - tanL) / 2,
    // |Y| 1.428 = (tanU - tanD) / 2, |Z| 1): only the centre offset is missing. Axes sized for the engine's centred enclosure get the
    // scale too (first build scaled every match by ~0.8 = the head-dependent swim JJ saw). Anything else (shadow-map views) is left alone.
    const float ax = lx / lz, ay = ly / lz;
    const float exX = 1.f / std::fabs(exactRH.v[0][0]), exY = 1.f / std::fabs(exactRH.v[1][1]);
    const float enX = 1.f / std::fabs(engineProj[0]), enY = 1.f / std::fabs(engineProj[5]);
    float sx, sy;
    if (std::fabs(ax / exX - 1.f) < .02f && std::fabs(ay / exY - 1.f) < .02f) { sx = sy = 1.f; ++erExact; }
    else if (std::fabs(ax / enX - 1.f) < .02f && std::fabs(ay / enY - 1.f) < .02f) { sx = enX > 0 ? exX / enX : 1.f; sy = enY > 0 ? exY / enY : 1.f; ++erEnclosure; }
    else { if (erRatioMiss.fetch_add(1) < 4) BVR_LOG("[ac4 eyerays] axes %.4f x %.4f match neither the exact lens %.4f x %.4f nor the enclosure %.4f x %.4f - not patched", ax, ay, exX, exY, enX, enY); return uv; }
    const float gx = (m == 2 || m == 4) ? -1.f : 1.f, gy = (m == 2 || m == 3) ? -1.f : 1.f;
    float o[12]; memcpy(o, v, 48);
    for (int i = 0; i < 3; ++i) { o[i] = X[i] * sx; o[4 + i] = Y[i] * sy; }
    for (int i = 0; i < 3; ++i) o[8 + i] = Z[i] + gx * exactRH.v[2][0] * o[i] + gy * exactRH.v[2][1] * o[4 + i];
    memcpy(static_cast<char*>(data) + 368, o, 48);
    if (erPatched.fetch_add(1) < 4) BVR_LOG("[ac4 eyerays] eye %d: X x%.4f, Y x%.4f, Z += %.4f X' %+.4f Y' (|X| %.4f |Y| %.4f |Z| %.4f)", eyeNow < 0 ? 0 : 1, sx, sy, gx * exactRH.v[2][0], gy * exactRH.v[2][1], lx, ly, lz);
    return true;
}
// REVPROJ (2026-11-26, JJ: lantern light on NPCs differs per eye, steady, resolves up close; LANTERN2: caused by the LENS). The
// deferred omni light (ps D67295D0, g_DeferredOmniLight, drawn after the composite with vs 015F06AE) rebuilds each pixel's view
// position as xy = (ndc + g_ReverseProjectionParams2.xy) * g_ReverseProjectionParams.xy * z ($Globals bytes 336 / 320): Params2 is
// the off-centre term, and the engine leaves it 0 (its own lens is centred). Per eye frame, in every constant upload: Params2.xy =
// (gx P20ex, gy P21ex), Params.xy rescaled from the enclosure to the exact lens if they were sized for the enclosure (EYERAYS rule).
// Fingerprint: Params2.xy ~ 0 and |Params.xy| match the exact lens or the enclosure (+-2 %). `aa ac4 revproj 0|1|2|3|4` = off | ++ |
// -- | +- | -+ (ini RevProj, default 0 until judged in the headset).
std::atomic<int> revProj{1}; std::atomic<unsigned> rpPatched{}, rpMiss{}, rpSeen{}; std::atomic<bool> revProjLoose{false};   // `aa ac4 revprojloose on|off`
bool revproj_patch(void* data, unsigned bytes) {
    const int m = revProj.load(std::memory_order_relaxed);
    if (!m || frameLens.load(std::memory_order_relaxed) != 1 || !eyeNow || !havePatch || bytes < 344 || engineProj[0] == 0 || exactRH.v[0][0] == 0) return false;
    float p[6]; wc_read(p, static_cast<char*>(data) + 320, 24);
    if (!std::isfinite(p[0] + p[1] + p[4] + p[5]) || !(std::fabs(p[0]) > 1e-3f && std::fabs(p[1]) > 1e-3f)) return false;
    // REVPROJ v3 (PSPROBE 00:02, ps D67295D0): the engine DOES fill Params2 per eye (L +0.2285 / R -0.2285, -0.1969) with Params =
    // the exact lens (-0.9416, -1.0174), but the exact lens centre is (0.2425, 0.1932) (EYERAYS, same session): 6 % short sideways
    // = each eye's light pushed toward its own side, growing with distance. Keep the engine's signs, write the exact magnitudes.
    if (std::fabs(p[4]) > 1e-4f || std::fabs(p[5]) > 1e-4f) {
        const float exX = 1.f / std::fabs(exactRH.v[0][0]), exY = 1.f / std::fabs(exactRH.v[1][1]);
        if (std::fabs(std::fabs(p[0]) / exX - 1.f) > .02f || std::fabs(std::fabs(p[1]) / exY - 1.f) > .02f) return false;   // not the exact lens's own params
        const float cx = std::fabs(exactRH.v[2][0]), cy = std::fabs(exactRH.v[2][1]);
        if (std::fabs(std::fabs(p[4]) / cx - 1.f) > .25f || (std::fabs(p[5]) > 1e-4f && std::fabs(std::fabs(p[5]) / cy - 1.f) > .25f)) { if (rpMiss.fetch_add(1) < 4) BVR_LOG("[ac4 revproj] offset %.4f %.4f too far from the exact lens centre %.4f %.4f - left", p[4], p[5], cx, cy); return false; }
        const float sxs = (m == 2 || m == 4) ? -1.f : 1.f, sys = (m == 2 || m == 3) ? -1.f : 1.f;   // mode 1 keeps the engine's signs
        const float o2[2] = {sxs * std::copysign(cx, p[4]), p[5] == 0.f ? 0.f : sys * std::copysign(cy, p[5])};
        memcpy(static_cast<char*>(data) + 336, o2, 8); ++rpSeen;
        if (rpPatched.fetch_add(1) < 4) BVR_LOG("[ac4 revproj] eye %d: engine offset %.4f %.4f -> exact %.4f %.4f (mode %d)", eyeNow < 0 ? 0 : 1, p[4], p[5], o2[0], o2[1], m);
        return true;
    }
    const float ax = std::fabs(p[0]), ay = std::fabs(p[1]);
    const float exX = 1.f / std::fabs(exactRH.v[0][0]), exY = 1.f / std::fabs(exactRH.v[1][1]);
    const float enX = 1.f / std::fabs(engineProj[0]), enY = 1.f / std::fabs(engineProj[5]);
    float sx, sy;
    if (std::fabs(ax / exX - 1.f) < .02f && std::fabs(ay / exY - 1.f) < .02f) sx = sy = 1.f;
    else if (std::fabs(ax / enX - 1.f) < .02f && std::fabs(ay / enY - 1.f) < .02f) { sx = exX / enX; sy = exY / enY; }
    else if (revProjLoose.load(std::memory_order_relaxed) && std::fabs((ax / ay) / (exX / exY) - 1.f) < .03f) sx = sy = 1.f;   // REVPROJ v2: same aspect as a lens, other units: offset only
    else { if (rpMiss.fetch_add(1) < 4) BVR_LOG("[ac4 revproj] params %.4f %.4f match neither the exact lens %.4f %.4f nor the enclosure %.4f %.4f - left", p[0], p[1], exX, exY, enX, enY); return false; }
    ++rpSeen;
    const float gx = (m == 2 || m == 4) ? -1.f : 1.f, gy = (m == 2 || m == 3) ? -1.f : 1.f;
    const float o[6] = {p[0] * sx, p[1] * sy, p[2], p[3], gx * exactRH.v[2][0], gy * exactRH.v[2][1]};
    memcpy(static_cast<char*>(data) + 320, o, 24);
    if (rpPatched.fetch_add(1) < 4) BVR_LOG("[ac4 revproj] eye %d: params %.4f %.4f -> %.4f %.4f, offset %.4f %.4f (mode %d)", eyeNow < 0 ? 0 : 1, p[0], p[1], o[0], o[1], o[4], o[5], m);
    return true;
}
// MOONSRC (2026-11-27, JJ: moon light shafts "slide around with head movement", never fuse; MOONHUNT sim): the screen-space light
// shafts (mask ps 09D41225 / 25EB1198 / 6F637891, radial blur + composite D5CE5961 / CF5C0EA6) start from g_SourcePosition ($Globals
// byte 2064, uv of the moon) which the engine projects through its CENTRED enclosure lens: GPU read-back 0.5161 0.5331 in BOTH eyes
// (sim), = the moon direction's tangents x the enclosure (0.0443 * 0.727 + 0.5 ...). Same direction through THIS eye's exact lens:
// t = (ndc_c + E20) / E00, ndc_e = P00 t - P20 (RH, both projections the same convention), per axis. Fingerprint: byte 2048 =
// g_InvScreenSizeAndAspectRatio (1/w, 1/h, aspect, 1 of the render size) and 2072..2079 == 0; uploads later in the same eye frame
// carrying the engine's value bit-for-bit get the same fix (the blur pass has no screen-size row). `aa ac4 moonsrc 0|1|2`
// (off | exact lens | centre term with the other sign, for A/B), ini MoonSrc, default 1.
std::atomic<int> moonSrc{1}; std::atomic<unsigned> msPatched{}, msSame{};
float msEngine[2]{}, msFixed[2]{}; unsigned msGen{~0u}; int msEye{};
bool moonsrc_patch(void* data, unsigned bytes) {
    const int m = moonSrc.load(std::memory_order_relaxed);
    if (!m || frameLens.load(std::memory_order_relaxed) != 1 || !eyeNow || !havePatch || bytes < 2080 || engineProj[0] == 0 || engineProj[5] == 0 || exactRH.v[0][0] == 0) return false;
    char* b = static_cast<char*>(data);
    float s[4]; wc_read(s, b + 2064, 16);
    if (s[2] != 0.f || s[3] != 0.f || !std::isfinite(s[0] + s[1])) return false;
    const bool sameFrame = msGen == generation && msEye == eyeNow;
    if (sameFrame && s[0] == msEngine[0] && s[1] == msEngine[1]) { memcpy(b + 2064, msFixed, 8); ++msSame; return true; }
    float q[4]; wc_read(q, b + 2048, 16);
    unsigned w{}, h{}; if (!render_dims(w, h) || !w || !h) return false;
    if (q[3] != 1.f || std::fabs(q[0] * float(w) - 1.f) > .02f || std::fabs(q[1] * float(h) - 1.f) > .02f) return false;
    const float g = m == 2 ? -1.f : 1.f;
    const float ncx = 2.f * s[0] - 1.f, ncy = 1.f - 2.f * s[1];
    const float tx = (ncx + engineProj[8]) / engineProj[0], ty = (ncy + engineProj[9]) / engineProj[5];
    const float nex = exactRH.v[0][0] * tx - g * exactRH.v[2][0], ney = exactRH.v[1][1] * ty - g * exactRH.v[2][1];
    const float o[2] = {(nex + 1.f) * .5f, (1.f - ney) * .5f};
    if (!std::isfinite(o[0] + o[1])) return false;
    memcpy(b + 2064, o, 8);
    msGen = generation; msEye = eyeNow; msEngine[0] = s[0]; msEngine[1] = s[1]; msFixed[0] = o[0]; msFixed[1] = o[1];
    if (msPatched.fetch_add(1) < 6) BVR_LOG("[ac4 moonsrc] eye %d: source %.4f %.4f -> %.4f %.4f (mode %d; E00 %.4f E11 %.4f P00 %.4f P11 %.4f P20 %.4f P21 %.4f)",
        eyeNow < 0 ? 0 : 1, s[0], s[1], o[0], o[1], m, engineProj[0], engineProj[5], exactRH.v[0][0], exactRH.v[1][1], exactRH.v[2][0], exactRH.v[2][1]);
    return true;
}
// EYEDIR (2026-11-24, JJ: a ground layer "sort of changes as the camera angle changes, maybe it's a parallax normal" - in BOTH
// lens modes). 52 game shaders read g_EyeDirection ($Globals c39, byte 624: the camera's AIM) instead of each pixel's own direction,
// so a pure head turn changes how those surfaces look (AKN SUITGLOSS3, VR_ESSENTIALS §3). Mode 1: every constant upload whose c39
// equals the eye camera's forward (dot > 0.9995) gets the HEAD-FREE game camera's forward instead. `aa ac4 eyedir game|eye`
// (ini EyeDir, default 0 = as the game) - A/B with JJ.
// EYEDIR v2 (2026-11-25, SSRWIN): JJ's window cloud reflections slide on head TURNS only (leaning: no). The window material
// (VS 0A287EAF / 7D047C1E, PS FD27519B / 03D76FC4, WindowIntParallaxMap) offsets its image by (g_EyeDirection . tangent,
// . bitangent) = camera AIM. v1 rewrote c39 only when it matched this eye's forward within 1.8 deg and JJ saw no change at the
// window; mode 2 ("eyedir all") rewrites c39 in EVERY upload whose c40 lies within 1.5 m of this eye (EYEPOSCB's proven gate =
// a 3D draw's $Globals) when c39 is unit length. edMissV1 counts uploads v1 would have skipped.
std::atomic<int> eyeDirMode{0}; std::atomic<bool> eyeDirGame{false}; std::atomic<unsigned> edPatched{}, edMissV1{}, edObj{};
bool eyedir_patch(void* data, unsigned bytes) {
    if (!eyeDirGame.load(std::memory_order_relaxed) || !eyeNow || !havePatch || bytes < 656) return false;
    float d[4]; wc_read(d, static_cast<char*>(data) + 624, 16);
    const float l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]); if (!(l > .99f && l < 1.01f)) return false;
    const float* ef = eyeCam + 4; const float el = std::sqrt(ef[0] * ef[0] + ef[1] * ef[1] + ef[2] * ef[2]); if (!(el > 1e-4f)) return false;
    if ((d[0] * ef[0] + d[1] * ef[1] + d[2] * ef[2]) / (l * el) < .9995f) {
        if (eyeDirMode.load(std::memory_order_relaxed) < 2) return false;
        // EYEDIR v3 (2026-11-25, cbprobe at the window): per-object draws (window VS 0A287EAF / 7D047C1E) carry c39 / c40 in the
        // OBJECT's coordinates (c40 = (12.6, 0.3, 1.4)); g_World rows sit at c49-c51 (byte 784). aim_world = M a must match this
        // eye's forward; then a' = M^-1 (game forward), same length as a.
        if (bytes >= 832) {
            float m[12]; wc_read(m, static_cast<char*>(data) + 784, 48);
            const float w[3] = {m[0] * d[0] + m[1] * d[1] + m[2] * d[2], m[4] * d[0] + m[5] * d[1] + m[6] * d[2], m[8] * d[0] + m[9] * d[1] + m[10] * d[2]};
            const float wl = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
            if (wl > 1e-4f && std::isfinite(wl) && (w[0] * ef[0] + w[1] * ef[1] + w[2] * ef[2]) / (wl * el) > .9995f) {
                const float* gf = gameMatrix + 4;
                const float a = m[0], b = m[1], c = m[2], dd = m[4], e = m[5], f = m[6], g = m[8], h = m[9], i = m[10];
                const float det = a * (e * i - f * h) - b * (dd * i - f * g) + c * (dd * h - e * g);
                if (std::fabs(det) > 1e-8f) {
                    float o[3] = {((e * i - f * h) * gf[0] + (c * h - b * i) * gf[1] + (b * f - c * e) * gf[2]) / det,
                                  ((f * g - dd * i) * gf[0] + (a * i - c * g) * gf[1] + (c * dd - a * f) * gf[2]) / det,
                                  ((dd * h - e * g) * gf[0] + (b * g - a * h) * gf[1] + (a * e - b * dd) * gf[2]) / det};
                    const float ol = std::sqrt(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]);
                    if (ol > 1e-6f && std::isfinite(ol)) {
                        for (float& v : o) v *= l / ol;
                        memcpy(static_cast<char*>(data) + 624, o, 12);
                        if (edObj.fetch_add(1) < 2) BVR_LOG("[ac4 eyedir] v3 object: aim %.3f %.3f %.3f (world %.3f %.3f %.3f) -> %.3f %.3f %.3f", d[0], d[1], d[2], w[0] / wl, w[1] / wl, w[2] / wl, o[0], o[1], o[2]);
                        ++edPatched; return true;
                    }
                }
            }
        }
        float p[3]; wc_read(p, static_cast<char*>(data) + 640, 12); const float* e = eyeCam + 12;
        const float dx = p[0] - e[0], dy = p[1] - e[1], dz = p[2] - e[2];
        if (!std::isfinite(dx + dy + dz) || dx * dx + dy * dy + dz * dz >= 2.25f) return false;
        if (edMissV1.fetch_add(1) < 3) BVR_LOG("[ac4 eyedir] v2 extra: g_EyeDirection %.3f %.3f %.3f (eye forward %.3f %.3f %.3f)", d[0], d[1], d[2], ef[0] / el, ef[1] / el, ef[2] / el);
    }
    const float* gf = gameMatrix + 4; const float gl = std::sqrt(gf[0] * gf[0] + gf[1] * gf[1] + gf[2] * gf[2]); if (!(gl > 1e-4f)) return false;
    const float o[3] = {gf[0] / gl * l, gf[1] / gl * l, gf[2] / gl * l};
    memcpy(static_cast<char*>(data) + 624, o, 12);
    if (edPatched.fetch_add(1) < 2) BVR_LOG("[ac4 eyedir] eye %d: g_EyeDirection %.3f %.3f %.3f -> game camera %.3f %.3f %.3f", eyeNow < 0 ? 0 : 1, d[0], d[1], d[2], o[0], o[1], o[2]);
    return true;
}
// MATCAP: this eye frame's camera axes (right, forward, up rows of the eye camera) and the head-free game camera's.
bool camera_axes_impl(float eye[9], float game[9], float pos[3]) {
    if (!eyeNow || !havePatch) return false;
    for (int k = 0; k < 3; ++k) pos[k] = eyeCam[12 + k];
    for (int r = 0; r < 3; ++r) for (int k = 0; k < 3; ++k) { eye[r * 3 + k] = eyeCam[r * 4 + k]; game[r * 3 + k] = gameMatrix[r * 4 + k]; }
    auto nrm = [](float* v) { const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); if (l > 1e-6f) for (int k = 0; k < 3; ++k) v[k] /= l; };
    for (int r = 0; r < 3; ++r) { nrm(eye + r * 3); nrm(game + r * 3); }
    return true;
}
// EYEPOSCB (2026-11-24): EYEPOS (camera object) did not reach the lighting constants - they come from a pool of 2 KB CPU blocks
// (findvec: copies every 0x800; memcpy 0xF29F46). So the position slots are set at upload: in eye frames, any $Globals-sized upload
// whose c40 (g_EyePosition, byte 640) lies within 1.5 m of this eye gets this eye's exact position there, and in c16 (256, VS
// g_EyeWorldPosition_Resolve) / c14 (224, VS g_EyeWorldPosition) when those are near too. Reads 12 bytes per upload (cheap check).
// `aa ac4 eyeposcb on|off` (ini EyePosCb, default on). Verify: cbprobe c40 differs by the IPD between eye frames.
std::atomic<bool> eyePosCb{true}; std::atomic<unsigned> epcPatched{};
bool eyepos_cb(void* data, unsigned bytes) {
    if (!eyePosCb.load(std::memory_order_relaxed) || !eyeNow || !havePatch || bytes < 656) return false;
    const float* e = eyeCam + 12; char* b = static_cast<char*>(data);
    auto near_eye = [&](int off) { float v[3]; wc_read(v, b + off, 12); const float dx = v[0] - e[0], dy = v[1] - e[1], dz = v[2] - e[2]; return std::isfinite(dx + dy + dz) && dx * dx + dy * dy + dz * dz < 2.25f; };
    if (!near_eye(640)) return false;
    memcpy(b + 640, e, 12);
    if (near_eye(256)) memcpy(b + 256, e, 12);
    if (near_eye(224)) memcpy(b + 224, e, 12);
    ++epcPatched; return true;
}
// REFLCAM (2026-12-02, JJ: "water reflections are still not at the right depth"). LIVE probe 22:48 (cbprobe EEA1CCC7, re/
// ac4vr_2026-12-02_reflprobe): the planar reflection's per-draw g_WorldViewProj (c41-c44, byte 656; same offset in all 8 reflection
// vertex shaders) is built from a camera at the OTHER eye's mirrored position (null vector of the x/y/w rows through g_World c49-51
// = 6-8 cm from this eye's mirror point, ~1.5 cm from the other eye's), while c16 (g_EyeWorldPosition_Resolve) is this eye's = the
// reflection's eyes are swapped -> wrong depth. Fix at upload: every $Globals upload with the water clip plane (g_ClipPlane c18,
// byte 288 = (0,0,+-1,w)) in an eye frame: recover the camera C used, and move it to this eye's mirror point (mode 1) or halfway
// (mode 2) by a translation inside WVP: M' = M * T(u), u = L^-1 (C_used - C_want) (L = g_World 3x3). Mode 0 measures only.
// `aa ac4 reflcam 0|1|2` (ini ReflCam, default 1). Log "[ac4 reflcam]": mean offset C_used -> this eye's mirror point per eye.
std::atomic<int> reflCam{1}; std::atomic<unsigned> rcSeen{}, rcPatched{}, rcFar{}, rcBad{}; std::atomic<unsigned> rcN[2]{}; std::atomic<int> rcSumMm[2]{};
bool reflcam_patch(void* data, unsigned bytes) {
    if (!eyeNow || !havePatch || bytes < 848) return false;
    char* b = static_cast<char*>(data); float cp[4]; wc_read(cp, b + 288, 16);
    if (!(std::fabs(cp[0]) < 1e-3f && std::fabs(cp[1]) < 1e-3f && std::fabs(std::fabs(cp[2]) - 1.f) < 1e-3f)) return false;
    ++rcSeen;
    alignas(16) float m[16], w[12]; wc_read(m, b + 656, 64); wc_read(w, b + 784, 48);
    const float a = w[0], bb = w[1], c = w[2], d = w[4], e = w[5], f = w[6], g = w[8], h = w[9], i = w[10];
    const float det = a * (e * i - f * h) - bb * (d * i - f * g) + c * (d * h - e * g);
    if (!std::isfinite(det) || std::fabs(det) < 1e-4f || std::fabs(det) > 1e4f) { ++rcBad; return false; }
    // camera in object space: null vector of rows x (0), y (1), w (3) of M
    const float* r0 = m; const float* r1 = m + 4; const float* r3 = m + 12;
    auto det3 = [&](int c0, int c1, int c2) { return r0[c0] * (r1[c1] * r3[c2] - r1[c2] * r3[c1]) - r0[c1] * (r1[c0] * r3[c2] - r1[c2] * r3[c0]) + r0[c2] * (r1[c0] * r3[c1] - r1[c1] * r3[c0]); };
    double n4[4] = {det3(1, 2, 3), -det3(0, 2, 3), det3(0, 1, 3), -det3(0, 1, 2)};
    if (!std::isfinite(n4[3]) || std::fabs(n4[3]) < 1e-12) { ++rcBad; return false; }
    const double o[3] = {n4[0] / n4[3], n4[1] / n4[3], n4[2] / n4[3]};
    const double cu[3] = {w[0] * o[0] + w[1] * o[1] + w[2] * o[2] + w[3], w[4] * o[0] + w[5] * o[1] + w[6] * o[2] + w[7], w[8] * o[0] + w[9] * o[1] + w[10] * o[2] + w[11]};
    // REFLCAM v2 (LIVE 23:24: v1 measured 0.0 cm and moved nothing - the reflection pass is uploaded BEFORE this frame's SetCamera,
    // so eyeCam still held the previous (other) eye, the same one the engine used; cbprobe after v1: still 6 cm off c16). Target = the
    // eye position the draw itself carries (c16, byte 256, g_EyeWorldPosition_Resolve: equals the main draws' eye in the same frame),
    // when it lies within 0.5 m of the head. Mode 3 = v1 (eyeCam).
    const int mode0 = reflCam.load(std::memory_order_relaxed);
    float c16[3]; wc_read(c16, b + 256, 12);
    const float* ep = c16;
    { const float* h = eyeCam + 12; const float dx = c16[0] - h[0], dy = c16[1] - h[1], dz = c16[2] - h[2];
      if (mode0 == 3 || !std::isfinite(dx + dy + dz) || dx * dx + dy * dy + dz * dz > .25f) { if (mode0 != 3) { ++rcBad; return false; } ep = h; } }
    const double hgt = -cp[3] / cp[2];
    double want[3] = {ep[0], ep[1], 2.0 * hgt - ep[2]};
    double dl[3] = {cu[0] - want[0], cu[1] - want[1], cu[2] - want[2]};
    const double dist = std::sqrt(dl[0] * dl[0] + dl[1] * dl[1] + dl[2] * dl[2]);
    if (!std::isfinite(dist) || dist > .5) { ++rcFar; return false; }
    { const int k = eyeNow < 0 ? 0 : 1; ++rcN[k]; rcSumMm[k] += int(dist * 1000.0); }
    const int mode = mode0; if (mode == 0) return false;
    if (mode == 2) for (double& v : dl) v *= .5;
    // u = L^-1 dl (object-space translation)
    const double u[3] = {((e * i - f * h) * dl[0] + (c * h - bb * i) * dl[1] + (bb * f - c * e) * dl[2]) / det,
                         ((f * g - d * i) * dl[0] + (a * i - c * g) * dl[1] + (c * d - a * f) * dl[2]) / det,
                         ((d * h - e * g) * dl[0] + (bb * g - a * h) * dl[1] + (a * e - bb * d) * dl[2]) / det};
    for (int r = 0; r < 4; ++r) { const float t = float(m[r * 4 + 3] + m[r * 4] * u[0] + m[r * 4 + 1] * u[1] + m[r * 4 + 2] * u[2]); memcpy(b + 656 + 16 * r + 12, &t, 4); }
    if (rcPatched.fetch_add(1) < 3) BVR_LOG("[ac4 reflcam] eye %d: reflection camera %.3f %.3f %.3f -> %.3f %.3f %.3f (moved %.1f cm, mode %d)", eyeNow, cu[0], cu[1], cu[2], cu[0] - dl[0], cu[1] - dl[1], cu[2] - dl[2], dist * 100.0, mode);
    return true;
}
// CBSKIP (2026-11-26 PERF4 profile, sim: wc_read 4.3 % + eyerays 2.2 % + eyedir 2.2 % of the render thread = every one of ~460 000
// uploads/s read and rejected). Per constant buffer: once it has failed 32 checks without ever being patched, it is checked only
// 1 time in 64 (so a buffer that starts carrying patchable data is picked up within a fraction of a second); a buffer that was
// patched even once is always checked. Lock-free open-addressed table (a heuristic; races only cost a check). `aa ac4 cbskip on|off`.
std::atomic<bool> cbSkip{true}; std::atomic<unsigned> cbSkipped{}, cbChecked{};
struct CbSlot { std::atomic<uintptr_t> key{}; std::atomic<uint32_t> fails{}; std::atomic<uint32_t> hits{}; };
CbSlot cbSlots[8192];
CbSlot* cb_slot(const void* r) {
    const uintptr_t k = uintptr_t(r); uint32_t h = uint32_t((k >> 4) * 2654435761u) & 8191;
    for (int i = 0; i < 16; ++i, h = (h + 1) & 8191) {
        const uintptr_t cur = cbSlots[h].key.load(std::memory_order_relaxed);
        if (cur == k) return &cbSlots[h];
        if (!cur) { uintptr_t z = 0; if (cbSlots[h].key.compare_exchange_strong(z, k) || z == k) return &cbSlots[h]; }
    }
    return nullptr;
}
bool cb_patch_all(ID3D11Resource* r, void* d, unsigned n) {
    CbSlot* s = cbSkip.load(std::memory_order_relaxed) && r ? cb_slot(r) : nullptr;
    if (s && !s->hits.load(std::memory_order_relaxed)) { const uint32_t f = s->fails.load(std::memory_order_relaxed);
        if (f >= 32 && ((f - 32) & 63) != 0) { s->fails.store(f + 1, std::memory_order_relaxed); ++cbSkipped; return false; } }
    ++cbChecked;
    const bool a = eyedir_patch(d, n), p = eyepos_cb(d, n), rp = revproj_patch(d, n), ms = moonsrc_patch(d, n), rc = reflcam_patch(d, n); const bool any = eyerays_patch(r, d, n) || a || p || rp || ms || rc;
    if (s) { if (any) s->hits.store(1, std::memory_order_relaxed); else s->fails.fetch_add(1, std::memory_order_relaxed); }
    return any;
}
// After the engine built its projection for this eye (from the enclosing fov): the exact lens, kept in the camera.
void finish_frame_camera(void* cam) {
    // MENUSHAPE: every flat frame (menus / title / loads: shown on the 16:9 flat screen). Not gated on stereo_active(): that is
    // true whenever the headset tracks, menus included (first run: only the 2 frames before tracking were shaped).
    if (!eyeNow && menuShape.load() && cam) {
        float p[16]; if (!read(static_cast<char*>(cam) + kCamProj, p, 64) || p[0] == 0 || p[5] == 0) return;
        if (menuShape.load() == 2) {   // 2: the built projection widened to 16:9 after EVERY rebuild (the engine rebuilds ~2x a frame)
            if (!menuProjWritten) memcpy(menuSavedProj, p, 64);
            p[0] = (p[0] < 0 ? -1.f : 1.f) * std::fabs(p[5]) / menuAspect; memcpy(static_cast<char*>(cam) + kCamProj, p, 64); menuProjWritten = true;
        }
        const float got = std::fabs(p[5] / p[0]);   // self-check: the aspect the renderer now gets
        ++menuFrames; if (std::fabs(got - menuAspect) < .01f) ++menuShaped;
        static unsigned logs{}; if (logs++ < 3) BVR_LOG("[ac4 menushape] mode %d: menu projection aspect %.3f (wanted %.3f)", menuShape.load(), got, menuAspect);
        return;
    }
    if (!eyeNow || !havePatch) return;
    const int e = eyeNow < 0 ? 0 : 1, ce = sameEye.load() ? 0 : e; const float* a = pose.angles[ce];
    read(static_cast<char*>(cam) + kCamProj, engineProj, 64);
    // Right-handed (w = -z): left-handed copy = row 2 negated (ACB), exact lens, back to RH.
    M p{}; memcpy(&p, engineProj, 64); M lh = p; for (int j = 0; j < 4; ++j) lh.v[2][j] = -p.v[2][j];
    M ex = math::projection(lh, a);
    unsigned w{}, h{}; render_dims(w, h); float jx = 0, jy = 0;
    if (w && h && dlss::jitter(generation, w, h, jx, jy)) {
        if (::bvr::ac4::fx::tag_jitter_hold()) { jx = jy = 0; }   // TAGJIT mode 2: no DLSS nudge while the tag glow is drawn (DLSS is told 0 too: c.jitterX below)
        ex.v[2][0] += 2 * jx / float(w); ex.v[2][1] -= 2 * jy / float(h);
    }
    lastJx.store(jx, std::memory_order_relaxed); lastJy.store(jy, std::memory_order_relaxed); lastJw = w; lastJh = h;   // TAGJIT mode 1 reads these
    exactRH = ex; for (int j = 0; j < 4; ++j) exactRH.v[2][j] = -ex.v[2][j];
    // REFLLENS (2026-12-01): the planar water reflection is drawn through the engine's CENTRED lens (engineProj) while the eye uses the
    // exact off-centre one; for RH projections ndc = -P00 x/z - P20, so ndc_exact = (Pe00/Pc00) ndc_centred - Pe20 (y likewise).
    if (std::fabs(engineProj[0]) > 1e-4f && std::fabs(engineProj[5]) > 1e-4f) {
        reflMap[0] = exactRH.v[0][0] / engineProj[0]; reflMap[1] = -exactRH.v[2][0]; reflMap[2] = exactRH.v[1][1] / engineProj[5]; reflMap[3] = -exactRH.v[2][1];
        if (centredLens.load() || frameLens.load() >= 2) { reflMap[0] = reflMap[2] = 1.f; reflMap[1] = reflMap[3] = 0.f; } reflMapOk = true; }
    if (frameLens.load() == 2) {   // TURNEDEYE: the engine's centred lens IS the picture; tell the runtime the turn + rendered angles
        const float tv = 1.f / std::fmax(engineProj[5], 1e-4f), th = 1.f / std::fmax(engineProj[0], 1e-4f);
        frameTh = th; frameTv = tv;
        const float fov[4] = {-std::atan(th), std::atan(th), std::atan(tv), -std::atan(tv)};
        vr::set_eye_override(e, true, frameTurn.q, fov);
        static unsigned tl{}; if (tl++ < 2) BVR_LOG("[ac4 lens] TURNED eye %d: turn q %.4f %.4f %.4f %.4f, rendered half-angles %.2f x %.2f deg (lens L %.1f R %.1f U %.1f D %.1f)",
            e, frameTurn.q[0], frameTurn.q[1], frameTurn.q[2], frameTurn.q[3], std::atan(th) * 57.2958f, std::atan(tv) * 57.2958f, a[0] * 57.2958f, a[1] * 57.2958f, a[2] * 57.2958f, a[3] * 57.2958f);
    } else vr::set_eye_override(e, false, nullptr, nullptr);
    if (centredLens.load() || frameLens.load() >= 2) {   // LENSDIAG / TURNED: the engine's centred enclosure
        M l2{}; memcpy(&l2, engineProj, 64); for (int j = 0; j < 4; ++j) l2.v[2][j] = -l2.v[2][j];
        // TURNJITTER (2026-11-21): DLSS is told jx / jy, so the turned lens must carry that offset too (it was dropped here).
        if (jx != 0 || jy != 0) { l2.v[2][0] += 2 * jx / float(w); l2.v[2][1] -= 2 * jy / float(h); }
        ex = l2; exactRH = l2; for (int j = 0; j < 4; ++j) exactRH.v[2][j] = -l2.v[2][j];
    }
    if (camWritten && lensHold) memcpy(static_cast<char*>(cam) + kCamProj, &exactRH, 64);
    // RAYFIX: the passes that rebuild positions from depth (deferred sun shadows, AO ...) read camera +0x1B8 / +0x1BC
    // (-1/P00, -1/P11 of the ENCLOSURE the rebuild used) and +0x1C0 / +0x1C4 (0 = centred). The picture uses the exact
    // off-centre lens: give them its scales and centre offsets (x_view = z * (ndc * c + o), o = -P20 / P00 for RH).
    if (camWritten && rayFix && exactRH.v[0][0] != 0 && exactRH.v[1][1] != 0) {
        float* r = reinterpret_cast<float*>(static_cast<char*>(cam) + 0x1B8);
        if (!raysWritten) { memcpy(savedRays, r, 16); raysWritten = true; }
        const float cx = -1.f / exactRH.v[0][0], cy = -1.f / exactRH.v[1][1];
        const float sg = float(raySign.load());
        const float v[4] = {cx, cy, sg * cx * exactRH.v[2][0], sg * cy * exactRH.v[2][1]};
        static unsigned logs{}; if (logs++ < 8) BVR_LOG("[ac4 rayfix] eye %d: rays %.4f %.4f %.4f %.4f -> %.4f %.4f %.4f %.4f", e, r[0], r[1], r[2], r[3], v[0], v[1], v[2], v[3]);
        memcpy(r, v, 16);
    }
    Camera c{}; c.view = view_lh(eyeCam); c.projection = ex; memcpy(c.angles, a, sizeof c.angles); c.unitsPerMetre = worldScale.load();
    c.generation = generation; c.eye = e; c.width = c.inputWidth = w; c.height = c.inputHeight = h; c.valid = true; c.centred = false; c.jitterX = jx; c.jitterY = jy;
    c.afw = afwFrame;
    if ((afwFrame || (loadFrame && loadAfw.load(std::memory_order_relaxed) && (afw::on() || afw::load_always()))) && w && h) {   // AFW (+ LOADAFW load frames): the drawn eye's lens (jittered + not) and the other eye's camera from the same head sample
        M unj = ex; unj.v[2][0] -= 2 * jx / float(w); unj.v[2][1] += 2 * jy / float(h);
        const int o = e ^ 1, oe = sameEye.load() ? 0 : o;
        alignas(16) float oc[16];
        eye_matrix(gameMatrix, frameLens.load() == 2 ? turned_pose(pose.eyes[oe], turn_for(pose.angles[oe])) : pose.eyes[oe], worldScale.load(), oc);
        const M ov = view_lh(oc);
        // turned eyes / centred: both eyes use the same centred enclosure (mirror-symmetric turn) = the engine's own lens
        const M op = (centredLens.load() || frameLens.load() >= 2) ? lh : math::projection(lh, pose.angles[oe]);
        ++afwSlot;
        afw::set_camera_pass(afwSlot, e, &c.view.v[0][0], &ex.v[0][0], &unj.v[0][0], &ov.v[0][0], &op.v[0][0], int(w), int(h), c.crop, w, h);
        afw::set_render_slot(afwSlot); afw::note_drawn(e);
    }
    current = c;
    vr::set_rendered_hfov(2 * std::atan(std::fmax(-std::tan(a[0]), std::tan(a[1]))) * 57.29578f); vr::publish_gameplay_view(true);
    static unsigned logs{}; if (logs++ < 4) BVR_LOG("[ac4 camera] eye %d gen %u (%s) game pos %.3f %.3f %.3f fov %.4f eye pos %.3f %.3f %.3f | engine P %.4f %.4f %.4f %.4f / %.4f | exact %.4f %.4f %.4f %.4f | lens l %.3f r %.3f u %.3f d %.3f",
        e, generation, viaSetup ? "view setup" : "SetCamera", gameMatrix[12], gameMatrix[13], gameMatrix[14], gameFov, eyeCam[12], eyeCam[13], eyeCam[14],
        engineProj[0], engineProj[5], engineProj[10], engineProj[14], exactRH.v[0][0], exactRH.v[1][1], exactRH.v[2][0], exactRH.v[2][1], a[0], a[1], a[2], a[3]);
}
// FULLVIEW per caller (2026-11-23, JJ: "The in-game HUD is being cropped at the bottom. Half of the mini-map is being cropped out";
// "The map screen is being cropped at the bottom too"): with every request widened, the HUD lays itself out in the 16:9 band but
// anchors the minimap / map to the widened (full eye height) rectangle - half of it below the sheet. Live A/B (fullview off): the
// game letterboxes and draws the whole HUD correctly inside the band. Mode 2 (default) widens only the camera rebuild's request
// (0x8AB3B0 -> call at 0x8AB3F1); the HUD keeps the 16:9 band and the HUD quad shows that band (vr::set_hud_crop_to_aspect).
struct VrCaller { uintptr_t ret; unsigned calls, forced; int mode; }; VrCaller vrCallers[12]{}; SRWLOCK vrcLock = SRWLOCK_INIT;
unsigned g_b8off{};
void __fastcall viewRect_h(void* cam, void* edx, float* out, const int* mode) {
    if (g_b8off & 4) {   // bisect: the 2351 code exactly
        if (forceFull && mode && (*mode == 1 || *mode == 2 || *mode == 3)) { static const int full = 0; ++viewRectForced; viewRectO(cam, edx, out, &full); return; }
        viewRectO(cam, edx, out, mode); return; }
    const uintptr_t ret = uintptr_t(_ReturnAddress()) - base + 0x400000;
    const bool cropMode = mode && (*mode == 1 || *mode == 2 || *mode == 3);
    const int fm = forceFull ? fullMode.load() : 0;
    const bool force = cropMode && (fm == 1 || (fm == 2 && ret == 0x8AB3F6));   // (mode 2 never fires: the only caller is 0x8AA902)
    AcquireSRWLockExclusive(&vrcLock);
    { int i = 0; for (; i < 12 && vrCallers[i].ret && vrCallers[i].ret != ret; ++i) {}
      if (i < 12) { if (!vrCallers[i].ret) { vrCallers[i].ret = ret; BVR_LOG("[ac4 viewrect] new caller %08X mode %d", unsigned(ret), mode ? *mode : -1); }
                    ++vrCallers[i].calls; if (force) ++vrCallers[i].forced; vrCallers[i].mode = mode ? *mode : -1; } }
    ReleaseSRWLockExclusive(&vrcLock);
    if (force) { static const int full = 0; ++viewRectForced;
        // The band is computed, not asked for: a second call with the crop mode switched the game's HUD to its letterbox path
        // (no HUD sheet, 2026-11-23 sim). Mode 1 = 4:3, 2 / 3 = 16:9 band, centred, full width (fractions of the picture).
        if (cam && out == reinterpret_cast<float*>(static_cast<char*>(cam) + 0x74)) { unsigned w{}, h{}; if (render_dims(w, h) && w && h) {
            const float a = *mode == 1 ? 4.f / 3.f : 16.f / 9.f; const float bh = std::fmin(1.f, float(w) / a / float(h));
            tsBand[0] = 0; tsBand[1] = (1 - bh) * .5f; tsBand[2] = 1; tsBand[3] = bh; tsCam = cam; } }
        viewRectO(cam, edx, out, &full); return; }
    viewRectO(cam, edx, out, mode);
    // Mode 3 (TIMESPLIT): the camera keeps the game's 16:9 band (+0x74..+0x83: x, y, w, h) for everyone (HUD, screen projection),
    // and we remember the full-eye rectangle; the view rebuild and the entity culling build see the full one only during their call.
    if (fm == 3 && cropMode && cam && out == reinterpret_cast<float*>(static_cast<char*>(cam) + 0x74)) {
        static const int full = 0; float f[4]{}; viewRectO(cam, edx, f, &full);
        memcpy(tsFull, f, 16); memcpy(tsBand, out, 16); tsCam = cam; ++viewRectForced;
    }
}
// FOVARG (2026-11-21, JJ in the headset: "The stereo view in the game is shearing and warping when I move my head around"):
// the rebuild takes its fov as an ARGUMENT that its caller read from the camera (+0x40) BEFORE this hook ran, so the frame's
// FIRST rebuild was made with the old (CULLHEAD-wide, 54 deg) fov while the second got ours (46 deg) - log: engine P 0.7771
// then 0.9739 for the same eye. Any argument equal to the camera's fov before our write is replaced by the eye's fov, so every
// rebuild of the eye's frame uses the declared lens (FAIL-STR-009, ACUVR U3 same symptom). `aa ac4 fovarg on|off`.
std::atomic<bool> fovArg{true}; std::atomic<unsigned> fovArgSubs{}, setupMismatch{}, setupMatch{};
float firstSetupP0{};
// FOVLATE (2026-11-24, TURNMARGIN LIVE: +10 % "helped, but still wasn't perfect"): angled eyes write the camera a fov that just
// covers the eye's window; game workers snapshot camera +0x40 during the frame (0x95DF2B, 0x95E2B4, 0x718C7A) and leave people
// past the outer corner unposed. After the engine has BUILT the eye's projection, the camera's fov field gets the wide fov covering
// both eyes (x cull scale) for every later reader; the picture keeps its projection. Any later rebuild in the same eye frame gets
// the eye fov back (field + any argument equal to the wide value), so the self-check "rebuilds DIFFERING" stays 0.
std::atomic<bool> fovLate{false}; std::atomic<unsigned> fovLateWrites{}, fovLateRestores{};
float lateEyeFov{}, lateWideFov{}; bool lateWritten{};
void viewSetup_inner(void* cam, void* edx, A15);
void __fastcall viewSetup_h(void* cam, void* edx, A15) { RectSwap rs(cam); viewSetup_inner(cam, edx, P15); }
void viewSetup_inner(void* cam, void* edx, A15) {
    if (inCullPrep) { viewSetupO(cam, edx, P15); return; }   // the animation-culling frustum build, not a render
    ++viewSetups; lastCam = cam;
    float before = 0; if (cam) read(static_cast<char*>(cam) + kCamFov, &before, 4);
    const bool first = cam && !frameStarted;
    if (first) lateWritten = false;
    if (!first && cam && cam == frameCam && lateWritten) {   // FOVLATE: a later rebuild of this eye frame builds with the eye fov
        memcpy(static_cast<char*>(cam) + kCamFov, &lateEyeFov, 4); lateWritten = false; ++fovLateRestores;
        unsigned* args[15] = {&a1, &a2, &a3, &a4, &a5, &a6, &a7, &a8, &a9, &a10, &a11, &a12, &a13, &a14, &a15};
        unsigned wb, eb; memcpy(&wb, &lateWideFov, 4); memcpy(&eb, &lateEyeFov, 4);
        for (int i = 0; i < 15; ++i) if (*args[i] == wb) *args[i] = eb;
    }
    if (first) begin_frame_camera(cam, true);
    if (cam && cam == frameCam && camWritten && fovArg.load()) {
        float now = 0; read(static_cast<char*>(cam) + kCamFov, &now, 4);
        unsigned* args[15] = {&a1, &a2, &a3, &a4, &a5, &a6, &a7, &a8, &a9, &a10, &a11, &a12, &a13, &a14, &a15};
        unsigned oldBits, newBits; memcpy(&oldBits, &before, 4); memcpy(&newBits, &now, 4);
        if (first && oldBits != newBits && before > .1f && before < 3.f)
            for (int i = 0; i < 15; ++i) if (*args[i] == oldBits) {
                *args[i] = newBits;
                if (fovArgSubs.fetch_add(1) < 4) BVR_LOG("[ac4 lens] FOVARG: rebuild argument %d fov %.4f -> %.4f (the caller read the camera before our write)", i + 1, before, now);
            }
    }
    viewSetupO(cam, edx, P15);
    if (cam && cam == frameCam && viaSetup) {
        finish_frame_camera(cam);
        // Self-check: every rebuild of one eye's frame must end with the same projection (P00).
        if (first) firstSetupP0 = engineProj[0];
        else if (eyeNow && havePatch) { if (std::fabs(engineProj[0] - firstSetupP0) > 1e-4f) { if (setupMismatch.fetch_add(1) < 4) BVR_LOG("[ac4 lens] rebuilds DIFFER within one eye frame: P00 %.4f then %.4f", firstSetupP0, engineProj[0]); } else ++setupMatch; }
        if (fovLate.load() && eyeNow && havePatch && camWritten && frameLens.load() == 2) {
            float eye = 0; read(static_cast<char*>(cam) + kCamFov, &eye, 4);
            const float wide = std::fmax(eye, wide_fov_for(cam));
            if (eye > .1f && eye < 3.f && wide > eye) { lateEyeFov = eye; lateWideFov = wide; memcpy(static_cast<char*>(cam) + kCamFov, &wide, 4); lateWritten = true;
                if (fovLateWrites.fetch_add(1) < 2) BVR_LOG("[ac4 lens] FOVLATE: camera fov %.4f -> %.4f after the eye projection was built", eye, wide); }
        }
    }
}

void __fastcall setCamera_h(void* self, void* edx, void* rs, void* vp, void* cam) {
    ++setCameraCalls; lastCam = cam; lastRs = rs;
    const uintptr_t ret = uintptr_t(_ReturnAddress()); note_caller(ret, cam);
    trace("setcamera", ret - base + 0x400000, uintptr_t(cam));
    if (!cam) { setCameraO(self, edx, rs, vp, cam); return; }
    if (!frameStarted) { begin_frame_camera(cam, false); finish_frame_camera(cam); }
    if (cam != frameCam) ++otherCamCalls;
    if (!havePatch || eyeNow == 0 || cam != frameCam) { setCameraO(self, edx, rs, vp, cam); return; }
    // The renderer's copy always gets the eye rows + the exact lens (already in the camera on the view-setup path).
    alignas(16) float savedM[16], savedP[16];
    float* m = static_cast<float*>(cam); float* p = reinterpret_cast<float*>(static_cast<char*>(cam) + kCamProj);
    memcpy(savedM, m, 64); memcpy(savedP, p, 64);
    memcpy(m, eyeCam, 64); memcpy(p, &exactRH, 64); ++eyeCalls;
    setCameraO(self, edx, rs, vp, cam);
    memcpy(m, savedM, 64); memcpy(p, savedP, 64);
}

// COUNTERS (2026-11-21, B2 lead: birds missing / frozen in the RIGHT eye only = a per-frame double buffer whose second slot the
// held frame never refreshes): `aa ac4 counters` snapshots the exe's .data (RVA 0x2343000, 0x26FEFE0) now and again 120 frames
// later, then logs dwords that rose by exactly the frame count (per-render counters) or the update-frame count (holds).
constexpr uintptr_t kDataRva = 0x2343000, kDataSize = 0x26FEFE0;
std::atomic<int> counterStage{0}; uint32_t* counterSnap{}; unsigned counterFrames0{}, counterHolds0{};
void counters_tick() {
    const int st = counterStage.load(); if (!st) return;
    const uint32_t* d = reinterpret_cast<const uint32_t*>(base + kDataRva); const size_t n = kDataSize / 4;
    if (st == 1) {
        if (!counterSnap) counterSnap = static_cast<uint32_t*>(VirtualAlloc(nullptr, kDataSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!counterSnap || !read(d, counterSnap, kDataSize)) { BVR_LOG("[ac4 counters] snapshot FAILED"); counterStage = 0; return; }
        counterFrames0 = frames.load(); counterHolds0 = holds.load(); counterStage = 2; BVR_LOG("[ac4 counters] first snapshot taken"); return;
    }
    const unsigned df = frames.load() - counterFrames0, dh = holds.load() - counterHolds0;
    if (df < 120) return;
    counterStage = 0;
    unsigned shownF = 0, shownH = 0;
    BVR_LOG("[ac4 counters] after %u frames (%u update frames): dwords rising by the frame count (F) or the update count (U)", df, dh);
    for (size_t i = 0; i < n; ++i) {
        uint32_t now = 0; if (!read(d + i, &now, 4)) continue;
        const uint32_t delta = now - counterSnap[i];
        const bool f = delta == df || delta == df + 1 || delta == df - 1, u = dh && (delta == dh || delta == dh + 1 || delta == dh - 1);
        if (f && shownF < 40) { ++shownF; BVR_LOG("[ac4 counters]  F %08X = %u (was %u)", unsigned(0x400000 + kDataRva + i * 4), now, counterSnap[i]); }
        else if (u && shownH < 40) { ++shownH; BVR_LOG("[ac4 counters]  U %08X = %u (was %u)", unsigned(0x400000 + kDataRva + i * 4), now, counterSnap[i]); }
    }
    BVR_LOG("[ac4 counters] done: %u per-frame, %u per-update-frame candidates", shownF, shownH);
}
// PARITY (B3, 2026-11-21): the frame counters found by COUNTERS (all +1 per frame; 0x4DCEEDC / EE0 lag 19 = GPU-done, excluded).
// `aa ac4 parity L|R [all|<hex>]` makes that eye's frame see the OTHER eye's counter values (-1 for the frame, +1 back at its end),
// so both eyes of a pair read the same per-frame double-buffer slot. `aa ac4 parity off`. Judge: `aa fx census on` L == R; JJ: birds.
const uintptr_t kCounterVa[8] = {0x2AC17E4, 0x4DCEE0C, 0x4DCEE10, 0x4DCF06C, 0x4DCF070, 0x4DD2180, 0x4DD23C8, 0x4DD9688};
std::atomic<int> parityEye{0}; std::atomic<unsigned> parityMask{0}; unsigned parityApplied{}; std::atomic<unsigned> parityFrames{};
void parity_begin(bool left) {
    parityApplied = 0; const int pe = parityEye.load(); if (!pe || !stereo_active()) return;
    if ((pe < 0) != left) return;
    const unsigned m = parityMask.load();
    for (int i = 0; i < 8; ++i) if (m & (1u << i)) { uint32_t* c = reinterpret_cast<uint32_t*>(va(kCounterVa[i])); uint32_t v; if (read(c, &v, 4)) { __try { *c = v - 1; parityApplied |= 1u << i; } __except (EXCEPTION_EXECUTE_HANDLER) {} } }
    if (parityApplied) ++parityFrames;
}
void parity_end() {
    for (int i = 0; i < 8; ++i) if (parityApplied & (1u << i)) { uint32_t* c = reinterpret_cast<uint32_t*>(va(kCounterVa[i])); __try { *c += 1; } __except (EXCEPTION_EXECUTE_HANDLER) {} }
    parityApplied = 0;
}
void frame_edge() {
    counters_tick();
    parity_end();
    ++frames;
    // The game's own camera back (only the camera this frame used, between its rebuild and this Present: ACB TRAVELSAFE rule).
    if (camWritten && frameCam && loadOwnSaved) { memcpy(gameMatrix, loadOwnMatrix, 64); gameFov = loadOwnFov; }   // LOADCAM: the game gets its own camera back
    loadOwnSaved = false;
    if (camWritten && frameCam) { memcpy(frameCam, gameMatrix, 64); memcpy(static_cast<char*>(frameCam) + kCamFov, &gameFov, 4); memcpy(static_cast<char*>(frameCam) + kCamProj, engineProj, 64); }
    if (raysWritten && frameCam) memcpy(static_cast<char*>(frameCam) + 0x1B8, savedRays, 16);
    raysWritten = false;
    if (menuAspectWritten && frameCam) memcpy(static_cast<char*>(frameCam) + kCamAspect, &menuSavedAspect, 4);
    if (menuProjWritten && frameCam) memcpy(static_cast<char*>(frameCam) + kCamProj, menuSavedProj, 64);
    menuAspectWritten = menuProjWritten = false;
    // CULLHEAD: the camera system's write left the head pose + wide fov; the game's own values go back for gameplay code.
    if (!camWritten && haveSys && sysCam && sysHeadWritten.exchange(false)) {   /* AUDIT R4: only after THIS frame's head write (was a lifetime counter = writes on every flat Present) */ memcpy(sysCam, sysMatrix, 64); memcpy(static_cast<char*>(sysCam) + kCamFov, &sysFov, 4); }
    camWritten = false;
    const bool wasLeft = frameIsLeft && eyeNow < 0;
    if (eyeNow) ++stereoFrames; else ++flatFrames;
    eyeNow = 0; frameStarted = false; frameCam = nullptr; havePatch = false;
    lastFrameLeft = holdOn ? wasLeft : !lastFrameLeft;
    const unsigned ran = gameRunThisFrame.exchange(0); gamePausedThisFrame.exchange(0);
    {   bool gPaused = false, gRan = false;
        AcquireSRWLockExclusive(&menuLock);
        if (resetG.exchange(false)) { gCount = 0; pCount = 0; }
        if (!gCount) for (unsigned i = 0; i < mCount; ++i) if (mRan[i]) gRan = true;
        for (unsigned i = 0; i < mCount; ++i) for (unsigned j = 0; j < gCount; ++j) if (mWorld[i] == gWorlds[j]) { if (mPaused[i] && !mRan[i]) gPaused = true; if (mRan[i]) gRan = true; }
        if (gCount && gRan && !menuNow && !engineLoading.load() && loadEnds.load() > 0 && load_quiet()) for (unsigned i = 0; i < mCount; ++i) if (mPaused[i] && !mRan[i]) {   /* 2026-11-25: not during / before a load (the gameplay world was marked while the title world was G) */   // TITLEFLAT: a front-end world
            bool inG = false; for (unsigned j = 0; j < gCount; ++j) inG |= mWorld[i] == gWorlds[j];
            bool known = false; for (unsigned k = 0; k < frontN; ++k) known |= frontW[k] == mWorld[i];
            if (!inG && !known && frontN < 8) { frontW[frontN++] = mWorld[i]; BVR_LOG("[ac4 menu] TITLEFLAT: world %p is the front end (paused during gameplay) - never taken for gameplay", mWorld[i]); } }
        const ULONGLONG now = GetTickCount64();
        for (unsigned i = 0; i < mCount; ++i) {
            unsigned k = 0; for (; k < pCount; ++k) if (pWorld[k] == mWorld[i]) break;
            if (k == pCount) { if (pCount == 8) continue; pWorld[pCount] = mWorld[i]; pSince[pCount] = 0; pLastRun[pCount] = 0; pRunEnd[pCount] = 0; ++pCount; }
            if (mRan[i]) { if (!pSince[k]) pSince[k] = now; } else { if (pSince[k]) { pLastRun[k] = now - pSince[k]; pRunEnd[k] = now; } pSince[k] = 0; }
        }
        // EARLYPAUSE (2026-11-25, JJ: pause right after the first load = "a window on a black background", hologram gone): the press now works
        // at once (PADSLOT), so the game paused before its world had run the 2 s that marks it as gameplay -> TITLEFLAT took it for the
        // front end. After a load, with a menu up and no gameplay world yet: a non-front world that ran >= 300 ms and is now paused = gameplay.
        if (menuNow && !gCount && loadEnds.load() > 0 && !engineLoading.load() && earlyPause.load()) for (unsigned k = 0; k < pCount; ++k) if (!pSince[k] && pLastRun[k] >= 300 && pRunEnd[k] > loadedAt.load() && gCount < 8 && [&]{ for (unsigned i = 0; i < mCount; ++i) if (mWorld[i] == pWorld[k]) return mPaused[i] && !mRan[i]; return false; }()) {   /* AUDIT 5: in this frame's list, paused, ran after the load */
            bool front = false; for (unsigned f = 0; f < frontN; ++f) front |= frontW[f] == pWorld[k];
            if (!front) { gWorlds[gCount++] = pWorld[k]; BVR_LOG("[ac4 menu] EARLYPAUSE: world %p (ran %llu ms, now paused) taken for gameplay", pWorld[k], (unsigned long long)pLastRun[k]); } }
        if (!menuNow && !gPaused && !gCount) for (unsigned k = 0; k < pCount; ++k) if (pSince[k] && now - pSince[k] >= 2000 && gCount < 8) {
            bool front = false; for (unsigned f = 0; f < frontN; ++f) front |= frontW[f] == pWorld[k];
            if (!front) gWorlds[gCount++] = pWorld[k]; }
        { bool anyRan = false, nonFront = false; for (unsigned i = 0; i < mCount; ++i) if (mRan[i]) { anyRan = true; bool fr = false; for (unsigned f = 0; f < frontN; ++f) fr |= frontW[f] == mWorld[i]; nonFront |= !fr; }
          frontOnly = anyRan && !nonFront; }
        if ((gCount > 0) != gKnown.exchange(gCount > 0)) BVR_LOG("[ac4 menu] TITLEFLAT: gameplay world %s", gCount ? "known - 3D" : "none (title / front end) - flat screen");
        char why[200]{}; { int o = sprintf_s(why, "gameplay worlds %u:", gCount); for (unsigned j = 0; j < gCount && o > 0 && o < 150; ++j) o += sprintf_s(why + o, sizeof why - o, " %p", gWorlds[j]);
            for (unsigned i = 0; i < mCount && o > 0 && o < 180; ++i) o += sprintf_s(why + o, sizeof why - o, " | %p%s%s", mWorld[i], mRan[i] ? " ran" : "", mPaused[i] ? " paused" : ""); }
        const unsigned mCountWas = mCount; mCount = 0; ReleaseSRWLockExclusive(&menuLock);
        const bool pausedNow = gPaused || (menuNow && !gRan);
        const bool noted = !menuSrc.load() || mCountWas > 0;   // MENUSRC: a held frame recorded nothing - it does not count either way
        if (noted && (ran || pausedNow)) { if (!pausedNow) { ++runFrames; pausedFrames = 0; } else { ++pausedFrames; runFrames = 0; } }
        // MENUTEXT (2026-11-25, JJ: the map was taken for gameplay - split HUD, camera up - and gameplay for a menu after the pause:
        // miniature + level): the world rule failed both ways (the map runs the world; resume was seen 5-29 s late). Per present: the
        // menu's text draws (census: gameplay ~2, pause ~44, map ~84 per frame). Menu after 2 presents >= the threshold, gameplay after
        // 6 below it. `aa ac4 menutext <n>` (0 = the old world rule), ini MenuText.
        static unsigned textHi = 0, textLo = 0; const unsigned td = bvr::ac4::fx::take_menu_text_draws(); const unsigned thr = menuTextThr.load();
        // MAPSHAPE v2 (2026-11-25, JJ: the map opened square + split, then flipped to 16:9: panel counts do not tell the map apart - census
        // 01:20 map ~60 / gameplay ~71 per frame): the map = its terrain shader B44DE891 drawn (>= 4 per frame; ~17 in the map). Only used
        // while a menu is up (the minimap may use it in gameplay). Map = 2 frames >= mapPanelThr, off after 6 below.
        // MAPSHAPE v3 (2026-11-25, JJ: the map opened split for ~1 s, the pause opened square then 16:9; log: terrain counts 8-15 inside the map,
        // minimap 4-12): ON after 2 frames >= mapPanelThr (15); OFF only after 20 frames < 3 (the map never drops that low; the pause draws none)
        // or when the menu closes. The map's terrain also opens the menu at once (text ramps up slowly).
        static unsigned pHi = 0, pLo = 0; const unsigned pd = bvr::ac4::fx::take_menu_panel_draws();
        // v4 (JJ: the map only turned square after zooming - default zoom draws < 15 terrain pieces): inside a menu the minimap is not drawn,
        // so any terrain (>= 4 for 3 frames) while a menu is up = the map.
        if (pd >= 4) { ++pHi; pLo = 0; } else if (pd < 3) { ++pLo; pHi = 0; } else pHi = 0;
        static unsigned tHi = 0, mLo = 0; tHi = pd >= 8 ? tHi + 1 : 0; mLo = pd >= 8 ? 0 : mLo + 1;   // v5: map-level terrain (>= 8; minimap <= 7) opens the menu (JJ: split for 0.5-1 s on entry)
        const bool mapCand = mapNow.load() ? pLo < 20 : pHi >= 3;
        // MENUTEXT v9 (2026-11-26, JJ: "the camera snaps to another angle and back" at mission starts, in combat and chases; log: the
        // detector flipped pause <-> gameplay up to 6 times in 3 s): mission / chase / desync text reaches 10-13 per frame (spikes 22),
        // the pause screen 40, the map 14 (+ terrain). OPEN at thr (default 30, was 10), STAY open while >= min(thr, 10): hysteresis, so
        // the map and a pause whose text dips keep today's closing rule.
        const unsigned stay = std::min(thr, 10u);
        if (td >= (menuNow.load() ? stay : thr)) { ++textHi; textLo = 0; } else { ++textLo; textHi = 0; }
        {   // MENUTEXT diag (2026-11-25: the map was not flagged although the census shows ~20 text draws per eye frame): every 2 s
            static unsigned dN = 0, dMin = ~0u, dMax = 0, dSum = 0, dHi = 0; static ULONGLONG dAt = 0; ++dN; dSum += td; dMin = std::min(dMin, td); dMax = std::max(dMax, td); if (td >= thr) ++dHi;
            const ULONGLONG t = GetTickCount64(); if (t - dAt >= 2000) { if (dAt) BVR_LOG("[ac4 menu] MENUTEXT diag: %u frames, text draws per frame min %u avg %.1f max %u, >= %u in %u | menu %d map %d recentLoad %d loading %d",
                dN, dMin, dN ? double(dSum) / dN : 0.0, dMax, thr, dHi, int(menuNow.load()), int(mapNow.load()), int(GetTickCount64() - loadedAt.load() < 6000), int(engineLoading.load()));
              dAt = t; dN = dSum = dMax = dHi = 0; dMin = ~0u; } }
        const bool worldMenu = loadEnds.load() > 0 && (pausedFrames >= 3 || (menuNow && runFrames < 3));
        // MENUTEXT v2 (2026-11-25, JJ: entering the game looked "miniature ... horizon level" for a couple of seconds - log 01:16:47-51: the
        // arrival text after the load crossed the threshold): no new menu within 6 s of a load's end; the map (MAPSHAPE) counts as a menu.
        const bool recentLoad = GetTickCount64() - loadedAt.load() < 3000;   // v8: 3 s (was 6; JJ: brief pause split right after a load)
        // v3 (2026-11-25, JJ: after leaving the map "miniature and horizon level" - diag 01:24:36: text 2/frame but menu 1 map 1: the MINIMAP draws
        // the map terrain shader 4-7 times a frame and kept the map flag, which kept the menu): menu by text only; the map flag only sets the shape.
        const int msrc = menuSrc.load();
        const bool worldMenu2 = loadEnds.load() > 0 && !engineLoading.load() && (pausedFrames >= 2 || (menuNow && runFrames < 2));
        const bool menu = msrc == 2 ? worldMenu2 : msrc == 1 ? (worldMenu2 || (thr == 0 ? worldMenu : (loadEnds.load() > 0 && !engineLoading.load() && (menuNow.load() ? (textLo < 6 || mLo < 6) : (!recentLoad && (textHi >= 1 || tHi >= 3)))))) : thr == 0 ? worldMenu : (loadEnds.load() > 0 && !engineLoading.load() && (menuNow.load() ? (textLo < 6 || mLo < 6) : (!recentLoad && (textHi >= 1 || tHi >= 3))));   /* v8: world-pause opener removed - 01:55 the watched world read paused in gameplay = menu toggled every frame (one eye level) */
        // v7 (2026-11-25, JJ: "the mini-map is too high ... only the icons from the mini-map have lowered"; diag in gameplay: text 2 but menu 1 map 1):
        // the minimap's 4-7 terrain draws kept the map flag and so the menu. Closing now needs map-level terrain (>= 8) gone for 6 frames (mLo);
        // the world-pause opener ignores the after-load window (the arrival text never pauses the world; JJ: brief pause split after a load).   /* v4/v5/v6: menu text, map terrain, or the world paused (pause screen opens before its text, JJ split) */
        { const bool m = menu && mapCand; if (m != mapNow.exchange(m)) { BVR_LOG("[ac4 menu] MAPSHAPE: %s (terrain draws %u)", m ? "map" : "not the map", pd);
            vr::set_hud_menu_aspect(m && menuSheetMode.load() && menuTall.load() < 1.77f ? menuTall.load() : 16.f / 9.f); } }
        if (menu != menuNow.exchange(menu)) { BVR_LOG("[ac4 menu] %s (%s) [src %d: world paused %u update frames, text %u, terrain %u]", menu ? "game paused (pause screen / map): menu panel placement" : "gameplay", why, msrc, pausedFrames, td, pd); vr::set_hud_menu_now(menu);
            vr::set_flat_hold(pauseHoldWant.load() && !(menu && menuFlat.load())); menuSinceMs = GetTickCount64(); holdCutDone = false; vr::set_flat_hold_ms(pauseHoldMs.load()); }   // MENUFLAT: the menu's flat frames must reach the screen, not be held
        // QUITHOLD (2026-11-25, JJ: quit-to-title dialog "takes a few seconds to appear"; log 02:31:36-39: the dialog's world-less frames were
        // held as the last 3D picture for kFlatHoldMs = 3 s): PAUSEHOLD is only for the pause's OPENING flash; once a menu has been up 1 s
        // its world-less frames go straight to the screen. `aa ac4 quithold off` = old (held 3 s).
        /* QUITHOLD v2 (JJ: a 16:9 flash in menus with v1 = brief world-less frames no longer held): hold them at most 400 ms once a menu has settled */ { const bool settled = menu && quitHoldCut.load() && GetTickCount64() - menuSinceMs > 1000; if (settled != holdCutDone) { holdCutDone = settled; vr::set_flat_hold_ms(settled ? std::min(400u, pauseHoldMs.load()) : pauseHoldMs.load()); } }
    }
    holdAllowed = ready && wantNative && !failed && poseValid && world.load() && ran && load_quiet() && (!pauseBranches || branchesSafe) && (gKnown.load() || !titleFlat.load());
    if (frameIsLeft) ++holds;
}

// LAYERSOFF (2026-11-23): OpenXR implicit API layers that hook D3D11 break every draw hook of ours. OFXR Bridge re-registered its
// 32-bit frame-generation layer at 03:23 and from the next launch the game's draws, occlusion queries and UI binds no longer reached
// our hooks (HUD sheet, DLSS depth, census, OCCVIS all dead; occlusion End 6 M -> 0). Each layer's manifest names a disable variable;
// set for THIS process only (the PC's registry untouched).
bool ofxrAllowedAtStart = false;   // ALLOWOFXR panel (2026-11-27): what this start decided (the layer loads with the OpenXR loader only)
void disable_foreign_layers() {
    // ALLOWOFXR (2026-11-25, JJ wants to test OFXR Bridge): launch.ini [AC4VR] AllowOfxr=1 lets OFXR Bridge's layer load (default 0 = kept out).
    wchar_t li[MAX_PATH]; GetModuleFileNameW(nullptr, li, MAX_PATH); if (auto* sl = wcsrchr(li, L'\\')) sl[1] = 0; wcscat_s(li, L"ac4vr\\launch.ini");
    wchar_t si[MAX_PATH]; swprintf_s(si, L"%s\\ac4vr.ini", log::data_dir());   // the launcher rewrites launch.ini: the switch lives in the mod settings
    const bool allowOfxr = GetPrivateProfileIntW(L"AC4VR", L"AllowOfxr", 0, li) != 0 || GetPrivateProfileIntW(L"AC4VR", L"AllowOfxr", 0, si) != 0;
    static const char* vars[] = {"XRFG_DISABLE_OFXR_BRIDGE", "DISABLE_XR_APILAYER_reshade_1", "DISABLE_OpenXRFreePIE"};
    ofxrAllowedAtStart = allowOfxr;
    for (const char* v : vars) { if (allowOfxr && !strcmp(v, "XRFG_DISABLE_OFXR_BRIDGE")) continue; SetEnvironmentVariableA(v, "1"); _putenv_s(v, "1"); }
    BVR_LOG("[ac4] OpenXR layers kept out of this process: %sReShade XR, OpenXRFreePIE (their own disable switches)%s", allowOfxr ? "" : "OFXR Bridge, ", allowOfxr ? " | OFXR Bridge ALLOWED (launch.ini AllowOfxr=1)" : "");
}
void set_runtime_from_ini() {
    disable_foreign_layers();
    wchar_t ini[MAX_PATH]; GetModuleFileNameW(nullptr, ini, MAX_PATH); if (auto* s = wcsrchr(ini, L'\\')) s[1] = 0; wcscat_s(ini, L"ac4vr\\launch.ini");
    char json[MAX_PATH]{}; char iniA[MAX_PATH]{}; WideCharToMultiByte(CP_ACP, 0, ini, -1, iniA, MAX_PATH, nullptr, nullptr);
    GetPrivateProfileStringA("AC4VR", "RuntimeJson", "", json, MAX_PATH, iniA);
    if (!json[0]) return;
    char dir[MAX_PATH]; strcpy_s(dir, json); if (char* s = strrchr(dir, '\\')) *s = 0;
    SetEnvironmentVariableA("XR_RUNTIME_JSON", json); SetEnvironmentVariableA("BVR_XRSIM_DIR", dir);
    _putenv_s("XR_RUNTIME_JSON", json); _putenv_s("BVR_XRSIM_DIR", dir);
    BVR_LOG("[ac4] OpenXR runtime for this process: %s (launch.ini)", json);
}
struct Seam { uintptr_t va; const char* sig; void* hook; void** orig; };
bool sig_ok(uintptr_t at, const char* hex) {
    unsigned char want[24]{}, have[24]{}; const size_t n = strlen(hex) / 2;
    for (size_t i = 0; i < n; ++i) { unsigned v; sscanf_s(hex + 2 * i, "%2x", &v); want[i] = (unsigned char)v; }
    return read(reinterpret_cast<void*>(at), have, n) && !memcmp(want, have, n);
}
void dump_camera(void* cam) {
    if (!cam) { BVR_LOG("[ac4 camdump] no camera yet"); return; }
    for (int row = 0; row < 0x220; row += 0x10) { float f[4]{}; read(static_cast<char*>(cam) + row, f, 16);
        BVR_LOG("[ac4 camdump] %p +%03X  %10.4f %10.4f %10.4f %10.4f", cam, row, f[0], f[1], f[2], f[3]); }
}
} // namespace

// CPUPIN (2026-11-26 PERF3, sim at JJ's sizes, Ryzen 9 9950X3D): AC4 is bound by ONE render thread; pinned to the 3D V-Cache CCD it ran
// 55.5 pairs/s vs 47.1 on all cores and 48.8 on the other CCD (+18 %). Pick the cores sharing the LARGEST L3 when L3 sizes differ (X3D);
// else, on hybrid CPUs, the highest efficiency class (performance cores); else leave the process alone. Child processes (the DLSS helper)
// inherit it. ini CpuPin (default 1), `aa ac4 cpupin on|off`.
std::atomic<bool> cpuPin{true}; DWORD_PTR cpuPinMask{}, cpuPinOld{}; int cpuPinKind{-1}; unsigned cpuPinCores{};   // kind: 0 alike, 1 X3D cache, 2 Intel P-cores
DWORD_PTR choose_cpu_mask(char* why, size_t whyN) {
    DWORD len = 0; GetLogicalProcessorInformationEx(RelationAll, nullptr, &len);
    std::vector<unsigned char> buf(len); if (!len || !GetLogicalProcessorInformationEx(RelationAll, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len)) return 0;
    DWORD_PTR bigMask = 0, perfMask = 0; DWORD bigSize = 0, smallSize = ~0u; int l3 = 0; BYTE maxClass = 0, minClass = 255;
    for (DWORD off = 0; off < len;) {
        auto* r = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
        if (r->Relationship == RelationCache && r->Cache.Level == 3 && r->Cache.GroupMask.Group == 0) { ++l3;
            if (r->Cache.CacheSize > bigSize) { bigSize = r->Cache.CacheSize; bigMask = r->Cache.GroupMask.Mask; }
            smallSize = std::min<DWORD>(smallSize, r->Cache.CacheSize); }
        if (r->Relationship == RelationProcessorCore) { const BYTE c = r->Processor.EfficiencyClass; maxClass = std::max(maxClass, c); minClass = std::min(minClass, c); }
        off += r->Size;
    }
    if (maxClass > minClass) for (DWORD off = 0; off < len;) { auto* r = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
        if (r->Relationship == RelationProcessorCore && r->Processor.EfficiencyClass == maxClass && r->Processor.GroupMask[0].Group == 0) perfMask |= r->Processor.GroupMask[0].Mask; off += r->Size; }
    DWORD_PTR proc = 0, sys = 0; GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys);
    // CPUPIN no-SMT (PERF7 ABAB x3: one logical CPU per physical core of the V-Cache CCD 58.2 vs both 55.7 pairs/s): keep the lowest
    // logical CPU of every core inside the chosen mask. ini CpuPinSmt=1 keeps both.
    auto one_per_core = [&](DWORD_PTR m) -> DWORD_PTR {
        if (GetPrivateProfileIntW(L"AC4VR", L"CpuPinSmt", 0, settingsPath)) return m;
        DWORD_PTR out = 0;
        for (DWORD off = 0; off < len;) { auto* r = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
            if (r->Relationship == RelationProcessorCore && r->Processor.GroupMask[0].Group == 0) { const DWORD_PTR c = r->Processor.GroupMask[0].Mask & m; if (c) out |= c & (~c + 1); }
            off += r->Size; }
        return out ? out : m;
    };
    if (l3 >= 2 && bigSize > smallSize && (bigMask & sys)) { bigMask = one_per_core(bigMask & sys); sprintf_s(why, whyN, "largest L3 (%lu MB of %d L3 caches, others %lu MB)", bigSize >> 20, l3, smallSize >> 20); cpuPinKind = 1; return bigMask & sys; }
    if (perfMask & sys) { perfMask = one_per_core(perfMask & sys); sprintf_s(why, whyN, "performance cores (efficiency class %u)", unsigned(maxClass)); cpuPinKind = 2; return perfMask & sys; }
    sprintf_s(why, whyN, "all cores alike (%d L3 caches)", l3); cpuPinKind = 0; return 0;
}
void apply_cpu_pin(bool on) {
    DWORD_PTR proc = 0, sys = 0; GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys);
    if (!cpuPinOld) cpuPinOld = proc;
    char why[128]{}; if (cpuPinKind < 0) { cpuPinMask = choose_cpu_mask(why, sizeof why); unsigned n = 0; for (DWORD_PTR m = cpuPinMask; m; m &= m - 1) ++n; cpuPinCores = n; }
    if (on && cpuPinMask) { const BOOL ok = SetProcessAffinityMask(GetCurrentProcess(), cpuPinMask); BVR_LOG("[ac4 perf] CPUPIN on: process pinned to %08lX (%s) %s", (unsigned long)cpuPinMask, why[0] ? why : "", ok ? "ok" : "FAILED"); }
    else if (!on) { SetProcessAffinityMask(GetCurrentProcess(), cpuPinOld ? cpuPinOld : sys); BVR_LOG("[ac4 perf] CPUPIN off: affinity %08lX", (unsigned long)(cpuPinOld ? cpuPinOld : sys)); }
    else BVR_LOG("[ac4 perf] CPUPIN: nothing to pin (%s)", why);
}
// Panel (PICTURE > PROCESSOR): what CPUPIN does on this PC.
// ALLOWOFXR panel switch (2026-11-27, players: "OFXR doesn't inject"): the mod keeps OFXR Bridge's layer out unless AllowOfxr=1.
// The switch writes the mod settings (and clears/sets launch.ini's old copy of the key); it applies at the next start.
bool ofxr_allowed() {
    wchar_t si[MAX_PATH]; swprintf_s(si, L"%s\\ac4vr.ini", log::data_dir());
    return GetPrivateProfileIntW(L"AC4VR", L"AllowOfxr", 0, si) != 0;
}
void set_ofxr_allowed(bool on) {
    wchar_t si[MAX_PATH]; swprintf_s(si, L"%s\\ac4vr.ini", log::data_dir());
    WritePrivateProfileStringW(L"AC4VR", L"AllowOfxr", on ? L"1" : L"0", si);
    wchar_t li[MAX_PATH]; GetModuleFileNameW(nullptr, li, MAX_PATH); if (auto* sl = wcsrchr(li, L'\\')) sl[1] = 0; wcscat_s(li, L"ac4vr\\launch.ini");
    if (GetFileAttributesW(li) != INVALID_FILE_ATTRIBUTES) WritePrivateProfileStringW(L"AC4VR", L"AllowOfxr", on ? L"1" : L"0", li);
    BVR_LOG("[ac4 ofxr] panel: OFXR frame generation %s from the next start (this start: %s, layer %s)", on ? "ALLOWED" : "kept out",
            ofxrAllowedAtStart ? "allowed" : "kept out", ofxr_loaded() ? "loaded" : "not loaded");
}
bool ofxr_allowed_at_start() { return ofxrAllowedAtStart; }
bool ofxr_loaded() {   // OFXR Bridge's layer DLLs (32-bit: _x86; older 64-bit name _diagnostic)
    return GetModuleHandleW(L"XR_APILAYER_XRFrameBridge_x86.dll") || GetModuleHandleW(L"XR_APILAYER_XRFrameBridge_diagnostic.dll") ||
           GetModuleHandleW(L"XR_APILAYER_XRFrameBridge.dll");
}
bool cpu_pin() { return cpuPin.load(); }
void set_cpu_pin(bool on) { cpuPin = on; WritePrivateProfileStringW(L"AC4VR", L"CpuPin", on ? L"1" : L"0", settingsPath); apply_cpu_pin(on); }
int cpu_pin_kind(unsigned* cores) { if (cpuPinKind < 0) { char w[128]; cpuPinMask = choose_cpu_mask(w, sizeof w); unsigned n = 0; for (DWORD_PTR m = cpuPinMask; m; m &= m - 1) ++n; cpuPinCores = n; } if (cores) *cores = cpuPinCores; return cpuPinKind; }
// HOLDINPUT (2026-11-25, JJ: entering the pause / map screen "sometimes it's not registering that I'm pressing the button"): with the
// world hold, every second frame is a held frame whose update branches are paused. A press first seen on a held frame is no longer NEW
// on the next update frame, so the menu code (which runs only on update frames) can miss it. On held frames the game now reads the
// buttons of the last update frame; every change of a button then first appears on an update frame. Buttons only. `aa ac4 holdinput on|off`.
std::atomic<bool> holdPacket{true};   // AUDIT 3 `aa ac4 holdpacket on|off`
std::atomic<bool> holdInput{true}; uint16_t heldButtons[4]{}; std::atomic<unsigned> holdInputFrozen{};
void hold_input_filter(unsigned i, uint16_t* b) {
    if (i > 3 || !b) return;
    const uint16_t raw = *b; const bool held = holdInput.load(std::memory_order_relaxed) && holdFrame.load(std::memory_order_relaxed) && !afwFrame;
    if (held) { if (*b != heldButtons[i]) ++holdInputFrozen; *b = heldButtons[i]; }
    else heldButtons[i] = *b;
    // PRESSLOG (2026-11-25, JJ: pause / map "several presses" before one works, then fine): every START / BACK edge the GAME reads, with the
    // raw bridge value and the frame kind. Compare with `vrinput padlog on` (what the controller composed).
    static uint16_t lastSeen[4]{}; const uint16_t mk = 0x0010 | 0x0020 | 0x1000 | 0x2000;   /* + A / B (2026-11-25: save menu bounce) */
    if (((*b ^ lastSeen[i]) & mk) || ((raw ^ *b) & mk)) BVR_LOG("[ac4 press] pad %u game reads START %d BACK %d A %d B %d (raw START %d BACK %d A %d B %d) %s frame, menu %d loading %d", i,
        (*b & 0x10) != 0, (*b & 0x20) != 0, (*b & 0x1000) != 0, (*b & 0x2000) != 0, (raw & 0x10) != 0, (raw & 0x20) != 0, (raw & 0x1000) != 0, (raw & 0x2000) != 0, held ? "HELD" : "update", int(menuNow.load()), int(engineLoading.load()));
    lastSeen[i] = *b;
}
// PADSLOT (2026-11-25, JJ: pause / map need several presses). `vrinput status`: the game's pad reads reach NONE of the XInput hooks
// (proxy 0, iat 0, real xinput1_3 / 9_1_0 0) - the Steam overlay answers the proxy's export thunk itself. The game imports
// XINPUT1_3 ordinal 2 (XInputGetState): its IAT slot now points at this wrapper, which calls whatever the slot held (Steam included)
// and applies only HOLDINPUT / PRESSLOG - no synthetic compose (the game's pad already comes from VD / Steam; composing would double it).
using XiGet_t = DWORD(WINAPI*)(DWORD, void*); XiGet_t padSlotO{}; std::atomic<unsigned> padSlotCalls{};
// SIMPAD (2026-12-03, fake-headset tests only): the game's pad reads never reach our synthetic pad (Steam answers the export), so the
// sim could not aim. `aa ac4 simpad lt|rt <ms>`, `simpad rx <value> <ms>`, `simpad off`: forces pad 0 connected with those inputs for
// the given time, new packet every read. Inactive unless commanded - the headset path is untouched.
std::atomic<ULONGLONG> simLtUntil{}, simRtUntil{}, simRxUntil{}; std::atomic<int> simRx{}; std::atomic<unsigned> simReads{}, simCaps{}; std::atomic<bool> simConn{false};
// `simpad on` = pad 0 reported CONNECTED (neutral) by GetState and GetCapabilities (ordinal 4), so the game polls it every frame.
using XiCaps_t = DWORD(WINAPI*)(DWORD, DWORD, void*); XiCaps_t padCapsO{};
DWORD WINAPI pad_caps_h(DWORD i, DWORD f, void* c) {
    const DWORD r = padCapsO ? padCapsO(i, f, c) : ERROR_DEVICE_NOT_CONNECTED;
    if (i == 0 && c && simConn.load() && r != ERROR_SUCCESS) { BYTE* b = static_cast<BYTE*>(c); memset(b, 0, 20); b[0] = 1; b[1] = 1; ++simCaps; return ERROR_SUCCESS; }
    return r; }
DWORD WINAPI pad_slot_h(DWORD i, void* st) {
    DWORD r = padSlotO(i, st); ++padSlotCalls;
    if (i == 0 && st) { const ULONGLONG now = GetTickCount64(); const bool lt = now < simLtUntil.load(), rt = now < simRtUntil.load(), rx = now < simRxUntil.load();
        if (lt || rt || rx || simConn.load()) { char* g = static_cast<char*>(st); if (r != ERROR_SUCCESS) { memset(g, 0, 16); r = ERROR_SUCCESS; }
            static DWORD pk = 0x5000; *reinterpret_cast<DWORD*>(g) = ++pk;
            if (lt) g[4 + 2] = char(255); if (rt) g[4 + 3] = char(255); if (rx) *reinterpret_cast<int16_t*>(g + 4 + 8) = int16_t(simRx.load());
            ++simReads; } }
    if (r != ERROR_SUCCESS || !st || i > 3) return r;
    if (i == 0) { { const int lt = static_cast<unsigned char*>(st)[4 + 2]; const bool was = cullAimLt.load(); const bool held = lt >= 60 ? true : lt <= 30 ? false : was; if (held && !was) cullAimEdge = GetTickCount64(); cullAimLt = held; }   // CULLAIM
      haPadLt = int(static_cast<unsigned char*>(st)[4 + 2]); haPadLtMs = GetTickCount64(); ha_on_pad(haPadLt.load() | (int(static_cast<unsigned char*>(st)[4 + 3]) << 8)); }   // v16 RELTRIG (before the panel block: the raw trigger)
    DWORD* packet = static_cast<DWORD*>(st); uint16_t* buttons = reinterpret_cast<uint16_t*>(static_cast<char*>(st) + 4);   // XINPUT_STATE: packet, then Gamepad
    // AUDIT 2 (2026-11-25): the in-headset panel blocks the game's pad on THIS route too (it is the one the game uses) - neutral pad, packet kept.
    if (bvr::input::game_pad_blocked()) { memset(static_cast<char*>(st) + 4, 0, 12); return r; }
    // AUDIT 3: on held frames the packet number is frozen with the buttons - a press first read on a held frame must look NEW (new packet)
    // on the next update frame, or a game that skips unchanged packets never sees it.
    static DWORD heldPacket[4]{}; const bool held = holdInput.load(std::memory_order_relaxed) && holdFrame.load(std::memory_order_relaxed) && !afwFrame;
    if (held && holdPacket.load(std::memory_order_relaxed)) *packet = heldPacket[i]; else heldPacket[i] = *packet;
    hold_input_filter(i, buttons);
    if (i == 0) head_stick_apply(st, packet);   // HEADSTICK
    return r;
}
bool patch_pad_slot() {
    bool padOk = false;
    auto* b = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr)); auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(b + reinterpret_cast<IMAGE_DOS_HEADER*>(b)->e_lfanew);
    const auto dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT]; if (!dir.VirtualAddress) return false;
    for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(b + dir.VirtualAddress); d->Name; ++d) {
        if (_stricmp(reinterpret_cast<char*>(b + d->Name), "xinput1_3.dll") || !d->OriginalFirstThunk) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA32*>(b + d->OriginalFirstThunk); auto* slots = reinterpret_cast<IMAGE_THUNK_DATA32*>(b + d->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL32(names->u1.Ordinal) && IMAGE_ORDINAL32(names->u1.Ordinal) == 4 && !padCapsO) {   // SIMPAD caps
                DWORD o4{}; if (VirtualProtect(&slots->u1.Function, 4, PAGE_READWRITE, &o4)) { padCapsO = reinterpret_cast<XiCaps_t>(slots->u1.Function);
                    InterlockedExchange(reinterpret_cast<LONG*>(&slots->u1.Function), LONG(&pad_caps_h)); DWORD ig4{}; VirtualProtect(&slots->u1.Function, 4, o4, &ig4); }
                continue; }
            if (!IMAGE_SNAP_BY_ORDINAL32(names->u1.Ordinal) || IMAGE_ORDINAL32(names->u1.Ordinal) != 2) continue;
            DWORD old{}; if (!VirtualProtect(&slots->u1.Function, 4, PAGE_READWRITE, &old)) return false;
            padSlotO = reinterpret_cast<XiGet_t>(slots->u1.Function); InterlockedExchange(reinterpret_cast<LONG*>(&slots->u1.Function), LONG(&pad_slot_h));
            DWORD ig{}; VirtualProtect(&slots->u1.Function, 4, old, &ig);
            BVR_LOG("[ac4 input] PADSLOT: game XInputGetState slot %p (was %p) -> button filter wrapper", (void*)&slots->u1.Function, (void*)padSlotO); padOk = true;
        }
    }
    if (padOk) { BVR_LOG("[ac4 input] PADSLOT: caps slot (ordinal 4) %s", padCapsO ? "hooked for SIMPAD" : "not found"); return true; }
    BVR_LOG("[ac4 input] PADSLOT: no xinput1_3 ordinal 2 import found"); return false;
}
bool install() {
    bvr::input::set_button_filter(&hold_input_filter);
    patch_pad_slot();
    base = uintptr_t(GetModuleHandleW(nullptr));
    set_runtime_from_ini();
    swprintf_s(settingsPath, L"%s\\ac4vr.ini", log::data_dir());
    eyeRays = std::clamp(int(GetPrivateProfileIntW(L"AC4VR", L"EyeRays", 1, settingsPath)), 0, 4);
    revProj = std::clamp(int(GetPrivateProfileIntW(L"AC4VR", L"RevProj", 1, settingsPath)), 0, 4);
    moonSrc = std::clamp(int(GetPrivateProfileIntW(L"AC4VR", L"MoonSrc", 1, settingsPath)), 0, 2);
    eyePos = GetPrivateProfileIntW(L"AC4VR", L"EyePos", 1, settingsPath) != 0;
    noCap = GetPrivateProfileIntW(L"AC4VR", L"NoCap", 1, settingsPath) != 0;
    freeLoads = GetPrivateProfileIntW(L"AC4VR", L"FreeLoads", 0, settingsPath) != 0;   // LOADPACED
    steadyHead = GetPrivateProfileIntW(L"AC4VR", L"SteadyHead", 1, settingsPath) != 0;
    loadRecentre = GetPrivateProfileIntW(L"AC4VR", L"LoadRecentre", 1, settingsPath) != 0;
    uiWide = std::clamp(GetPrivateProfileIntW(L"AC4VR", L"UiWide", 260, settingsPath) * .01f, 1.f, 4.f);
    menuZoom = std::clamp(GetPrivateProfileIntW(L"AC4VR", L"MenuZoom", 125, settingsPath) * .01f, 1.f, 3.f);
    menuTall = std::clamp(GetPrivateProfileIntW(L"AC4VR", L"MenuAspect", 1333, settingsPath) * .001f, .6f, 1.778f);
    menuTextThr = unsigned(std::clamp(int(GetPrivateProfileIntW(L"AC4VR", L"MenuText", 30, settingsPath)), 0, 500));
    vr::set_hud_menu_aspect(16.f / 9.f);
    { wchar_t t[32]{}; GetPrivateProfileStringW(L"AC4VR", L"HudBoxes", L"30 64 75 78", t, 32, settingsPath); int a = 30, b = 64, c = 75, d = 78;
      swscanf_s(t, L"%d %d %d %d", &a, &b, &c, &d); vr::set_hud_boxes(a * .01f, b * .01f, c * .01f, d * .01f); }
    // WINDOW (2026-11-27, JJ: stereo "in a window. Rather than full surround"): ini Window 0/1, WindowDist / WindowWidth in cm.
    vr::set_window_mode(GetPrivateProfileIntW(L"AC4VR", L"Window", 0, settingsPath) != 0,
                        GetPrivateProfileIntW(L"AC4VR", L"WindowDist", 300, settingsPath) * .01f, GetPrivateProfileIntW(L"AC4VR", L"WindowWidth", 430, settingsPath) * .01f);
    eyePosCb = GetPrivateProfileIntW(L"AC4VR", L"EyePosCb", 1, settingsPath) != 0;
    reflCam = std::clamp(int(GetPrivateProfileIntW(L"AC4VR", L"ReflCam", 1, settingsPath)), 0, 3);   // REFLCAM
    headStick = GetPrivateProfileIntW(L"AC4VR", L"HeadStick", 0, settingsPath) != 0;   // HEADSTICK
    menuSrc = std::clamp(int(GetPrivateProfileIntW(L"AC4VR", L"MenuSrc", 0, settingsPath)), 0, 2); pauseHoldMs = std::min(5000u, unsigned(GetPrivateProfileIntW(L"AC4VR", L"PauseHoldMs", 3000, settingsPath))); vr::set_flat_hold_ms(pauseHoldMs.load());   // MENUSRC / PAUSEHOLDMS
    { wchar_t b[32]{}; GetPrivateProfileStringW(L"AC4VR", L"CamSteady", L"0", b, 32, settingsPath); csMin = std::clamp(float(_wtof(b)), 0.f, 30.f); GetPrivateProfileStringW(L"AC4VR", L"CamSteadyBeta", L"2", b, 32, settingsPath); csBeta = std::clamp(float(_wtof(b)), 0.f, 100.f); }   // CAMSTEADY
    { wchar_t b[32]{}; GetPrivateProfileStringW(L"AC4VR", L"CullHold", L"0", b, 32, settingsPath); cullHoldDeg = std::clamp(float(_wtof(b)), 0.f, 45.f); }   // CULLHOLD
    cullHoldPos = GetPrivateProfileIntW(L"AC4VR", L"CullHoldPos", 0, settingsPath) != 0 ? 1 : 0;
    uvEye = GetPrivateProfileIntW(L"AC4VR", L"UvEye", 0, settingsPath) != 0;
    bvr::frame_inspector::set_cb_patch(&cb_patch_all);   // EYERAYS + UVEYE + EYEDIR (`aa ac4 cbtap off` removes the whole tap: perf A/B)
    eyeDirMode = std::clamp(int(GetPrivateProfileIntW(L"AC4VR", L"EyeDir", 2, settingsPath)), 0, 2); eyeDirGame = eyeDirMode.load() != 0;
    keepPitch = GetPrivateProfileIntW(L"AC4VR", L"LevelHorizon", 0, settingsPath) == 0;
    { wchar_t b[32]{}; GetPrivateProfileStringW(L"AC4VR", L"MarkerTilt", L"1", b, 32, settingsPath); const float t = float(_wtof(b)); markerTilt = std::isfinite(t) ? std::clamp(t, 0.f, 1.f) : 1.f; }   // MARKERTILT
    markerFacePos = GetPrivateProfileIntW(L"AC4VR", L"MarkerFacePos", 1, settingsPath) != 0;   // MARKERFACEPOS
    wchar_t t[32]{}; GetPrivateProfileStringW(L"AC4VR", L"WorldScale", L"1", t, 32, settingsPath);
    const float s = float(wcstod(t, nullptr)); worldScale = (std::isfinite(s) && s >= .5f && s <= 2.f) ? s : 1.f;
    const Seam seams[] = {
        {kCond, "33c03981bc0800000f9ec0c3", (void*)cond_h, (void**)&condO},
        {kTimer, "558bec83ec0c53568bf18b4678", (void*)timer_h, (void**)&timerO},
        {kSetCamera, "538bdc83ec0883e4f083c404", (void*)setCamera_h, (void**)&setCameraO},
        {kViewRect, "558bec8b450c8b0083f8040f84", (void*)viewRect_h, (void**)&viewRectO},
        {kViewSetup, "538bdc83ec0883e4f083c404558b6b04", (void*)viewSetup_h, (void**)&viewSetupO},
        {kStartLoad, "568bf1e868281600c7068499e401", (void*)startEv_h, (void**)&startEvO},
        {kEndLoad, "568bf1e8", (void*)endEv_h, (void**)&endEvO},
    };
    if (!sig_ok(va(kClockStep), "558bec")) { BVR_LOG("[ac4 native] clock step signature mismatch - stereo off"); return false; }
    for (const auto& sm : seams) if (!sig_ok(va(sm.va), sm.sig)) { BVR_LOG("[ac4 native] engine signature mismatch at %08X - stereo off (different game build?)", unsigned(sm.va)); return false; }
    bool ok = true;
    for (const auto& sm : seams) { if (MH_CreateHook((void*)va(sm.va), sm.hook, sm.orig) != MH_OK) { ok = false; break; } MH_QueueEnableHook((void*)va(sm.va)); }
    if (ok) ok = MH_ApplyQueued() == MH_OK;
    if (!ok) { for (const auto& sm : seams) MH_QueueDisableHook((void*)va(sm.va)); MH_ApplyQueued(); BVR_LOG("[ac4 native] hooks failed"); return false; }
    { const uintptr_t site = va(kCamSysCopy); int32_t rel = 0; read(reinterpret_cast<void*>(site + 1), &rel, 4);
      if (site + 5 + rel == va(kMatCopy) && patch_call(site, reinterpret_cast<void*>(&camsys_copy))) BVR_LOG("[ac4 cull] camera system write 0x413EBD -> head pose + both-eye fov");
      else BVR_LOG("[ac4 cull] camera system call site mismatch - CULLHEAD off"); }
    headaim_install();   // HEADAIM census + steer
    { const uintptr_t site = va(kCullFrustSite); int32_t rel = 0; read(reinterpret_cast<void*>(site + 1), &rel, 4);
      if (site + 5 + rel == va(kBuildFrustum) && patch_call(site, reinterpret_cast<void*>(&cullfrust))) BVR_LOG("[ac4 cull] entity frustum 0x718D80 -> head pose + both-eye fov (CULLFRUST)");
      else BVR_LOG("[ac4 cull] entity frustum call site mismatch - CULLFRUST off"); }
    const unsigned b8off = GetPrivateProfileIntW(L"AC4VR", L"B8Off", 0, settingsPath);   // bisect: 1 = no UIBAND hook, 2 = no SAFEMAP
    if (b8off) BVR_LOG("[ac4] B8Off %u (bisect)", b8off); g_b8off = b8off;
    {   // HEADCAM v3: the camera system's two unlock calls after it writes pos / target / fov
        const uintptr_t sites[2] = {0x410108, 0x410661}; int ok = 0; hc3Unlock = va(0xAC6580);
        for (uintptr_t sv : sites) { const uintptr_t site = va(sv); unsigned char op = 0; int32_t rel = 0; read(reinterpret_cast<void*>(site), &op, 1); read(reinterpret_cast<void*>(site + 1), &rel, 4);
            if (op == 0xE8 && site + 5 + rel == hc3Unlock && patch_call(site, sv == 0x410108 ? reinterpret_cast<void*>(&hc3_thunk_copy) : reinterpret_cast<void*>(&hc3_thunk))) ++ok; }
        BVR_LOG("[ac4 headcam] v11: camera system writes %d/2 re-pointed (copy 0x410108, compute 0x410661)", ok); ha_init_host(); }
    {   // REFLSIZE hooks (prologues checked: 0x915E90 / 0x8BAF60 both start 55 8B EC 83 EC)
        const unsigned char pro[5]{0x55, 0x8B, 0xEC, 0x83, 0xEC}; unsigned char b1[5]{}, b2[5]{};
        { wchar_t t[16]{}; GetPrivateProfileStringW(L"AC4VR", L"ReflSize", L"0", t, 16, settingsPath); const float f = float(_wtof(t)); reflSize = std::isfinite(f) ? std::clamp(f, 0.f, 1.f) : 1.f; }
        const bool ok1 = read(reinterpret_cast<void*>(va(0x915E90)), b1, 5) && !memcmp(b1, pro, 5) && MH_CreateHook((void*)va(0x915E90), (void*)refl_job_h, (void**)&reflJobO) == MH_OK && MH_EnableHook((void*)va(0x915E90)) == MH_OK;
        const bool ok2 = read(reinterpret_cast<void*>(va(0x8BAF60)), b2, 5) && !memcmp(b2, pro, 5) && MH_CreateHook((void*)va(0x8BAF60), (void*)list_cull_h, (void**)&listCullO) == MH_OK && MH_EnableHook((void*)va(0x8BAF60)) == MH_OK;
        BVR_LOG("[ac4 reflsize] hooks: reflection job %s, list loop %s, factor %.2f", ok1 ? "ok" : "FAILED", ok2 ? "ok" : "FAILED", reflSize.load()); }
    if (!(b8off & 1)) { unsigned char b[8]{}; const unsigned char want[8] = {0x56, 0x8b, 0xf1, 0x8b, 0x0d, 0xd0, 0xe4, 0xab};
      if (read(reinterpret_cast<void*>(va(0x1051AD0)), b, 8) && !memcmp(b, want, 8) && MH_CreateHook((void*)va(0x1051AD0), (void*)uiSize_h, (void**)&uiSizeO) == MH_OK && MH_EnableHook((void*)va(0x1051AD0)) == MH_OK)
          BVR_LOG("[ac4 uiband] HUD screen-size helper 0x1051AD0 hooked (HUD laid out in the 16:9 band)");
      else BVR_LOG("[ac4 uiband] helper signature mismatch - UIBAND off"); }
    { unsigned char b[16]{}; const unsigned char want[16] = {0x53, 0x8b, 0xdc, 0x83, 0xec, 0x08, 0x83, 0xe4, 0xf0, 0x83, 0xc4, 0x04, 0x55, 0x8b, 0x6b, 0x04};
      if (read(reinterpret_cast<void*>(va(0x7F5BD0)), b, 16) && !memcmp(b, want, 16) && MH_CreateHook((void*)va(0x7F5BD0), (void*)uiMat_h, (void**)&uiMatO) == MH_OK && MH_EnableHook((void*)va(0x7F5BD0)) == MH_OK)
          BVR_LOG("[ac4 uiview] HUD matrix 0x7F5BD0 hooked (HUD sees the 16:9 letterbox viewport)");
      else BVR_LOG("[ac4 uiview] signature mismatch - UIVIEW off"); }
    {   // UIREF: call sites of the HUD 3D layer and its view / projection builders
      struct Site { uintptr_t at, target; void* fn; } sites[4] = {{0x46FF31, 0x8064B0, (void*)&uiLayer_h}, {0x8065CF, 0x8CF1B0, (void*)&uiView_c}, {0x80656D, 0x8C7A00, (void*)&uiProj_c}, {0x8065BF, 0x8C7A00, (void*)&uiProj2_c}};
      int okN = 0; for (auto& st : sites) { const uintptr_t site = va(st.at); int32_t rel = 0; read(reinterpret_cast<void*>(site + 1), &rel, 4);
          if (site + 5 + rel == va(st.target) && patch_call(site, st.fn)) ++okN; else BVR_LOG("[ac4 uiref] call site %X mismatch", unsigned(st.at)); }
      BVR_LOG("[ac4 uiref] HUD 3D layer call sites patched %d / 4 (markers laid out from the head-free game camera)", okN); }
    { unsigned char b[16]{}; const unsigned char want[16] = {0x53, 0x8b, 0xdc, 0x83, 0xec, 0x08, 0x83, 0xe4, 0xf0, 0x83, 0xc4, 0x04, 0x55, 0x8b, 0x6b, 0x04};
      const bool ok = read(reinterpret_cast<void*>(va(0x6B6670)), b, 16) && !memcmp(b, want, 16) && MH_CreateHook((void*)va(0x6B6670), (void*)project_h, (void**)&projectO) == MH_OK && MH_EnableHook((void*)va(0x6B6670)) == MH_OK;
      BVR_LOG("[ac4 anchors] world-to-screen 0x6B6670 %s", ok ? "hooked" : "signature mismatch - anchors off"); }
    if (!(b8off & 2)) { const uintptr_t site = va(0x91D6BF); int32_t rel = 0; read(reinterpret_cast<void*>(site + 1), &rel, 4);
      if (site + 5 + rel == va(0xF18000) && patch_call(site, reinterpret_cast<void*>(&safe_copy))) BVR_LOG("[ac4 safemap] buffer read 0x91D6BF guarded");
      else BVR_LOG("[ac4 safemap] call site mismatch - not guarded"); }
    if (!(b8off & 2)) {   // SAFEMAP 2 (2026-11-25, crash in the map 01:17:59, dump crash/bvr_20261125_011759.dmp): 0x8E0D03 copies 1 KB
      // (memcpy 0xF18000) from a buffer read (0x91E820) without checking it - same pattern as 0x91D6BF.
      const uintptr_t site = va(0x8E0D03); int32_t rel = 0; read(reinterpret_cast<void*>(site + 1), &rel, 4);
      if (site + 5 + rel == va(0xF18000) && patch_call(site, reinterpret_cast<void*>(&safe_copy))) BVR_LOG("[ac4 safemap] buffer read 0x8E0D03 guarded");
      else BVR_LOG("[ac4 safemap] call site 0x8E0D03 mismatch - not guarded"); }
    if (int(GetPrivateProfileIntW(L"AC4VR", L"DLSSMode", -1, settingsPath)) < 0) WritePrivateProfileStringW(L"AC4VR", L"DLSSMode", L"0", settingsPath);
    load3d = GetPrivateProfileIntW(L"AC4VR", L"Load3D", 1, settingsPath) != 0;
    lensMode = std::clamp(int(GetPrivateProfileIntW(L"AC4VR", L"LensMode", 2, settingsPath)), 1, 3);
    menuLens = GetPrivateProfileIntW(L"AC4VR", L"MenuLens", 1, settingsPath) != 0;
    afw::set_load_always(GetPrivateProfileIntW(L"AC4VR", L"LoadAfwAlways", 0, settingsPath) != 0);
    loadAfw = GetPrivateProfileIntW(L"AC4VR", L"LoadAfw", 1, settingsPath) != 0; vr::set_load_synth_hook(loadAfw.load() ? &afw::synth_load : nullptr);   // LOADAFW
    cpuPin = GetPrivateProfileIntW(L"AC4VR", L"CpuPin", 1, settingsPath) != 0; if (cpuPin.load()) apply_cpu_pin(true);   // CPUPIN
    pauseHoldWant = GetPrivateProfileIntW(L"AC4VR", L"PauseHold", 1, settingsPath) != 0; vr::set_flat_hold(pauseHoldWant.load());
    { const int mw = int(GetPrivateProfileIntW(L"AC4VR", L"MenuWorld", 0, settingsPath)); menuWorld = mw > 0 ? std::clamp(mw / 1000.f, .01f, 8.f) : 0.f; }   // MENUWORLD
    menuEyeCam = GetPrivateProfileIntW(L"AC4VR", L"MenuEyeCam", 1, settingsPath) != 0;   // MENUEYECAM
    menuFlat = GetPrivateProfileIntW(L"AC4VR", L"MenuFlat", 0, settingsPath) != 0;   // MENUFLAT (default off)   // PAUSEHOLD (core: flat frames < 1.5 s after a 3D pair)
    loadCam = GetPrivateProfileIntW(L"AC4VR", L"LoadCam", 1, settingsPath) != 0;
    cullProj = GetPrivateProfileIntW(L"AC4VR", L"CullProj", 0, settingsPath) != 0;
    fovLate = GetPrivateProfileIntW(L"AC4VR", L"FovLate", 0, settingsPath) != 0;
    turnMargin = std::clamp(int(GetPrivateProfileIntW(L"AC4VR", L"TurnMargin", 120, settingsPath)), 100, 150) * .01f;
    { const int cs = int(GetPrivateProfileIntW(L"AC4VR", L"CullScale", 130, settingsPath)); cullScale = std::clamp(cs, 100, 250) * .01f; }   // CULLSCALE
    for (int i = 0; i < 6; ++i) {   // CAMOFFSET (read as text: negative values)
        wchar_t k[16], t[16]{}; swprintf_s(k, L"CamOff%d", i); GetPrivateProfileStringW(L"AC4VR", k, L"", t, 16, settingsPath);
        if (t[0]) { const int v = std::clamp(_wtoi(t), i < 3 ? -400 : -90, i < 3 ? 400 : 90); camOff[i] = i < 3 ? v * .01f : float(v); }
    }
    BVR_LOG("[ac4 camoffset] sideways %.2f up %.2f forward %.2f m | look up %.0f turn %.0f tilt %.0f deg", camOff[0].load(), camOff[1].load(), camOff[2].load(), camOff[3].load(), camOff[4].load(), camOff[5].load());
    ready = true;
    vr::set_load_stereo(load3d.load());
    vr::set_hud_crop_to_aspect(!uiView.load() && fullMode.load() >= 2);   // UIVIEW: the HUD fills the sheet stretched; the 16:9 quad un-stretches it (no crop)
    vr::set_asym_fov(true); vr::set_exact_pose_tag(true); vr::sr_use_render_thread_eyes(true); vr::set_sr_pair_pacing(true); vr::set_pace_feed(true); vr::set_pace_sync(true); vr::set_camera_mode(false);
    BVR_LOG("[ac4 native] WORLDHOLD stereo installed (timer skip + zero clock step + paused branches on L frames); eyes at SetCamera; world scale %.2f", worldScale.load());
    return true;
}
void begin_render(void*) {}
void on_present(IDXGISwapChain* sc) {
    trace("present"); slot_log("present");
    DXGI_SWAP_CHAIN_DESC d{}; if (sc && SUCCEEDED(sc->GetDesc(&d))) window::observe_source(d.BufferDesc.Width, d.BufferDesc.Height);
    const bool valid = eyeNow != 0 && current.valid;
    if (valid) renderedCamera = current; else renderedCamera = {};
    const auto result = presentSequence.present(!failed && valid);
    if (result.fault != PresentSequence::Fault::None) { static unsigned n{}; if (n++ < 20) BVR_LOG("[ac4 native] pair fault %d (eye %d) - pair dropped", int(result.fault), eyeNow); }
    if (result.completedPair) { const auto n = ++completed; if (n <= 3) BVR_LOG("[ac4 native] completed paired frame %u, pose generation %u", n, result.generation); }
    renderEye = result.eye; lastPresent = GetTickCount64();
    vr::set_camera_mode(result.eye != 0); vr::sr_set_present_eye(result.eye); vr::sr_set_present_gen(result.generation); vr::sr_set_present_afw(result.afw);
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
void set_centred(bool on) { centredLens = on; BVR_LOG("[ac4 lens] %s", on ? "CENTRED enclosure (diagnostic: the headset picture is not cropped to the lens)" : "exact off-centre"); }
bool centred() { return centredLens; }
float cull_scale() { return cullScale.load(); }
void set_cull_scale(float s) {
    cullScale = std::clamp(s, 1.f, 2.5f); wchar_t t[16]; swprintf_s(t, L"%d", int(std::lround(cullScale.load() * 100)));
    WritePrivateProfileStringW(L"AC4VR", L"CullScale", t, settingsPath);
}
float cam_offset(int axis) { return axis >= 0 && axis < 6 ? camOff[axis].load() : 0.f; }
void set_cam_offset(int axis, float v) {   // CAMOFFSET: saved as cm (0-2) / degrees (3-5)
    if (axis < 0 || axis >= 6) return; camOff[axis] = v;
    wchar_t k[16], t[16]; swprintf_s(k, L"CamOff%d", axis); swprintf_s(t, L"%d", int(std::lround(axis < 3 ? v * 100 : v)));
    WritePrivateProfileStringW(L"AC4VR", k, t, settingsPath);
}
float menu_zoom() { return menuZoom.load(); }
void set_menu_zoom(float z) { char c[32]; std::snprintf(c, sizeof c, "menuzoom %.2f", std::clamp(z, 1.f, 3.f)); command(c); }
bool menu_sheet_mode() { return menuSheetMode.load(); }
bool map_now() { return mapNow.load(); }
float map_aspect() { return menuTall.load(); }
void set_menu_sheet(bool on) { menuSheetMode = on; vr::set_hud_menu_aspect(16.f / 9.f);   /* MAPSHAPE sets the map's shape */ if (on) vr::set_hud_menu_quad(6.0f, kMenuQuadPerZoom * menuZoom.load()); }
float turn_margin() { return turnMargin.load(); }
void set_turn_margin(float m) { turnMargin = std::clamp(m, 1.f, 1.5f); wchar_t t[16]; swprintf_s(t, L"%d", int(std::lround(turnMargin.load() * 100)));
    WritePrivateProfileStringW(L"AC4VR", L"TurnMargin", t, settingsPath); BVR_LOG("[ac4 lens] TURNMARGIN angled-eye lens x%.2f (panel)", turnMargin.load()); }
bool cull_proj() { return cullProj.load(); }
void set_cull_proj(bool on) { cullProj = on; WritePrivateProfileStringW(L"AC4VR", L"CullProj", on ? L"1" : L"0", settingsPath); BVR_LOG("[ac4 cull] CULLPROJ %s (panel)", on ? "on" : "off"); }
// MENUSHIFT (2026-11-25, JJ pause screen: "the HUD is really close to my face, separated and warped"; captures C_20261124_0310*:
// every menu element sits at the SAME pixels in both eyes = unfusable with each eye's own window). Where the point straight ahead of
// the head at `dist` metres lands in this eye frame, as a pixel offset from the picture centre (w x h): the menu draws are moved by it.
std::atomic<bool> menuShift{true}, menuRoom{true};   // room-fixed (JJ 2026-11-26; the menu matrix has no world camera, so no double turn)
std::atomic<float> menuDist{0.f};   // 0 = the panel's HUD distance (JJ)
static void qrot(const float q[4], const float v[3], float o[3]) {   // o = q v q*
    const float tx = 2 * (q[1] * v[2] - q[2] * v[1]), ty = 2 * (q[2] * v[0] - q[0] * v[2]), tz = 2 * (q[0] * v[1] - q[1] * v[0]);
    o[0] = v[0] + q[3] * tx + (q[1] * tz - q[2] * ty); o[1] = v[1] + q[3] * ty + (q[2] * tx - q[0] * tz); o[2] = v[2] + q[3] * tz + (q[0] * ty - q[1] * tx);
}
bool menu_ui_shift(unsigned w, unsigned h, float& dx, float& dy) {
    dx = dy = 0; if (!menuShift.load() || !eyeNow || !w || !h) return false;
    const int e = eyeNow < 0 ? 0 : 1, ce = sameEye.load() ? 0 : e; const int lm = frameLens.load();
    const vr::HeadPose hd = pose.head; const vr::HeadPose ey = lm == 2 ? turned_pose(pose.eyes[ce], frameTurn) : pose.eyes[ce];
    // MENUROOM (JJ: "I don't want the menu following my head. It should be floating in space. Same with the map."): the point is
    // anchored when the menu opens (head position + D x level forward) and stays there while the menu is up.
    static float anchor[3]; static bool anchored = false; static ULONGLONG lastCall = 0; const ULONGLONG now = GetTickCount64();
    if (now - lastCall > 300) anchored = false;   // no menu frame for 0.3 s = the menu was closed
    lastCall = now;
    if (!anchored || !menuRoom.load()) {
        const float hq[4] = {hd.qx, hd.qy, hd.qz, hd.qw}, f0[3] = {0, 0, -1}; float f[3]; qrot(hq, f0, f);
        float fl = std::sqrt(f[0] * f[0] + f[2] * f[2]); if (fl < 1e-3f) { f[0] = 0; f[2] = -1; fl = 1; }
        if (menuRoom.load()) { f[0] /= fl; f[1] = 0; f[2] /= fl; }   // level forward
        float D = menuDist.load(); if (!(D > 0)) { float hd0 = 4.f, hw = 0, hu = 0; vr::get_hud_quad(&hd0, &hw, &hu); D = hd0 > .3f ? hd0 : 4.f; }
        anchor[0] = hd.px + D * f[0]; anchor[1] = hd.py + D * f[1]; anchor[2] = hd.pz + D * f[2];
        const bool first = !anchored; anchored = true;
        if (first && menuRoom.load()) BVR_LOG("[ac4 menushift] anchored %.2f %.2f %.2f at %.1f m (%s)", anchor[0], anchor[1], anchor[2], D, menuRoom.load() ? "fixed in the room" : "follows the head");
    }
    const float d[3] = {anchor[0] - ey.px, anchor[1] - ey.py, anchor[2] - ey.pz};
    const float ec[4] = {-ey.qx, -ey.qy, -ey.qz, ey.qw}; float l[3]; qrot(ec, d, l);   // into the eye's own frame
    if (!(-l[2] > 1e-3f)) return false;
    const float tx = l[0] / -l[2], ty = l[1] / -l[2]; float nx, ny;
    if (lm == 2) { if (!(frameTh > 0 && frameTv > 0)) return false; nx = tx / frameTh; ny = ty / frameTv; }
    else { const float* a = pose.angles[ce]; const float L = std::tan(a[0]), R = std::tan(a[1]), U = std::tan(a[2]), Dn = std::tan(a[3]);
           if (!(R - L > 1e-3f && U - Dn > 1e-3f)) return false; nx = (2 * tx - (R + L)) / (R - L); ny = (2 * ty - (U + Dn)) / (U - Dn); }
    dx = nx * w * .5f; dy = -ny * h * .5f;
    static unsigned logs{}; if (logs++ < 4) BVR_LOG("[ac4 menushift] eye %d lens %d: menu -> shift %.1f, %.1f px (%ux%u)", e, lm, dx, dy, w, h);
    return std::isfinite(dx) && std::isfinite(dy);
}
// MENUSIZE (2026-11-26, JJ with MENUCLIP: "fusing, but it's super close to my face ... warping and shearing when I move my head";
// capture C_20261124_034201: the game's menu card fills nearly the whole eye picture = ~9 m wide at 4 m, wrapped round the player).
// Scale = (HUD width / 2 / HUD distance) / this eye frame's horizontal half tangent; `aa ac4 menusize <s>|auto`.
std::atomic<float> menuSize{0.f};   // 0 = from the panel's HUD size
float menu_ui_scale() {
    const float fixed = menuSize.load(); if (fixed > 0) return fixed;
    float hd = 4.f, hw = 0, hu = 0; vr::get_hud_quad(&hd, &hw, &hu);
    float th = 0; const int lm = frameLens.load();
    if (lm == 2) th = frameTh; else { const int ce = sameEye.load() ? 0 : (eyeNow < 0 ? 0 : 1); const float* a = pose.angles[ce]; th = .5f * (std::tan(a[1]) - std::tan(a[0])); }
    if (!(hw > .05f && hd > .3f && th > .1f)) return 1.f;
    return std::clamp(hw / (2 * hd) / th, .15f, 1.f);
}
int lens_mode() { return lensMode.load(); }
void set_lens_mode(int m) {   // panel: 1 exact off-centre, 2 turned (default)
    m = m == 1 ? 1 : 2; lensMode = m; set_centred(false);
    WritePrivateProfileStringW(L"AC4VR", L"LensMode", m == 2 ? L"2" : L"1", settingsPath);
    BVR_LOG("[ac4 lens] panel: %s", m == 2 ? "TURNED eyes" : "exact off-centre");
}
const char* rendering_status() {
    if (failed) return "Flat - stereo stopped (see log)";
    if (!ready) return "Flat - engine hooks unavailable";
    if (!wantNative) return "Flat - stereo switched off";
    if (renderEye && GetTickCount64() - lastPresent.load() < 500) return completed ? "Native stereo - both eyes from one game moment" : "Native stereo - first pair in progress";
    return "Flat - waiting for the 3D world";
}
unsigned completed_pairs() { return completed; }
void status() {
    {   // WINDOWFAST: the headset eye's horizontal tangent span, kept for the next start's 16:9 screen size (x1000 in ac4vr.ini)
        float a[4]; static int saved = 0;
        if (vr::eye_fov_angles(0, a)) { const int span = int(std::lround((std::tan(a[1]) - std::tan(a[0])) * 1000.f));
            if (span > 800 && span < 8000 && span != saved) { saved = span; wchar_t t[16]; swprintf_s(t, L"%d", span); WritePrivateProfileStringW(L"AC4VR", L"EyeTanSpan", t, settingsPath); } }
    }
    BVR_LOG("[ac4 native] ready %u selected %u failed %u | frames %u stereo %u flat %u pairs %u holds %u timer %u skips %u | setcam %u eye %u othercam %u setups %u fullviews %u cond %u | loads %u/%u%s world %p gen %u pose %u | %s",
        ready.load(), wantNative.load(), failed.load(), frames.load(), stereoFrames.load(), flatFrames.load(), completed.load(), holds.load(), timerCalls.load(), timerSkips.load(),
        setCameraCalls.load(), eyeCalls.load(), otherCamCalls.load(), viewSetups.load(), viewRectForced.load(), condCalls.load(), loadStarts.load(), loadEnds.load(), engineLoading ? " (LOADING)" : "", world.load(), generation, unsigned(poseValid), rendering_status());
    { uint32_t st = 0, pr = 0, fr = 0, mi = 0; vr::load_stereo_stats(&st, &pr, &fr, &mi); BVR_LOG("[ac4 load] LOAD3D %u: DLSS pairs %u | left frames %u, stashed %u, pairs %u, feed frames %u, misses %u", unsigned(load3d.load()), vr::load_stereo_dlss_pairs(), load3dFrames.load(), st, pr, fr, mi); }
    BVR_LOG("[ac4 cull] head %u scale %.2f: camera-system writes %u, widened %u | entity frustum %u widened, %u game (switch %u)", unsigned(cullHead.load()), cullScale.load(), sysWrites.load(), cullWrites.load(), cullFrusts.load(), cullFrustOther.load(), unsigned(cullFrust.load()));
    BVR_LOG("[ac4 parity] eye %d mask %02X frames %u", parityEye.load(), parityMask.load(), parityFrames.load());
    { const unsigned nl = rcN[0].exchange(0), nr = rcN[1].exchange(0); const int sl = rcSumMm[0].exchange(0), sr = rcSumMm[1].exchange(0);
      BVR_LOG("[ac4 reflcam] mode %d | reflection uploads %u, moved %u, too far %u, unusable %u | game's reflection camera off this eye's mirror point by L %.1f cm (%u) R %.1f cm (%u)", reflCam.load(), rcSeen.load(), rcPatched.load(), rcFar.load(), rcBad.load(), nl ? sl / 10.0 / nl : 0.0, nl, nr ? sr / 10.0 / nr : 0.0, nr); }
    { unsigned u, mp, pt; bvr::frame_inspector::cb_patch_counts(&u, &mp, &pt);
      BVR_LOG("[ac4 eyerays] mode %d (lens %d) | axes seen %u, patched %u (exact-sized %u, enclosure-sized %u), other %u | constant uploads checked %u, maps %u, changed %u | UVEYE patched %u, other %u", eyeRays.load(), lensMode.load(), erSeen.load(), erPatched.load(), erExact.load(), erEnclosure.load(), erRatioMiss.load(), u, mp, pt, uvPatched.load(), uvOther.load()); }
    BVR_LOG("[ac4 lens] FOVLATE %u: writes %u, later rebuilds given the eye fov back %u | TURNMARGIN x%.2f", unsigned(fovLate.load()), fovLateWrites.load(), fovLateRestores.load(), turnMargin.load());
    BVR_LOG("[ac4 lens] MENULENS %u: menu frames with angled eyes %u (lens setting %d)", unsigned(menuLens.load()), menuLensFrames.load(), lensMode.load());
    BVR_LOG("[ac4 lens] FOVARG %u: arguments replaced %u | rebuilds of one eye frame matching %u, DIFFERING %u", unsigned(fovArg.load()), fovArgSubs.load(), setupMatch.load(), setupMismatch.load());
    BVR_LOG("[ac4 slot] SLOTFIX mode %d: counter writes %u", slotMode.load(), slotSets.load());
    BVR_LOG("[ac4 hold] hold %u branches %u zerostep %u | branch pauses %u unsafe %u safe %u | heldbranch '%s' runs %u", unsigned(holdOn.load()), unsigned(pauseBranches.load()), unsigned(zeroStep.load()), branchPauses.load(), branchUnsafe.load(), unsigned(branchesSafe.load()), heldBranches, heldRuns.load());
    if (menuFrames.load()) BVR_LOG("[ac4 menushape] mode %d: menu frames %u, with the 16:9 projection %u", menuShape.load(), menuFrames.load(), menuShaped.load());
    { uint32_t wp = 0, fl = 0; vr::afw_counts(&wp, &fl); BVR_LOG("[ac4 afw] switch %u: AFW frames %u | pairs with a warped eye %u, drawn eye in both %u", unsigned(afw::on()), afwFrames.load(), wp, fl); }
}
bool menu_now() { return menuNow.load(std::memory_order_relaxed); }
int task_frame_kind() { if (holdFrame.load(std::memory_order_relaxed)) return 0; return (holdOn.load(std::memory_order_relaxed) && holdAllowed.load(std::memory_order_relaxed)) ? 1 : -1; }
bool command(const char* args) {
    auto onoff = [&](const char* key, std::atomic<bool>& v) { const size_t n = strlen(key); if (_strnicmp(args, key, n) || args[n] != ' ') return false; v = !_stricmp(args + n + 1, "on"); BVR_LOG("[ac4 test] %s %s", key, v.load() ? "on" : "off"); return true; };
    // ACB R9 / AC4 00:18: held frames with a zero clock step must pause the update branches, or bones go NaN for good (the
    // whole scene went black). "branches off" is only accepted together with "zerostep off".
    if (!_stricmp(args, "branches off") && zeroStep.load()) { BVR_LOG("[ac4 test] REFUSED: branches off with a zero step makes NaN bones (needs zerostep off first)"); return true; }
    if (!_stricmp(args, "branchlist")) { log_sites(); return true; }
    if (!_stricmp(args, "parity off")) { parityEye = 0; BVR_LOG("[ac4 parity] off"); return true; }
    if (!_strnicmp(args, "parity ", 7)) {
        const char* a = args + 7; const int eye = (a[0] == 'L' || a[0] == 'l') ? -1 : (a[0] == 'R' || a[0] == 'r') ? 1 : 0; if (!eye) return false;
        const char* w = a[1] == ' ' ? a + 2 : ""; unsigned m = 0xFF;
        if (*w && _stricmp(w, "all")) { const unsigned long x = strtoul(w, nullptr, 16); m = 0; for (int i = 0; i < 8; ++i) if (kCounterVa[i] == x) m = 1u << i; if (!m) return false; }
        parityMask = m; parityEye = eye; BVR_LOG("[ac4 parity] %s-eye frames see the other eye's frame counters (mask %02X)", eye < 0 ? "LEFT" : "RIGHT", m); return true; }
    if (!_stricmp(args, "counters")) { counterStage = 1; BVR_LOG("[ac4 counters] armed"); return true; }
    if (!_strnicmp(args, "menushape ", 10) && isdigit((unsigned char)args[10])) { menuShape = std::clamp(atoi(args + 10), 0, 2); menuFrames = menuShaped = 0;
        BVR_LOG("[ac4 menushape] mode %d (%s)", menuShape.load(), menuShape == 1 ? "aspect field before the rebuild" : menuShape == 2 ? "projection after the rebuild" : "off"); return true; }
    if (!_stricmp(args, "afwpose pair")) { afwPosePair = true; BVR_LOG("[ac4 afw] AFWSHADOW pose: ONE head sample per L/R pair"); return true; }
    if (!_stricmp(args, "afwpose frame")) { afwPosePair = false; BVR_LOG("[ac4 afw] AFWSHADOW pose: a head sample every frame"); return true; }
    if (!_stricmp(args, "afwhold on")) { afwHold = true; BVR_LOG("[ac4 afw] AFWSHADOW hold ON: AFW frames keep the native world hold (L held, R updates)"); return true; }
    if (!_stricmp(args, "afwhold off")) { afwHold = false; BVR_LOG("[ac4 afw] AFWSHADOW hold OFF: the world runs every AFW frame"); return true; }
    if (!_strnicmp(args, "slot ", 5) && isdigit((unsigned char)args[5])) { slotMode = std::clamp(atoi(args + 5), 0, 2); slotHaveR = false;
        BVR_LOG("[ac4 slot] SLOTFIX mode %d (%s)", slotMode.load(), slotMode == 2 ? "clock frame counter +1 per pair, same on both eyes" : slotMode == 1 ? "counter counts update frames" : "off: counter as the game"); return true; }
    if (!_stricmp(args, "slotlog")) { slotLog = 6; return true; }
    if (!_strnicmp(args, "fullview ", 9) && isdigit((unsigned char)args[9])) { fullMode = std::clamp(atoi(args + 9), 0, 3); forceFull = fullMode.load() != 0;
        vr::set_hud_crop_to_aspect(!uiView.load() && fullMode.load() >= 2);   // UIVIEW: the HUD fills the sheet stretched; the 16:9 quad un-stretches it (no crop)
        BVR_LOG("[ac4 test] FULLVIEW mode %d (%s)", fullMode.load(), fullMode == 3 ? "TIMESPLIT: full rectangle only inside the view rebuild / culling build; HUD keeps its band" : fullMode == 2 ? "camera caller only (never fires)" : fullMode == 1 ? "every request widened (old)" : "off: game letterbox"); return true; }
    if (!_stricmp(args, "viewrects")) { BVR_LOG("[ac4 uiband] %u: fixes %u | uiview %u swaps %u", unsigned(uiBand.load()), uiBandFixes.load(), unsigned(uiView.load()), uiViewSwaps.load()); BVR_LOG("[ac4 viewrect] TIMESPLIT swaps %u band %.1f %.1f %.1f %.1f full %.1f %.1f %.1f %.1f", tsSwaps.load(), tsBand[0], tsBand[1], tsBand[2], tsBand[3], tsFull[0], tsFull[1], tsFull[2], tsFull[3]); AcquireSRWLockShared(&vrcLock); for (auto& c : vrCallers) if (c.ret) BVR_LOG("[ac4 viewrect] caller %08X calls %u forced %u last mode %d", unsigned(c.ret), c.calls, c.forced, c.mode); ReleaseSRWLockShared(&vrcLock); return true; }
    if (!_stricmp(args, "heldbranch off")) { AcquireSRWLockExclusive(&hbLock); heldBranches[0] = 0; ReleaseSRWLockExclusive(&hbLock); anyHeldBranch = false; BVR_LOG("[ac4 branch] HELDBRANCH off: every branch paused on the held frame"); return true; }
    if (!_strnicmp(args, "heldbranch ", 11)) { AcquireSRWLockExclusive(&hbLock); strcpy_s(heldBranches, args + 11); ReleaseSRWLockExclusive(&hbLock); anyHeldBranch = heldBranches[0] != 0; heldRuns = 0;
        BVR_LOG("[ac4 branch] HELDBRANCH on: %s run on the held frame (zero clock step)", heldBranches); return true; }
    if (!_stricmp(args, "heldrun off")) { heldRunIdx = -1; BVR_LOG("[ac4 branch] HELDRUN off: every branch paused on the held frame"); return true; }
    if (!_strnicmp(args, "heldrun ", 8)) { const int n = atoi(args + 8); AcquireSRWLockShared(&siteLock); const uintptr_t r = n >= 0 && unsigned(n) < siteCount ? sites[n].ret : 0; ReleaseSRWLockShared(&siteLock);
        heldRunIdx = r ? n : -1; BVR_LOG("[ac4 branch] HELDRUN %d (site %08X) runs on the held frame", r ? n : -1, unsigned(r)); return true; }
    if (onoff("uiband", uiBand) || onoff("uiview", uiView)) return true;
    if (onoff("hold", holdOn) || onoff("branches", pauseBranches) || onoff("zerostep", zeroStep) || onoff("freeze", freezeWorld) || onoff("eyes", eyeApply) || onoff("sameeye", sameEye) || onoff("freeloads", freeLoads) || onoff("titlegate", titleGate) || onoff("fullview", forceFull) || onoff("lenshold", lensHold) || onoff("rayfix", rayFix) || onoff("cull", cullHead) || onoff("load3d", load3d) || onoff("cullfrust", cullFrust) || onoff("cullunturn", cullUnturn) || onoff("fovarg", fovArg)) return true;
    if (!_strnicmp(args, "raysign ", 8)) { raySign = std::clamp(atoi(args + 8), -1, 1); BVR_LOG("[ac4 rayfix] offset sign %d", raySign.load()); return true; }
    if (!_strnicmp(args, "cullscale ", 10)) { cullScale = std::clamp(float(atof(args + 10)), .5f, 3.f); BVR_LOG("[ac4 cull] fov tangent scale %.2f", cullScale.load()); return true; }
    if (!_stricmp(args, "revprojloose on") || !_stricmp(args, "revprojloose off")) { revProjLoose = !_stricmp(args, "revprojloose on"); BVR_LOG("[ac4 revproj] loose match %s", revProjLoose.load() ? "on" : "off"); return true; }
    if (!_stricmp(args, "ofxr on") || !_stricmp(args, "ofxr off")) { set_ofxr_allowed(!_stricmp(args, "ofxr on")); return true; }
    if (!_stricmp(args, "ofxr")) { BVR_LOG("[ac4 ofxr] setting %d | this start %s | layer %s", ofxr_allowed() ? 1 : 0, ofxrAllowedAtStart ? "allowed" : "kept out", ofxr_loaded() ? "LOADED" : "not loaded"); return true; }
    if (!_strnicmp(args, "moonsrc", 7)) { if (args[7] == ' ' && isdigit((unsigned char)args[8])) { moonSrc = std::clamp(atoi(args + 8), 0, 2); wchar_t t[8]; swprintf_s(t, L"%d", moonSrc.load()); WritePrivateProfileStringW(L"AC4VR", L"MoonSrc", t, settingsPath); }
        BVR_LOG("[ac4 moonsrc] mode %d | moon source patched %u (+%u same-frame copies)", moonSrc.load(), msPatched.load(), msSame.load()); return true; }
    if (!_strnicmp(args, "revproj", 7)) { if (args[7] == ' ' && isdigit((unsigned char)args[8])) { revProj = std::clamp(atoi(args + 8), 0, 4); wchar_t t[8]; swprintf_s(t, L"%d", revProj.load()); WritePrivateProfileStringW(L"AC4VR", L"RevProj", t, settingsPath); }
        BVR_LOG("[ac4 revproj] mode %d | uploads matched %u, patched %u, unmatched %u", revProj.load(), rpSeen.load(), rpPatched.load(), rpMiss.load()); return true; }
    if (!_strnicmp(args, "eyerays ", 8) && isdigit((unsigned char)args[8])) { eyeRays = std::clamp(atoi(args + 8), 0, 4); wchar_t t[8]; swprintf_s(t, L"%d", eyeRays.load());
        WritePrivateProfileStringW(L"AC4VR", L"EyeRays", t, settingsPath); unsigned u, mp, pt; bvr::frame_inspector::cb_patch_counts(&u, &mp, &pt);
        BVR_LOG("[ac4 eyerays] mode %d | axes seen %u, patched %u, ratio misses %u | constant uploads checked %u, maps %u, changed %u", eyeRays.load(), erSeen.load(), erPatched.load(), erRatioMiss.load(), u, mp, pt); return true; }
    if (!_stricmp(args, "uveye on") || !_stricmp(args, "uveye off")) { uvEye = !_stricmp(args, "uveye on"); WritePrivateProfileStringW(L"AC4VR", L"UvEye", uvEye ? L"1" : L"0", settingsPath);
        BVR_LOG("[ac4 uveye] %s (patched %u, other %u)", uvEye ? "on" : "off", uvPatched.load(), uvOther.load()); return true; }
    if (!_stricmp(args, "eyedir game") || !_stricmp(args, "eyedir eye") || !_stricmp(args, "eyedir all")) {
        const int m = !_stricmp(args, "eyedir all") ? 2 : !_stricmp(args, "eyedir game") ? 1 : 0; eyeDirMode = m; eyeDirGame = m != 0;
        wchar_t v[4]; swprintf_s(v, L"%d", m); WritePrivateProfileStringW(L"AC4VR", L"EyeDir", v, settingsPath);
        BVR_LOG("[ac4 eyedir] %s (patched %u, beyond v1's gate %u, object-space %u)", m == 2 ? "all: camera aim from the head-free game camera in every 3D draw" : m == 1 ? "game: camera aim from the head-free game camera" : "eye: as the game", edPatched.load(), edMissV1.load(), edObj.load()); return true; }
    // FINDVEC (2026-11-24, EYEPOS did not change the lighting position): `aa ac4 findvec x y z [tol]` scans committed private RW memory
    // for 3 consecutive floats within tol (default 0.002) of (x,y,z) on a helper thread; logs up to 40 addresses (exe-relative when
    // inside the module). `aa ac4 watchaddr <hex> [w]`: hardware watch on that address (reads+writes, or writes with w) - names the code.
    if (!_strnicmp(args, "findvec ", 8)) {
        static float fv[4]; fv[3] = .002f; const int n = sscanf_s(args + 8, "%f %f %f %f", &fv[0], &fv[1], &fv[2], &fv[3]); if (n < 3) return true;
        BVR_LOG("[ac4 findvec] scanning for %.4f %.4f %.4f (tol %.4f)", fv[0], fv[1], fv[2], fv[3]);
        HANDLE th = CreateThread(nullptr, 0, [](void*) -> DWORD {
            unsigned hits = 0; MEMORY_BASIC_INFORMATION mi{}; const uintptr_t me = uintptr_t(GetModuleHandleW(nullptr));
            for (uintptr_t a = 0x10000; a < 0x7FFF0000 && VirtualQuery(reinterpret_cast<void*>(a), &mi, sizeof mi); a = uintptr_t(mi.BaseAddress) + mi.RegionSize) {
                if (mi.State != MEM_COMMIT || (mi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(mi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE))) continue;
                const float* p = static_cast<const float*>(mi.BaseAddress); const size_t cnt = mi.RegionSize / 4;
                __try { for (size_t i = 0; i + 2 < cnt && hits < 40; ++i)
                    if (std::fabs(p[i] - fv[0]) < fv[3] && std::fabs(p[i + 1] - fv[1]) < fv[3] && std::fabs(p[i + 2] - fv[2]) < fv[3]) {
                        const uintptr_t at = uintptr_t(p + i); ++hits;
                        BVR_LOG("[ac4 findvec] %08X%s (%.4f %.4f %.4f) region %08X type %s", unsigned(at), at >= me && at < me + 0x4A00000 ? " (in the exe image)" : "", p[i], p[i + 1], p[i + 2], unsigned(uintptr_t(mi.BaseAddress)), mi.Type == MEM_IMAGE ? "image" : mi.Type == MEM_MAPPED ? "mapped" : "private"); }
                } __except (EXCEPTION_EXECUTE_HANDLER) {}
            }
            BVR_LOG("[ac4 findvec] done: %u hits", hits); return 0; }, nullptr, 0, nullptr);
        if (th) CloseHandle(th); return true;
    }
    if (!_strnicmp(args, "reflsize ", 9)) { refl_size_set(float(atof(args + 9))); return true; }
    if (!_stricmp(args, "reflcull off") || !_stricmp(args, "reflcull on") || !_stricmp(args, "reflcull all")) { refl_cull_set(!_stricmp(args, "reflcull all") ? 2 : !_stricmp(args, "reflcull off") ? 1 : 0); return true; }
    if (!_strnicmp(args, "watchaddr ", 10)) {
        static uintptr_t wa; static bool wo; unsigned v = 0; char w[4]{}; sscanf_s(args + 10, "%x %3s", &v, w, 3); wa = v; wo = w[0] == 'w';
        hw_watch::set_module(base, 0x4A00000); BVR_LOG("[ac4 watch] address %08X (%s)", v, wo ? "writes" : "reads+writes");
        HANDLE th = CreateThread(nullptr, 0, [](void*) -> DWORD { hw_watch::arm(wa, wo, "addr"); return 0; }, nullptr, 0, nullptr); if (th) CloseHandle(th); return true;
    }
    if (!_stricmp(args, "headaim status") || !_stricmp(args, "headaim 0") || !_stricmp(args, "headaim 1") || !_stricmp(args, "headaim 2") || !_strnicmp(args, "headaim mask ", 13)) {
        if (!_strnicmp(args, "headaim mask ", 13)) haMask = unsigned(strtoul(args + 13, nullptr, 16)); else if (_stricmp(args, "headaim status")) haMode = args[8] - '0';
        BVR_LOG("[ac4 headaim] mode %d (0 off, 1 while the reticle is up, 2 always) mask %02X", haMode.load(), haMask.load());
        for (int k = 0; k < 6; ++k) BVR_LOG("[ac4 headaim]   site %d %08X %s: calls %u, while aiming %u, steered %u | camera system %p", k, unsigned(kCamGetSites[k]), haPatched[k] ? "on" : "--", haCalls[k].load(), haAimCalls[k].load(), haSteered[k].load(), reinterpret_cast<void*>(haSelf[k].load()));
        return true; }
    if (!_stricmp(args, "posfreeze on") || !_stricmp(args, "posfreeze off")) { posFreeze = !_stricmp(args, "posfreeze on"); posFreezeTake = posFreeze.load(); BVR_LOG("[ac4 posfreeze] %s", posFreeze.load() ? "ON: head position held, rotation live" : "off"); return true; }
    if (!_strnicmp(args, "headcam", 7) && (args[7] == 0 || args[7] == ' ')) {
        if (!_stricmp(args, "headcam reload")) { AcquireSRWLockExclusive(&haLock); ha_load("command"); ReleaseSRWLockExclusive(&haLock); return true; }
        AcquireSRWLockShared(&haLock); const bool ok = haPlug.command && haPlug.command(args); ReleaseSRWLockShared(&haLock);
        if (!ok) BVR_LOG("[ac4 headaim-plugin] no plugin loaded - '%s' ignored", args); return true; }
    if (!_strnicmp(args, "findcam ", 8) && args[8] >= '1' && args[8] <= '3' && !args[9]) { findcam(args[8] - '0'); return true; }
    if (!_strnicmp(args, "headdirect", 10)) { const char* a = args + 10; while (*a == ' ') ++a;
        if (!_strnicmp(a, "yaw ", 4) || !_strnicmp(a, "pitch ", 6)) { HdAxis& ax = a[0] == 'y' ? hdYaw : hdPitch; unsigned ad = 0; int k = 0; float sg = 1; sscanf_s(a + (a[0] == 'y' ? 4 : 6), "%x %d %f", &ad, &k, &sg); ax.a = ad; ax.kind = k ? 1 : 0; ax.sign = sg < 0 ? -1.f : 1.f; ax.written = 0; ax.moved = 0; }
        else if (!_stricmp(a, "on") || !_stricmp(a, "off")) { hdOn = !_stricmp(a, "on") ? 1 : 0; hdYaw.written = 0; hdYaw.moved = 0; hdPitch.written = 0; hdPitch.moved = 0; }
        BVR_LOG("[ac4 headdirect] %s | yaw %08X %s sign %+.0f | pitch %08X %s sign %+.0f | writes %u, cut-outs %u | yaw err %.1f pitch err %.1f deg", hdOn.load() ? "ON" : "off",
            unsigned(hdYaw.a), hdYaw.kind ? "deg" : "rad", hdYaw.sign, unsigned(hdPitch.a), hdPitch.kind ? "deg" : "rad", hdPitch.sign, hdWrites.load(), hdCuts.load(), hsYawErr.load() * 57.2958f, hsPitchErr.load() * 57.2958f); return true; }
    if (!_strnicmp(args, "camsteady ", 10)) { float m = 0, b = csBeta.load(); sscanf_s(args + 10, "%f %f", &m, &b); csMin = std::clamp(m, 0.f, 30.f); csBeta = std::clamp(b, 0.f, 100.f);
        wchar_t w[32]; swprintf_s(w, L"%.2f", csMin.load()); WritePrivateProfileStringW(L"AC4VR", L"CamSteady", w, settingsPath); swprintf_s(w, L"%.2f", csBeta.load()); WritePrivateProfileStringW(L"AC4VR", L"CamSteadyBeta", w, settingsPath);
        BVR_LOG("[ac4 camsteady] %s min %.2f Hz beta %.2f | filtered cameras %u, last heading correction %.3f deg", csMin.load() > 0 ? "ON" : "off", csMin.load(), csBeta.load(), csFrames.load(), csLastCorrDeg.load()); return true; }
    if (!_strnicmp(args, "menusrc ", 8) && args[8] >= '0' && args[8] <= '2' && !args[9]) { menuSrc = args[8] - '0'; const wchar_t v[2] = {wchar_t(L'0' + menuSrc.load()), 0}; WritePrivateProfileStringW(L"AC4VR", L"MenuSrc", v, settingsPath);
        BVR_LOG("[ac4 menu] MENUSRC %d (%s) | update-frame notes %u, held frames skipped %u", menuSrc.load(), menuSrc == 0 ? "text rule (old)" : menuSrc == 1 ? "text OR the game's own pause on update frames" : "the game's own pause only", msrcUpd.load(), msrcSkip.load()); return true; }
    if (!_strnicmp(args, "pauseholdms ", 12)) { pauseHoldMs = unsigned(std::clamp(atoi(args + 12), 0, 5000)); wchar_t b[16]; swprintf_s(b, L"%u", pauseHoldMs.load()); WritePrivateProfileStringW(L"AC4VR", L"PauseHoldMs", b, settingsPath); vr::set_flat_hold_ms(pauseHoldMs.load());
        BVR_LOG("[ac4 menu] PAUSEHOLDMS %u: world-less frames show the last 3D picture at most this long", pauseHoldMs.load()); return true; }
    if (!_strnicmp(args, "cullhold ", 9)) { cullHoldDeg = std::clamp(float(atof(args + 9)), 0.f, 45.f); wchar_t b[32]; swprintf_s(b, L"%.1f", cullHoldDeg.load()); WritePrivateProfileStringW(L"AC4VR", L"CullHold", b, settingsPath);
        BVR_LOG("[ac4 cull] CULLHOLD %.1f deg (0 = live head) | retakes %u, held writes %u", cullHoldDeg.load(), chRetakes.load(), chHeld.load()); return true; }
    if (!_stricmp(args, "cullholdpos 0") || !_stricmp(args, "cullholdpos 1")) { cullHoldPos = args[12] - '0'; WritePrivateProfileStringW(L"AC4VR", L"CullHoldPos", cullHoldPos ? L"1" : L"0", settingsPath);
        BVR_LOG("[ac4 cull] CULLHOLDPOS %d (%s)", cullHoldPos.load(), cullHoldPos ? "head centre" : "this frame's eye position (old)"); return true; }
    if (!_strnicmp(args, "headstick", 9)) { const char* a = args + 9; while (*a == ' ') ++a;
        if (!_stricmp(a, "on") || !_stricmp(a, "off")) { headStick = !_stricmp(a, "on"); WritePrivateProfileStringW(L"AC4VR", L"HeadStick", headStick ? L"1" : L"0", settingsPath); }
        else if (!_strnicmp(a, "gain ", 5)) hsGain = std::clamp(float(atof(a + 5)), .2f, 20.f);
        else if (!_strnicmp(a, "dz ", 3)) hsDz = std::clamp(float(atof(a + 3)), 0.f, .4f);
        else if (!_strnicmp(a, "smooth ", 7)) hsTau = std::clamp(float(atof(a + 7)), 0.f, .5f);
        else if (!_strnicmp(a, "sign ", 5)) { float x = 1, y = 1, c = 1; sscanf_s(a + 5, "%f %f %f", &x, &y, &c); hsSignX = x < 0 ? -1.f : 1.f; hsSignY = y < 0 ? -1.f : 1.f; hsSignC = c < 0 ? -1.f : 1.f; }
        BVR_LOG("[ac4 headstick] smoothing %.3f s | %s gain %.2f dz %.2f signs x %+.0f y %+.0f comp %+.0f | active %d frames %u injected %u | yaw err %.1f deg pitch err %.1f deg | camera turn absorbed %.1f deg",
            hsTau.load(), headStick.load() ? "ON" : "off", hsGain.load(), hsDz.load(), hsSignX.load(), hsSignY.load(), hsSignC.load(), int(hsActive.load()), hsFrames.load(), hsInjected.load(),
            hsYawErr.load() * 57.2958f, hsPitchErr.load() * 57.2958f, hsCompSum.load() * 57.2958f); return true; }
    if (!_strnicmp(args, "reflcam ", 8) && args[8] >= '0' && args[8] <= '3' && !args[9]) { reflCam = args[8] - '0'; const wchar_t v[2] = {wchar_t(L'0' + reflCam.load()), 0}; WritePrivateProfileStringW(L"AC4VR", L"ReflCam", v, settingsPath);
        BVR_LOG("[ac4 reflcam] mode %d (%s) | reflection uploads %u, moved %u, too far %u, unusable %u", reflCam.load(), reflCam == 0 ? "game, measure only" : reflCam == 1 ? "each eye's own mirror point (draw's eye)" : reflCam == 2 ? "halfway" : "v1 (camera at upload)", rcSeen.load(), rcPatched.load(), rcFar.load(), rcBad.load()); return true; }
    if (!_stricmp(args, "eyeposcb on") || !_stricmp(args, "eyeposcb off")) { eyePosCb = !_stricmp(args, "eyeposcb on"); WritePrivateProfileStringW(L"AC4VR", L"EyePosCb", eyePosCb ? L"1" : L"0", settingsPath);
        BVR_LOG("[ac4 eyeposcb] %s (patched %u)", eyePosCb ? "on: lighting constants get each eye's own position" : "off", epcPatched.load()); return true; }
    if (!_stricmp(args, "mknewest on") || !_stricmp(args, "mknewest off")) { mkNewest = !_stricmp(args, "mknewest on");
        BVR_LOG("[ac4 markers] MKNEWEST %s", mkNewest.load() ? "on: each marker uses its newest anchor" : "off: first anchor found (old)"); return true; }
    if (!_strnicmp(args, "window ", 7)) {   // WINDOW: `aa ac4 window on|off [distance_m width_m]` (saved)
        char w[8]{}; float d = 0, wd = 0; const int n = sscanf_s(args + 7, "%7s %f %f", w, unsigned(sizeof w), &d, &wd);
        if (n < 1 || (_stricmp(w, "on") && _stricmp(w, "off"))) return false;
        float cd = 0, cw = 0; { wchar_t t[16]; GetPrivateProfileStringW(L"AC4VR", L"WindowDist", L"300", t, 16, settingsPath); cd = float(_wtoi(t)) * .01f;
                                GetPrivateProfileStringW(L"AC4VR", L"WindowWidth", L"430", t, 16, settingsPath); cw = float(_wtoi(t)) * .01f; }
        if (n >= 3 && d > .5f && wd > .3f) { cd = d; cw = wd; }
        const bool on = !_stricmp(w, "on"); vr::set_window_mode(on, cd, cw); bvr::acb::window_screen_changed(on);   // WINLIVE
        wchar_t t[16]; WritePrivateProfileStringW(L"AC4VR", L"Window", on ? L"1" : L"0", settingsPath);
        swprintf_s(t, L"%d", int(std::lround(cd * 100))); WritePrivateProfileStringW(L"AC4VR", L"WindowDist", t, settingsPath);
        swprintf_s(t, L"%d", int(std::lround(cw * 100))); WritePrivateProfileStringW(L"AC4VR", L"WindowWidth", t, settingsPath);
        BVR_LOG("[ac4 window] %s, screen %.2f m away, %.2f m wide", on ? "ON" : "off", cd, cw); return true; }
    if (!_stricmp(args, "loadrecentre on") || !_stricmp(args, "loadrecentre off")) { loadRecentre = !_stricmp(args, "loadrecentre on"); WritePrivateProfileStringW(L"AC4VR", L"LoadRecentre", loadRecentre ? L"1" : L"0", settingsPath);
        BVR_LOG("[ac4 load] LOADRECENTRE %s", loadRecentre ? "on" : "off"); return true; }
    if (!_stricmp(args, "steadyhead on") || !_stricmp(args, "steadyhead off")) { steadyHead = !_stricmp(args, "steadyhead on"); WritePrivateProfileStringW(L"AC4VR", L"SteadyHead", steadyHead ? L"1" : L"0", settingsPath);
        BVR_LOG("[ac4 steadyhead] %s", steadyHead.load() ? "on: heading from forward + up (steady when the game camera looks down)" : "off: heading from the flattened forward row"); return true; }
    if (!_stricmp(args, "samecam on") || !_stricmp(args, "samecam off")) { sameCam = !_stricmp(args, "samecam on"); BVR_LOG("[ac4 samecam] %s", sameCam.load() ? "on: both eyes at the head position" : "off"); return true; }
    if (!_stricmp(args, "nocap on") || !_stricmp(args, "nocap off")) { noCap = !_stricmp(args, "nocap on"); WritePrivateProfileStringW(L"AC4VR", L"NoCap", noCap ? L"1" : L"0", settingsPath);
        BVR_LOG("[ac4 nocap] %s (deadlines cleared %u)", noCap ? "on: the game's ~64 fps frame cap is off" : "off: the game's own frame cap", capClears.load()); return true; }
    if (!_stricmp(args, "nocap")) { BVR_LOG("[ac4 nocap] %s, deadlines cleared %u", noCap.load() ? "on" : "off", capClears.load()); return true; }
    if (!_stricmp(args, "eyepos on") || !_stricmp(args, "eyepos off")) { eyePos = !_stricmp(args, "eyepos on"); WritePrivateProfileStringW(L"AC4VR", L"EyePos", eyePos ? L"1" : L"0", settingsPath);
        BVR_LOG("[ac4 eyepos] %s (frame-start writes %u, camera-system writes %u)", eyePos ? "on: each eye's own position for the engine's lighting constants" : "off", eyePosWrites.load(), eyePosSys.load()); return true; }
    if (!_strnicmp(args, "camoff ", 7)) {   // EDWARDOFF (2026-11-25): live A/B of the panel's camera offset on the loading hologram (not saved)
        int i = -1; float v = 0; if (sscanf_s(args + 7, "%d %f", &i, &v) == 2 && i >= 0 && i < 6) camOff[i] = i < 3 ? v * .01f : v;
        BVR_LOG("[ac4 camoffset] live: sideways %.2f up %.2f forward %.2f m | look up %.0f turn %.0f tilt %.0f deg", camOff[0].load(), camOff[1].load(), camOff[2].load(), camOff[3].load(), camOff[4].load(), camOff[5].load()); return true; }
    if (!_stricmp(args, "recentre")) { recentre = true; BVR_LOG("[ac4 load] recentre requested (command)"); return true; }
    if (!_stricmp(args, "loadrec on")) { loadRec = true; BVR_LOG("[ac4 loadrec] armed for the next load"); return true; }
    if (!_stricmp(args, "cbskip on") || !_stricmp(args, "cbskip off")) { cbSkip = !_stricmp(args, "cbskip on"); BVR_LOG("[ac4 perf] CBSKIP %s (checked %u, skipped %u)", cbSkip.load() ? "on" : "off", cbChecked.load(), cbSkipped.load()); return true; }
    if (!_stricmp(args, "loadalways on") || !_stricmp(args, "loadalways off")) { const bool v = !_stricmp(args, "loadalways on"); afw::set_load_always(v); loadSynthLast = -1; WritePrivateProfileStringW(L"AC4VR", L"LoadAfwAlways", v ? L"1" : L"0", settingsPath);
        BVR_LOG("[ac4 load] LOADALWAYS %s", v ? "on: loading screens pair both eyes from ONE frame even with the panel AFW off" : "off: loading screens follow the panel AFW switch"); return true; }
    if (!_stricmp(args, "loadafw on") || !_stricmp(args, "loadafw off")) { loadSynthLast = -1; loadAfw = !_stricmp(args, "loadafw on"); WritePrivateProfileStringW(L"AC4VR", L"LoadAfw", loadAfw ? L"1" : L"0", settingsPath); vr::set_load_synth_hook(loadAfw.load() ? &afw::synth_load : nullptr); return true; }
    if (!_stricmp(args, "cpupin on") || !_stricmp(args, "cpupin off")) { cpuPin = !_stricmp(args, "cpupin on"); WritePrivateProfileStringW(L"AC4VR", L"CpuPin", cpuPin ? L"1" : L"0", settingsPath); apply_cpu_pin(cpuPin.load()); return true; }
    if (!_stricmp(args, "wcread on") || !_stricmp(args, "wcread off")) { wcRead = !_stricmp(args, "wcread on"); BVR_LOG("[ac4 perf] WCREAD %s", wcRead.load() ? "on: streaming loads for mapped constant reads" : "off: plain reads"); return true; }
    if (!_stricmp(args, "cbtap on") || !_stricmp(args, "cbtap off")) { const bool on = !_stricmp(args, "cbtap on"); bvr::frame_inspector::set_cb_patch(on ? &cb_patch_all : nullptr);
        BVR_LOG("[ac4 cbtap] constant-upload tap %s", on ? "ON" : "OFF (no GetDesc per Map, no patches)"); return true; }
    if (!_stricmp(args, "loadcam on") || !_stricmp(args, "loadcam off")) { loadCam = !_stricmp(args, "loadcam on"); WritePrivateProfileStringW(L"AC4VR", L"LoadCam", loadCam ? L"1" : L"0", settingsPath);
        BVR_LOG("[ac4 load] LOADCAM %s (pairs shared %u)", loadCam ? "on" : "off", loadCamShared.load()); return true; }
    if (!_stricmp(args, "cullproj on") || !_stricmp(args, "cullproj off")) { cullProj = !_stricmp(args, "cullproj on"); WritePrivateProfileStringW(L"AC4VR", L"CullProj", cullProj ? L"1" : L"0", settingsPath);
        BVR_LOG("[ac4 cull] CULLPROJ %s (writes %u)", cullProj ? "on" : "off", cullProjWrites.load()); return true; }
    if (!_stricmp(args, "fovlate on") || !_stricmp(args, "fovlate off")) { fovLate = !_stricmp(args, "fovlate on"); WritePrivateProfileStringW(L"AC4VR", L"FovLate", fovLate ? L"1" : L"0", settingsPath);
        BVR_LOG("[ac4 lens] FOVLATE %s (writes %u, later rebuilds given the eye fov back %u)", fovLate ? "on" : "off", fovLateWrites.load(), fovLateRestores.load()); return true; }
    if (!_strnicmp(args, "turnmargin ", 11)) { turnMargin = std::clamp(float(atof(args + 11)), 1.f, 1.5f); wchar_t t[16]; swprintf_s(t, L"%d", int(std::lround(turnMargin.load() * 100)));
        WritePrivateProfileStringW(L"AC4VR", L"TurnMargin", t, settingsPath); BVR_LOG("[ac4 lens] TURNMARGIN angled-eye lens x%.2f", turnMargin.load()); return true; }
    if (!_stricmp(args, "menuaspect on") || !_stricmp(args, "menuaspect off")) { menuAspectFix = !_stricmp(args, "menuaspect on"); menuAspectLogs = 0; BVR_LOG("[ac4 menueyecam] MENUASPECT %s", menuAspectFix.load() ? "on" : "off"); return true; }
    if (!_stricmp(args, "menuproj2 on") || !_stricmp(args, "menuproj2 off")) { menuProj2 = !_stricmp(args, "menuproj2 on"); BVR_LOG("[ac4 menueyecam] MENUPROJ2 %s", menuProj2.load() ? "on: card lens = eye lens" : "off: card keeps the game's fixed lens"); return true; }
    if (!_strnicmp(args, "menutag ", 8)) { menuTag = float(atof(args + 8)); BVR_LOG("[ac4 menueyecam] MENUTAG left-eye menu camera +%.3f sideways", menuTag.load()); return true; }
    if (!_stricmp(args, "menunext on") || !_stricmp(args, "menunext off")) { menuNextEye = !_stricmp(args, "menunext on"); BVR_LOG("[ac4 menueyecam] MENUNEXT %s", menuNextEye.load() ? "on: layer gets the eye after the coming frame" : "off"); return true; }
    if (!_strnicmp(args, "menuworld ", 10)) { { const char* x = args + 10; menuWorld = !_stricmp(x, "auto") ? 0.f : std::clamp(float(atof(x)), .01f, 8.f); } wchar_t w[16]; swprintf_s(w, L"%d", int(std::lround(menuWorld.load() * 1000)));
        WritePrivateProfileStringW(L"AC4VR", L"MenuWorld", w, settingsPath); BVR_LOG("[ac4 menuworld] eye separation in menus x%.3f (%s)", menu_world_now(), menuWorld.load() > 0 ? "fixed" : "auto: card at the HUD distance"); return true; }
    if (!_stricmp(args, "menueyecam on") || !_stricmp(args, "menueyecam off")) { menuEyeCam = !_stricmp(args, "menueyecam on"); WritePrivateProfileStringW(L"AC4VR", L"MenuEyeCam", menuEyeCam ? L"1" : L"0", settingsPath);
        BVR_LOG("[ac4 menueyecam] %s (view subs %u, proj subs %u, no camera %u, predictions right %u wrong %u)", menuEyeCam.load() ? "on: menu hologram drawn with each eye's own camera" : "off: as before (head camera, wide fov)", menuEyeCamSubs.load(), menuEyeProjSubs.load(), menuEyeCamMiss.load(), predOk.load(), predBad.load()); return true; }
    if (!_stricmp(args, "menuflat on") || !_stricmp(args, "menuflat off")) { menuFlat = !_stricmp(args, "menuflat on"); WritePrivateProfileStringW(L"AC4VR", L"MenuFlat", menuFlat ? L"1" : L"0", settingsPath);
        vr::set_flat_hold(pauseHoldWant.load() && !(menuFlat.load() && menuNow.load()));
        BVR_LOG("[ac4 menu] MENUFLAT %s", menuFlat.load() ? "on: pause / map shown as one flat picture on the floating screen (like the main menu)" : "off: pause / map in stereo"); return true; }
    if (!_strnicmp(args, "cullaim ", 8)) { cullAimMs = std::clamp(atoi(args + 8), 0, 3000); BVR_LOG("[ac4 cull] CULLAIM %d ms: no head pose in the camera object after the aim press (skipped writes so far %u)", cullAimMs.load(), cullAimSkips.load()); return true; }
    if (!_stricmp(args, "menucull on") || !_stricmp(args, "menucull off")) { menuCullOff = !_stricmp(args, "menucull on"); BVR_LOG("[ac4 cull] MENUCULL %s", menuCullOff.load() ? "on: no head pose in the camera system while a menu is up" : "off: head pose in menus too (old)"); return true; }
    if (!_stricmp(args, "holdpacket on") || !_stricmp(args, "holdpacket off")) { holdPacket = !_stricmp(args, "holdpacket on"); BVR_LOG("[ac4 hold] HOLDPACKET %s", holdPacket.load() ? "on" : "off"); return true; }
    if (!_stricmp(args, "earlypause on") || !_stricmp(args, "earlypause off")) { earlyPause = !_stricmp(args, "earlypause on"); BVR_LOG("[ac4 menu] EARLYPAUSE %s", earlyPause.load() ? "on" : "off"); return true; }
    if (!_stricmp(args, "quithold on") || !_stricmp(args, "quithold off")) { quitHoldCut = !_stricmp(args, "quithold on"); BVR_LOG("[ac4 menu] QUITHOLD %s (menu world-less frames held at most 1 s: %s)", quitHoldCut.load() ? "on" : "off", quitHoldCut.load() ? "yes" : "no, 3 s"); return true; }
    if (!_stricmp(args, "pausehold on") || !_stricmp(args, "pausehold off")) { const bool on = !_stricmp(args, "pausehold on"); pauseHoldWant = on; vr::set_flat_hold(on && !(menuFlat.load() && menuNow.load()));
        WritePrivateProfileStringW(L"AC4VR", L"PauseHold", on ? L"1" : L"0", settingsPath); BVR_LOG("[ac4 lens] PAUSEHOLD %s", on ? "on: brief world-less frames show the last 3D picture" : "off"); return true; }
    if (!_stricmp(args, "menulens on") || !_stricmp(args, "menulens off")) { menuLens = !_stricmp(args, "menulens on"); WritePrivateProfileStringW(L"AC4VR", L"MenuLens", menuLens ? L"1" : L"0", settingsPath);
        BVR_LOG("[ac4 lens] MENULENS %s (menu frames with angled eyes %u)", menuLens ? "on: angled eyes while a menu is up" : "off", menuLensFrames.load()); return true; }
    if (!_strnicmp(args, "menusize ", 9)) { const char* x = args + 9; menuSize = !_stricmp(x, "auto") ? 0.f : std::clamp(float(atof(x)), .05f, 1.f);
        BVR_LOG("[ac4 menushift] MENUSIZE %s (now %.3f)", menuSize.load() > 0 ? "fixed" : "from the HUD size", menu_ui_scale()); return true; }
    if (!_stricmp(args, "menushift room") || !_stricmp(args, "menushift head")) { menuRoom = !_stricmp(args, "menushift room"); BVR_LOG("[ac4 menushift] %s", menuRoom ? "fixed in the room" : "follows the head"); return true; }
    if (!_strnicmp(args, "menushift ", 10)) { const char* x = args + 10; if (!_stricmp(x, "on") || !_stricmp(x, "off")) menuShift = !_stricmp(x, "on"); else menuDist = std::clamp(float(atof(x)), .5f, 50.f);
        BVR_LOG("[ac4 menushift] %s, distance %.1f m", menuShift ? "on" : "off", menuDist.load()); return true; }
    if (!_stricmp(args, "lens centred")) { lensMode = 3; set_centred(true); return true; }
    if (!_stricmp(args, "lens exact")) { lensMode = 1; set_centred(false); return true; }
    if (!_stricmp(args, "lens turned")) { lensMode = 2; set_centred(false); WritePrivateProfileStringW(L"AC4VR", L"LensMode", L"2", settingsPath); BVR_LOG("[ac4 lens] TURNED eyes (centred lens per eye)"); return true; }
    if (!_stricmp(args, "status")) { status(); return true; }
    if (!_stricmp(args, "trace")) { traceLeft = 40; return true; }
    if (!_stricmp(args, "camdump")) { dump_camera(lastCam.load()); return true; }
    if (!_stricmp(args, "callers")) { AcquireSRWLockShared(&callerLock); for (auto& c : callers) if (c.ret) BVR_LOG("[ac4 camera] caller %08X calls %u tid %lu cam %p", unsigned(c.ret - base + 0x400000), c.calls, c.tid, c.cam); ReleaseSRWLockShared(&callerLock); return true; }
    // Hardware watches on the render camera / renderer state (who writes / reads them): ac4 watchcam <off> [off2], ac4 watchrs <off>
    if (!_strnicmp(args, "watchcam ", 9) || !_strnicmp(args, "readcam ", 8) || !_strnicmp(args, "watchrs ", 8)) {
        const bool rs = !_strnicmp(args, "watchrs ", 8); const bool reads = !_strnicmp(args, "readcam ", 8);
        void* obj = rs ? lastRs.load() : lastCam.load(); if (!obj) { BVR_LOG("[ac4 watch] no object yet"); return true; }
        unsigned a1 = 0, a2 = 0; sscanf_s(strchr(args, ' ') + 1, "%x %x", &a1, &a2);
        hw_watch::set_module(base, 0x4A00000);
        static uintptr_t w1, w2; static bool writesOnly; writesOnly = !reads; w1 = uintptr_t(obj) + a1; w2 = a2 ? uintptr_t(obj) + a2 : 0;
        BVR_LOG("[ac4 watch] %s %p +%X +%X (%s)", rs ? "renderer state" : "camera", obj, a1, a2, reads ? "reads+writes" : "writes");
        // Armed from a helper thread: arm() skips the calling thread, and commands run on the render thread (ACB R3).
        HANDLE th = CreateThread(nullptr, 0, [](void*) -> DWORD { hw_watch::arm(w1, writesOnly, "cam", w2); return 0; }, nullptr, 0, nullptr); if (th) CloseHandle(th); return true;
    }
    if (!_strnicmp(args, "menutext ", 9)) { const int t = atoi(args + 9); if (t < 0 || t > 500) return false; menuTextThr = unsigned(t);
        wchar_t w[16]; swprintf_s(w, L"%d", t); WritePrivateProfileStringW(L"AC4VR", L"MenuText", w, settingsPath);
        BVR_LOG("[ac4 menu] MENUTEXT threshold %d text draws per present (0 = world rule)", t); return true; }
    if (!_strnicmp(args, "menuaspect ", 11)) { const float a = float(atof(args + 11)); if (!(a > .5f && a < 2.f)) return false; menuTall = a;
        vr::set_hud_menu_aspect(mapNow.load() && a < 1.77f ? a : 16.f / 9.f); wchar_t t[16]; swprintf_s(t, L"%d", int(std::lround(a * 1000))); WritePrivateProfileStringW(L"AC4VR", L"MenuAspect", t, settingsPath);
        BVR_LOG("[ac4 menu] MENUTALL aspect %.3f (HUD box swaps %u)", a, menuTallSwaps.load()); return true; }
    if (!_strnicmp(args, "simpad", 6)) { const char* a = args + 6; while (*a == ' ') ++a; const ULONGLONG now = GetTickCount64(); int v = 0, ms = 0;
        if (!_strnicmp(a, "lt ", 3)) simLtUntil = now + ULONGLONG(std::clamp(atoi(a + 3), 0, 20000));
        else if (!_strnicmp(a, "rt ", 3)) simRtUntil = now + ULONGLONG(std::clamp(atoi(a + 3), 0, 20000));
        else if (!_strnicmp(a, "rx ", 3) && sscanf_s(a + 3, "%d %d", &v, &ms) == 2) { simRx = std::clamp(v, -32768, 32767); simRxUntil = now + ULONGLONG(std::clamp(ms, 0, 20000)); }
        else if (!_stricmp(a, "on")) simConn = true;
        else { simLtUntil = 0; simRtUntil = 0; simRxUntil = 0; simConn = false; }
        BVR_LOG("[ac4 input] SIMPAD %s (reads injected so far %u, game pad reads %u, caps answered %u, caps slot %s)", a, simReads.load(), padSlotCalls.load(), simCaps.load(), padCapsO ? "hooked" : "NONE"); return true; }
    if (!_stricmp(args, "holdinput on") || !_stricmp(args, "holdinput off")) { holdInput = !_stricmp(args, "holdinput on"); BVR_LOG("[ac4 hold] HOLDINPUT %s (button changes moved to update frames %u, game pad reads through PADSLOT %u)", holdInput.load() ? "on" : "off", holdInputFrozen.load(), padSlotCalls.load()); return true; }
    if (!_stricmp(args, "titleflat on") || !_stricmp(args, "titleflat off")) { titleFlat = !_stricmp(args, "titleflat on"); BVR_LOG("[ac4 menu] TITLEFLAT %s (front-end worlds known %u)", titleFlat.load() ? "on" : "off", frontN); return true; }
    if (!_strnicmp(args, "menuzoom ", 9)) { const float z = float(atof(args + 9)); if (!(z >= 1.f && z <= 3.f)) return false; menuZoom = z;
        wchar_t t[16]; swprintf_s(t, L"%d", int(std::lround(z * 100))); WritePrivateProfileStringW(L"AC4VR", L"MenuZoom", t, settingsPath);
        if (menuSheetMode.load()) vr::set_hud_menu_quad(6.0f, kMenuQuadPerZoom * z);   // MENUSHEET: the floating panel's width
        BVR_LOG("[ac4 menueyecam] MENUZOOM x%.2f (menu separation now x%.3f%s)", z, menu_world_now(), menuSheetMode.load() ? ", menu panel width" : ""); return true; }
    if (!_strnicmp(args, "uiwide ", 7)) { const float k = float(atof(args + 7)); if (!(k >= 1.f && k <= 4.f)) return false; uiWide = k;
        wchar_t t[16]; swprintf_s(t, L"%d", int(std::lround(k * 100))); WritePrivateProfileStringW(L"AC4VR", L"UiWide", t, settingsPath);
        BVR_LOG("[ac4 uiref] UIWIDE x%.2f (marker layer lens; 1 = the game's)", k); return true; }
    if (!_strnicmp(args, "hudboxes ", 9)) { int a = 0, b = 0, c = 0, d = 0; if (sscanf_s(args + 9, "%d %d %d %d", &a, &b, &c, &d) != 4) return false;   // HUDBOXES, percent
        vr::set_hud_boxes(a * .01f, b * .01f, c * .01f, d * .01f); wchar_t t[32]; swprintf_s(t, L"%d %d %d %d", a, b, c, d);
        WritePrivateProfileStringW(L"AC4VR", L"HudBoxes", t, settingsPath); return true; }
    if (!_stricmp(args, "uiref game")) { uiRefGame = true; BVR_LOG("[ac4 uiref] HUD layer from the head-free game camera"); return true; }
    if (!_stricmp(args, "uiref cam")) { uiRefGame = false; BVR_LOG("[ac4 uiref] HUD layer from the camera as it is (old)"); return true; }
    if (!_stricmp(args, "anchors")) {
        AcquireSRWLockShared(&anchorLock); const unsigned n = anchorN.load();
        BVR_LOG("[ac4 anchors] project calls %u, HUD-layer anchors %u (last %u):", projectCalls.load(), anchorCalls.load(), n);
        for (unsigned i = 0; i < n && i < 64; ++i) { const auto& a = anchors[i]; BVR_LOG("[ac4 anchors]   world %.2f %.2f %.2f -> ndc %.3f %.3f %.3f on %u vp %d caller %X", a.w[0], a.w[1], a.w[2], a.ndc[0], a.ndc[1], a.ndc[2], unsigned(a.on), a.which, unsigned(a.ret)); }
        ReleaseSRWLockShared(&anchorLock); return true; }
    if (!_stricmp(args, "uiref")) { if (void* l = uiLayer.load()) { float m[16]{}; read(static_cast<char*>(l) + 0x100, m, 64);
            BVR_LOG("[ac4 uiref] layer VP %.4f %.4f %.4f %.4f / %.4f %.4f %.4f %.4f / %.4f %.4f %.4f %.4f / %.3f %.3f %.3f %.3f", m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]); }
        BVR_LOG("[ac4 uiref] %s: layer %p calls %u, view subs %u, proj subs %u, camera = system %u / other %u", uiRefGame.load() ? "game" : "cam", uiLayer.load(), uiLayerCalls.load(), uiViewSubs.load(), uiProjSubs.load(), uiCamSys.load(), uiCamOther.load()); return true; }
    if (!_stricmp(args, "uiwatch")) {
        void* l = uiLayer.load(); if (!l) { BVR_LOG("[ac4 watch] no HUD layer yet"); return true; }
        hw_watch::set_module(base, 0x4A00000);
        static uintptr_t u1, u2; u1 = uintptr_t(l) + 0x100; u2 = uintptr_t(l) + 0x140;
        BVR_LOG("[ac4 watch] HUD layer %p +100 / +140 (reads+writes)", l);
        HANDLE th = CreateThread(nullptr, 0, [](void*) -> DWORD { hw_watch::arm(u1, false, "uivp", u2); return 0; }, nullptr, 0, nullptr); if (th) CloseHandle(th); return true;
    }
    if (!_stricmp(args, "watch off")) { HANDLE th = CreateThread(nullptr, 0, [](void*) -> DWORD { hw_watch::disarm(); return 0; }, nullptr, 0, nullptr); if (th) CloseHandle(th); return true; }
    return false;
}
bool selected() { return wantNative; }
void select(bool on) { wantNative = on; dlss::reset(); afw::reset(); if (on) recentre = true; }
void recenter() { recentre = true; dlss::reset(); afw::reset(); }
int present_eye() { return renderEye; }
bool camera_axes(float eye[9], float game[9], float pos[3]) { return camera_axes_impl(eye, game, pos); }   // MATCAP
// AIMMARK (2026-12-02): the aim line - mode 1 = the head-free game camera (the HUD reticle's own centre), mode 2 = the HEAD's look
// (game camera x head pose, mid-eye) - origin + unit forward in world units.
bool aim_ray(int mode, float o[3], float d[3]) {
    if (!haveGame || !stereo_active()) return false;
    alignas(16) float m[16]; if (mode == 2) eye_matrix(gameMatrix, pose.head, worldScale.load(), m); else memcpy(m, gameMatrix, 64);
    const float l = std::sqrt(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]); if (!(l > 1e-6f) || !std::isfinite(l)) return false;
    for (int k = 0; k < 3; ++k) { o[k] = m[12 + k]; d[k] = m[4 + k] / l; }
    return true;
}
int render_eye() { return eyeNow; }
bool lens_shift(float out[2]) {
    if (frameLens.load(std::memory_order_relaxed) != 1 || !eyeNow || !havePatch || exactRH.v[0][0] == 0) return false;
    out[0] = exactRH.v[2][0]; out[1] = exactRH.v[2][1]; return true;
}
// MARKEREYES (B10): the visible anchors of the last two HUD layer frames (world point + layer / stage NDC), deduplicated.
int marker_anchors(float (*out)[5], int maxN) {
    // MKNEWEST (2026-11-29, JJ: world markers "appear to get closer to the camera when turning the camera fast"): duplicates of one
    // marker from the last two UI frames kept the FIRST found in ring order - often the older frame, whose stage position lags a fast
    // turn by a frame; left and right eye frames (alternate engine frames) then got different errors = a sideways eye difference = false
    // depth. The NEWEST anchor of each marker is kept. `aa fx mknewest on|off` (default on) = the old rule for A/B.
    const unsigned f = uiLayerCalls.load(); int n = 0; unsigned fr[256]{};
    const bool newest = mkNewest.load(std::memory_order_relaxed);
    AcquireSRWLockShared(&anchorLock);
    for (int i = 0; i < 256; ++i) { const Anchor& a = anchors[i];
        if (!a.on || a.which != 0 || f - a.frame > 2) continue;
        int dup = -1; for (int j = 0; j < n; ++j) { const float dx = out[j][0] - a.w[0], dy = out[j][1] - a.w[1], dz = out[j][2] - a.w[2]; if (dx * dx + dy * dy + dz * dz < .04f) { dup = j; break; } }
        if (dup >= 0) { if (newest && int(a.frame - fr[dup]) > 0) { out[dup][0] = a.w[0]; out[dup][1] = a.w[1]; out[dup][2] = a.w[2]; out[dup][3] = a.ndc[0]; out[dup][4] = a.ndc[1]; fr[dup] = a.frame; } continue; }
        if (n >= maxN) continue;
        out[n][0] = a.w[0]; out[n][1] = a.w[1]; out[n][2] = a.w[2]; out[n][3] = a.ndc[0]; out[n][4] = a.ndc[1]; fr[n] = a.frame; ++n; }
    ReleaseSRWLockShared(&anchorLock);
    return n;
}
// The current eye frame's projection of a world point (render thread): eye picture NDC, plus the scale from the HUD stage's NDC
// (game fov, 16:9) to the eye picture's NDC that keeps a piece's angular size.
int marker_anchors_off(float (*out)[5], int maxN) {   // MKPIN v2 (2026-11-30): MKPIN v1 took ANY unused anchor -> the blue icon flew round
    // stretched on a card at a wrong point (JJ: "like an evil spirit ... landed on the ceiling"). Only anchors the game projected as off screen.
    const unsigned f = uiLayerCalls.load(); int n = 0;
    AcquireSRWLockShared(&anchorLock);
    for (int i = 0; i < 256 && n < maxN; ++i) { const Anchor& a = anchors[i];
        if (a.on || a.which != 0 || f - a.frame > 2 || a.frame == 0) continue;
        bool dup = false; for (int j = 0; j < n && !dup; ++j) { const float dx = out[j][0] - a.w[0], dy = out[j][1] - a.w[1], dz = out[j][2] - a.w[2]; dup = dx * dx + dy * dy + dz * dz < .04f; }
        if (dup) continue;
        out[n][0] = a.w[0]; out[n][1] = a.w[1]; out[n][2] = a.w[2]; out[n][3] = a.ndc[0]; out[n][4] = a.ndc[1]; ++n; }
    ReleaseSRWLockShared(&anchorLock);
    return n;
}
bool eye_ndc(const float w[3], float out[2], float* sx, float* sy, float* depth) {
    if (!eyeNow || !current.valid || !(sysFov > .1f && sysFov < 3.f)) return false;
    const math::M v = math::mul(current.view, current.projection); float c[4];
    for (int j = 0; j < 4; ++j) c[j] = w[0] * v.v[0][j] + w[1] * v.v[1][j] + w[2] * v.v[2][j] + v.v[3][j];
    if (c[3] <= 1e-4f) return false;
    if (depth) *depth = c[3];
    out[0] = c[0] / c[3]; out[1] = c[1] / c[3];
    const float g11 = 1.f / std::tan(sysFov * .5f), g00 = g11 / (16.f / 9.f);
    if (sx) *sx = current.projection.v[0][0] / g00; if (sy) *sy = current.projection.v[1][1] / g11;
    return true;
}
// MARKERCARD (2026-11-27, JJ: "make it so the HUD markers don't rotate with head movement"; VR_WORLD_MARKERS_GUIDE §5b shortcut +
// §5c): the piece's stage NDC p is placed on an upright card at the marker's world point W facing the head-free game camera's
// POSITION, scaled so the game camera sees the game's own layout (world units per stage NDC = depth / stage P00, P11). Per eye:
// clip = K0 + p.x Kx + p.y Ky with K0 = VP (W - a.x kx R - a.y ky U, 1), Kx = VP (kx R, 0), Ky = VP (ky U, 0); a = the anchor on the stage.
void set_marker_tilt(float t) { if (!std::isfinite(t)) return; t = std::clamp(t, 0.f, 1.f); markerTilt = t; wchar_t b[32]; swprintf_s(b, L"%.2f", t); WritePrivateProfileStringW(L"AC4VR", L"MarkerTilt", b, settingsPath); }
float marker_tilt() { return markerTilt.load(); }
bool refl_lens_map(float m[4]) { if (!eyeNow || !reflMapOk) return false; memcpy(m, reflMap, 16); return true; }
void set_marker_face_pos(bool on) { markerFacePos = on; WritePrivateProfileStringW(L"AC4VR", L"MarkerFacePos", on ? L"1" : L"0", settingsPath); }
bool marker_face_pos() { return markerFacePos.load(); }
bool marker_card(const float w[3], float ax, float ay, float k[3][4]) {
    if (!eyeNow || !current.valid || !haveGame || !(sysFov > .1f && sysFov < 3.f)) return false;
    const V3 W{w[0], w[1], w[2]}, C{gameMatrix[12], gameMatrix[13], gameMatrix[14]}, F = norm(V3{gameMatrix[4], gameMatrix[5], gameMatrix[6]}), Rg{gameMatrix[0], gameMatrix[1], gameMatrix[2]};
    const V3 d{W.x - C.x, W.y - C.y, W.z - C.z}; const float depth = d.x * F.x + d.y * F.y + d.z * F.z; if (depth < .1f) return false;
    const float g11 = 1.f / std::tan(sysFov * .5f), g00 = g11 / (16.f / 9.f), kx = depth / g00, ky = depth / g11;
    // JJ 2026-11-27: "not just upright, but doesn't rotate on its y-axis either, unless the camera rotates" -> the card faces the game
    // camera's HEADING (level), never the eye or the camera's position: only a game-camera turn turns it (§5b, not §5c).
    // MARKERTILT (2026-11-30, JJ: looking down steeply the loot icon / amount are upright cards seen edge-on = hard to read): the card
    // also leans back with the game camera's PITCH (fraction markerTilt, 1 = faces the camera); still never rolls, never follows the head.
    const float tilt = markerTilt.load(std::memory_order_relaxed);
    V3 n = norm(V3{-F.x, -F.y, -F.z * tilt}); if (std::fabs(F.x) + std::fabs(F.y) < 1e-3f) n = norm(V3{-gameMatrix[8], -gameMatrix[9], 0});
    // MARKERFACEPOS (2026-12-01 00:0x, JJ: "They are squashing" in the headset while the captures - head along the camera heading - show
    // round dots): a card facing the camera HEADING is seen from the side when the head turns to look at it. Face the game camera's
    // POSITION instead (§5c): turns when the camera swings or moves, never with the head (the head turns about the camera point); the
    // pitch part keeps MARKERTILT. `aa fx markerface pos|heading` (ini MarkerFacePos, default pos).
    if (markerFacePos.load(std::memory_order_relaxed)) { const V3 t{C.x - W.x, C.y - W.y, (C.z - W.z) * tilt}; if (std::fabs(t.x) + std::fabs(t.y) > 1e-3f) n = norm(t); }
    V3 R = norm(cross(V3{0, 0, 1}, n)); if (R.x * Rg.x + R.y * Rg.y + R.z * Rg.z < 0) R = mulv(R, -1);
    V3 U = norm(cross(n, R)); if (U.z < 0) U = mulv(U, -1);
    const math::M v = math::mul(current.view, current.projection);
    auto clip = [&](V3 p, float h, float* o) { for (int j = 0; j < 4; ++j) o[j] = p.x * v.v[0][j] + p.y * v.v[1][j] + p.z * v.v[2][j] + h * v.v[3][j]; };
    const V3 base = add(W, add(mulv(R, -ax * kx), mulv(U, -ay * ky)));
    clip(base, 1, k[0]); clip(mulv(R, kx), 0, k[1]); clip(mulv(U, ky), 0, k[2]);
    return true;
}
// GODRAYS: this eye frame's view x projection (row-vector, as the game's cb rows), its inverse and the eye position.
bool eye_view_proj(float vp[16], float inv[16], float pos[3]) {
    if (!eyeNow || !current.valid) return false;
    const math::M v = math::mul(current.view, current.projection); math::M iv{}; if (!math::inverse(v, iv)) return false;
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) { vp[i * 4 + j] = v.v[i][j]; inv[i * 4 + j] = iv.v[i][j]; }
    float e[9], g[9]; return camera_axes_impl(e, g, pos);
}
// TAGJIT: the DLSS nudge of the eye frame being rendered (picture pixels) and the picture size it refers to.
bool last_jitter(float& x, float& y, unsigned& w, unsigned& h) { x = lastJx.load(std::memory_order_relaxed); y = lastJy.load(std::memory_order_relaxed); w = lastJw; h = lastJh; return w && h; }
float world_scale() { return worldScale.load(); }
// HEADAIMROW (0.2.0, JJ 2026-12-05): panel switch for head aim; the plugin owns the state (ini HeadCam) - set through its own command.
static int haPanelOn = -1;
bool head_aim() { if (haPanelOn < 0) haPanelOn = GetPrivateProfileIntW(L"AC4VR", L"HeadCam", 1, settingsPath) != 0; return haPanelOn != 0; }
void set_head_aim(bool on) { haPanelOn = on; AcquireSRWLockShared(&haLock); const bool ok = haPlug.command && haPlug.command(on ? "headcam on" : "headcam off"); ReleaseSRWLockShared(&haLock);
    if (!ok) WritePrivateProfileStringW(L"AC4VR", L"HeadCam", on ? L"1" : L"0", settingsPath); BVR_LOG("[ac4 headcam] panel: head aim %s%s", on ? "ON" : "off", ok ? "" : " (plugin not loaded - saved for the next start)"); }
bool level_horizon() { return !keepPitch; }
void set_level_horizon(bool on) { keepPitch = !on; WritePrivateProfileStringW(L"AC4VR", L"LevelHorizon", on ? L"1" : L"0", settingsPath); }
void set_world_scale(float v) { if (!std::isfinite(v)) return; v = std::clamp(v, .5f, 2.f); worldScale = v; wchar_t t[32]; swprintf_s(t, L"%.3f", v); WritePrivateProfileStringW(L"AC4VR", L"WorldScale", t, settingsPath); }
float shadow_cover() { return 1.f; }
void set_shadow_cover(float) {}
bool rays_exact() { return false; }
bool lens_remap(int, float*) { return false; }
unsigned pairs_per_second() {
    static ULONGLONG at{}; static unsigned last{}, rate{}; const ULONGLONG now = GetTickCount64(); const unsigned c = completed.load();
    if (now - at >= 1000) { rate = at ? unsigned((c - last) * 1000ull / (now - at)) : 0; at = now; last = c; }
    return rate;
}
float lod_scale() { return 1.f; }
void set_lod_scale(float) {}
bool load_3d() { return load3d.load(); }
// LOADREC (2026-11-24, JJ's loading-screen list: Edward offset left, "fuzzy, as if DLSS isn't active", lens dirt over the sun):
// `aa ac4 loadrec on` arms ONE recording of the next load: 1.5 s into it the adapter takes a capture + a full-screen pass trace +
// status lines. One-shot (memory evidence-recorders-cost-fps).

bool loading() { return engineLoading.load(); }
bool load_capture_due() {
    if (!loadRec.load(std::memory_order_relaxed) || !engineLoading.load() || GetTickCount64() - engineLoadAt.load() < 1500) return false;
    loadRec = false; BVR_LOG("[ac4 loadrec] recording this load (1.5 s in): capture + pass trace + status"); return true;
}
void set_load_3d(bool on) { load3d = on; vr::set_load_stereo(on); WritePrivateProfileStringW(L"AC4VR", L"Load3D", on ? L"1" : L"0", settingsPath); }
bool menus_3d() { return true; }
void set_menus_3d(bool) {}
void draw_world_scale_ui() {
    float s = worldScale.load();
    if (overlay::SliderStep("World scale  (higher = the world looks smaller)", &s, .5f, 2.f, "%.2fx")) set_world_scale(s);
    bool level = !keepPitch; if (ImGui::Checkbox("Keep the horizon level", &level)) set_level_horizon(level);
}
void draw_ui() {
    bool on = wantNative; if (ImGui::Checkbox("Use native stereo", &on)) select(on);
    ImGui::TextWrapped("Rendering: %s", rendering_status());
    ImGui::Text("Completed pairs %u, holds %u, timer skips %u", completed.load(), holds.load(), timerSkips.load());
}
} // namespace bvr::aa::native
