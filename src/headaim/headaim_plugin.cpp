// AC4VR head-aim PLUGIN (reloadable while the game runs; see ac4_stereo.cpp "HEADCAM moved to a RELOADABLE plugin").
// The code below is the HEADCAM block moved verbatim from ac4_stereo.cpp (v3-v13); host state reaches it through the shims.
#include <windows.h>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdarg>
#include "game/ac4/headaim_api.h"
namespace vr { struct HeadPose { float px, py, pz, qx, qy, qz, qw; }; }
static const HaHost* H = nullptr;
static void ha_logf(const char* fmt, ...) { char b[1024]; va_list v; va_start(v, fmt); vsnprintf(b, sizeof b, fmt, v); va_end(v); if (H) H->log(b); }
#define BVR_LOG(...) ha_logf(__VA_ARGS__)
namespace bvr { namespace ac4 { namespace fx { inline bool aim_seen(unsigned ms) { return H->aim_seen(ms); } } } }
struct HaFlag { bool (*f)(); bool load() const { return f(); } };
static HaFlag menuNow{nullptr}, engineLoading{nullptr};
static inline bool stereo_active() { return H->stereo_active(); }
#define haveGame (H->have_game())
#define gameMatrix (H->game_matrix)
#define yawRef (*H->yaw_ref)
#define settingsPath (H->settings)
static SRWLOCK poseLock = SRWLOCK_INIT;
struct HaPoseShim { vr::HeadPose head; } pose;   // filled by HA_POSE before use
static inline vr::HeadPose ha_pose() { vr::HeadPose h{}; float q[4], p[3]; if (H->head(q, p)) { h.qx = q[0]; h.qy = q[1]; h.qz = q[2]; h.qw = q[3]; h.px = p[0]; h.py = p[1]; h.pz = p[2]; } return h; }
namespace {
// HEADCAM (2026-12-03, Head_Aim_Guide.pdf pattern A on the AIM camera). LIVE: HW write watch on the aim camera's yaw copy (aim camera +0xB88)
// named the writers 0x7EBF68 / 0x7EBFAF inside 0x7EB6E0 (thiscall(this = aim camera +0x7A0, ctx), ret 4; aligned-stack prologue 53 8B DC 83 EC 08):
// it starts from ctx+0x198 / +0x19C each frame, works on them and ends with the final yaw at this+0x3E8 (FINDCAM: rad, sign -1) and pitch at
// this+0x3E4. HEADDIRECT's writes between frames were overwritten here (CUT-OUT). HEADCAM hooks the function and, while the pistol reticle is
// up, adds the head's yaw (relative to the straight-ahead) to the final yaw right after the game computed it - an offset each frame, no
// integration, no stick; blended in over 0.1 s. Pitch (optional): the head's pitch replaces the camera's (sign + offset calibrated on the first
// aiming frame). The eyes take the offset back out (view 1: rotate by the applied offset; 2: by the measured heading vs the calibrated
// unturned heading; 0: none). `aa ac4 headcam on|off`, `headcam pitch on|off`, `headcam view 0|1|2`, `headcam sign <yaw> <pitch>`,
// `headcam` (status). Ini HeadCam (default off).
using AimCam_t = void(__fastcall*)(void* self, void* edx, void* ctx); AimCam_t aimCamO{};
std::atomic<int> hcAimGateMs{40}, hcViewFreshMs{40}, hcPitchRel{1};   /* v19h: rel default (JJ 2026-12-05: abs aims straight when the camera looks down, delta misses the gaze) */
// HEADCAM v7 (JJ 02:3x: release "comes back to the neutral position and then snaps back even further"; RELREC: BOTH camera systems
// (aim 2E0B9830 + normal 39C0DEE0) were turned during the fade while the game points the normal camera where the aim camera looked).
// `headcam release absorb` (default): on release no more turning; for `relwin` ms the camera's heading change since the release is taken
// out of the view (measured), then moved into the straight-ahead (yawRef) = view steady, camera ends where the head looked. `release fade`
// = v6 (blendout), `release instant` = stop + no absorb. `headcam blendin <ms>` eases the aim in (JJ: "when you first move your head, it
// kind of snaps"), default 250 (was 100).
std::atomic<int> hcRelMode{2}, hcRelWinMs{400}, hcBlendInMs{0}; float hcRelH = 0; ULONGLONG hcRelUntil2 = 0; bool hcRelOn = false, hcWasActive = false; float hcRelLastD = 0, hcLastActiveGh = 0; float hcPitch0 = 0; bool hcPitch0Set = false;   /* release mode 3 = absorb from the LAST aiming frame's heading; pitchmode delta = head pitch change since the aim began */   /* RELEASE fix: turning stopped 250 ms and the view correction 150 ms after the reticle went = the release wobble; hcPitchRel 1 = head pitch ADDED like yaw (no feedback possible) */
std::atomic<int> hcOnly{0}, hcRec{1}; std::atomic<float> hcRelCap{1.2f}; ULONGLONG hcAimStartMs = 0, hcRecUntil = 0; bool hcAimPrev = false; unsigned hcRecLines = 0;
struct HcCs { uintptr_t p; ULONGLONG lastIdle; ULONGLONG lastRec; bool carried; ULONGLONG firstSeen; ULONGLONG lastSeen; float D[4]; bool fixPending; ULONGLONG dMs; float lastOut[4]; float lastR[4]; ULONGLONG outMs; ULONGLONG inhAim; };
// v19h INHERIT (JJ 2026-12-05 01:37 'camera flicked up as I was aiming'): a NEW aim system started as a copy of another system we had
// already turned (cs 49957D20 own pitch +7.8 = our ABS output of 2E2462E0, game pitch -15.4) -> the copy's turn was never in the ring
// (no view correction = 23 deg flick) and our turn was applied on top again (yaw doubled). On a system's first aim write, if its
// orientation equals another system's output from the last 300 ms, the game's copy is put back to that system's clean base (camera
// system + its source object), once. `headcam inherit on|off` (default on).
std::atomic<bool> hcInherit{true}; std::atomic<unsigned> hcInherits{0};
// v19i LTSTART (JJ 2026-12-05: 'with our mod Edward's aiming doesn't happen during the zoom, it happens after'): the aim flag was the
// game's reticle, drawn only after the zoom. For `headcam ltstart <ms>` (default 700) after the trigger press the aim counts as started.
std::atomic<int> hcLtStartMs{0};   /* v19j: 700 made jolts (JJ 02:05) - off until redesigned */ std::atomic<unsigned> hcLtStarts{0}; std::atomic<bool> hcLtNoWalk{true}; std::atomic<unsigned> hcLtWalkSkips{0};
// HEADCAM v12 KFIX (NEXT-16 hcrec: the SAME system is written by both writers; the computing one (K) read back our copy-site turn: K own
// -157.7 = C own -111.2 + turn -46.5; after release the new cameras' sources held that turned heading = "returning a bit past" + flicker).
// Each copy-site turn stores D = turned * conj(clean) for that system; the next K write of it is multiplied by conj(D) = the game only
// ever integrates its own direction. `headcam kfix on|off` (DEFAULT on); counts in the status line.
std::atomic<bool> hcKfix{true}; std::atomic<unsigned> hcKfixes{0};
// HEADCAM v14 ORBIT (NEXT-18, JJ "My camera jumped to the other side of him"): AC4's walking camera ORBITS Edward; turning only the aim
// camera's orientation leaves its position unturned, and on release the game re-derives the orbit from that mismatch. `headcam orbit <m>`
// moves the aim camera's position about a pivot <m> metres ahead along its own (unturned) forward by the same yaw as the orientation - the
// way the stick turns it. 0 = off (DEFAULT, = v13). hcrec lines now carry the position (pivot measurable from stick turns).
std::atomic<float> hcOrbit{0.f}; std::atomic<unsigned> hcOrbits{0};
// HEADCAM v15 EXITFIX (NEXT-19 baseline, head aim at gain 0: on release the game HOLDS the aim heading ~0.4 s, then eases ~0.3 s back
// behind Edward; the exit cameras (walking / transition systems) start being written in the last aiming frames and COPY the aim heading -
// with head aim that copy carries our turn, so the whole game return runs from base + turn). `headcam walkfix 2` (DEFAULT): every copy-site
// write of a system other than the aim system, while aiming and for `walkwin` ms after release (900), is rotated by -turn (the last aim
// turn), fading to 0 over the last `walkfade` ms (300). Destination only - the source objects are never written (v13 wrote them: "camera
// jumped to the other side of him"). `walkfix 1` = v13, `walkfix off`.
std::atomic<int> hcWalkMode{0}, hcWalkFadeMs{300}; std::atomic<bool> hcExitK{true};   /* v15b: the compute-site writes of the exit systems too (NEXT-19: render went to base + turn through the K writes of 2E449A90) */ std::atomic<unsigned> hcExitFixes{0};
// HEADCAM v13 WALKFIX (NEXT-17: turning the computed (K) output = render 1:1, no read-back; but the WALKING camera's source object learns
// the turned aim heading every aiming frame, and on release the game blends to that memory = wobble + overcorrection). Every copy-site
// write of a system other than the aim system, while aiming (+ `walkwin` ms after release, default 0), whose heading is nearer the TURNED
// aim heading than the aim's base gets its heading set back to the base - in the system AND its source object [+0x68]+0x20 (same layout,
// 0x410070 copies it straight) - so the game's walking state never holds the turn. `headcam walkfix on|off` (DEFAULT on).
// Release view: measured (view = base + head while the game blends home), base = the aim system's own heading at the K turn.
std::atomic<bool> hcWalkfix{false}; std::atomic<int> hcWalkWinMs{900}; std::atomic<unsigned> hcWalkfixes{0}, hcWalkSrc{0};
uintptr_t hcAimCs = 0; float hcAimBase = 0, hcAimTurned = 0, hcAimD[4] = {0, 0, 0, 1}; ULONGLONG hcAimMs = 0;
// HEADCAM v9 (2026-12-03 NEXT-13, JJ: "return the camera back the way that the normal game returns the camera"): the AIM camera system is
// created during the aim-in, BEFORE the reticle -> v8's 'seen idle' rule called it normal (only aim turned nothing). v9 class: A = first seen
// <= `hcnew` ms (2500) before this aim's reticle (or later), N = older (the persistent walking camera). `only aim` (now DEFAULT) leaves the
// walking camera alone so the game returns from the aim camera as it always does; if no A system is written for 300 ms of aiming, all are
// turned (logged fallback). View on release `headcam viewrel instant|fade|follow` (default follow): instant = v8 (correction off at once);
// fade = correction -h fades over `relfade` ms (250); follow = correction -h * w, w = how far the rendered heading still is from the walking
// camera's own heading relative to the release frame (= the game's own swing back, measured per frame; fade if < 2 deg apart).
// HEADCAM v10 (NEXT-14 hcrec, 2026-12-03): (1) the RENDER heading moves TWICE our turn (36.7 -> 73.5, 32.4 -> 65: render = own + 2 * turn);
// (2) on release the game sets its walking camera to the rendered aim heading (own -151.4 = render -151.8) = base + 2h = JJ's overshoot, then
// recentres behind Edward ~1 s later. JJ: "Can't the head camera just return to the game camera in the same way that the game camera returns
// to its neutral view?" -> `headcam release undo` (DEFAULT): for `relundo` ms (800) after release any camera system whose own heading is
// within 6 deg of the release render heading is rotated back to the aim's BASE heading (the aim system's own, unturned) = the game inherits
// no turn and returns as it always does. `headcam gain <x>` yaw multiplier (DEFAULT 0.5 = render moves 1:1 with the head). `headcam viewaim
// measured|applied` (DEFAULT measured): the view takes out (render - base) as measured, not our applied turn; `viewrel measured` (DEFAULT):
// after release the same, capped 2.5x the last turn, until within 1 deg (or 3 s). `only first`: turn only the first aim system of the aim.
// HEADCAM v11 (2026-12-03, Head_Aim_Guide pattern A: "turn a record the game rebuilds fresh every frame, nothing reads it back"). RE:
// 0x410070 COPIES a camera system's pos / orientation / fov from its camera object [esi+0x68] every frame (unlock call 0x410108) = fresh;
// the other writer (unlock 0x410661) READS the system's own +0x20 back (0x4101B5 -> ebp-0xD0) and composes a delta = integrates = our turn
// was read back (lag, render 2x the turn, the walking camera inheriting it on release). `headcam site copy|compute|both` (DEFAULT copy)
// turns only at that writer. Defaults back to: gain 1, view correction = applied turn, release instant (nothing inherits), undo off.
std::atomic<int> hcSite{0};   /* v18 EDWARDAIM: both sites by default (JJ 2026-12-04 HEADSET "he does, and it seems to be working correctly"): Edward reads the aim camera between the copy and compute writes; kfix keeps the picture at 1x */ std::atomic<unsigned> hcSiteCalls[3]{};
std::atomic<int> hcRelUndoMs{800}, hcViewAimM{0}; std::atomic<float> hcGain{1.f}, hcBaseHead{0.f}; std::atomic<bool> hcBaseOk{false}; uintptr_t hcBaseCs = 0; float hcRelRender = 0, hcBaseRel = 0; ULONGLONG hcRelMs = 0; std::atomic<unsigned> hcUndos{0};
std::atomic<int> hcNewMs{2500}, hcViewRel{3}, hcRelFadeMs{250}; std::atomic<float> hcNormHead{0.f}; std::atomic<ULONGLONG> hcNormMs{0}; std::atomic<ULONGLONG> hcLastAMs{0}; std::atomic<unsigned> hcFallbacks{0}; float hcCarry = 0; ULONGLONG hcCarryUntil = 0; std::atomic<bool> hcCarryView{false}; HcCs hcCs[8]{};
std::atomic<bool> headCam{false}, hcPitch{true} /* v17b: pitch on by default (JJ 2026-12-04 "much better now") */, hcHooked{false}; std::atomic<int> hcView{1}, hcMode{3};   /* HEADCAM v2 (mode 2): JJ 01:0x view 0 = 'neither does the target' move = the final values are not what the camera is built from; mode 2 offsets the INPUT ctx+0x198/+0x19C for the call and takes it back out after */ std::atomic<float> hcSignY{-1.f}, hcSignP{-1.f};
std::atomic<unsigned> hcCalls{}, hcApplied{}, hcCal{}; std::atomic<float> hcPreY{0.f}, hcDy{0.f}, hcCy{0.f}, hcCp{0.f}; std::atomic<bool> hcCalOk{false};
std::atomic<unsigned long long> hcLastMs{0}; ULONGLONG hcBlendMs = 0; std::atomic<float> hcViewDeg{0.f};
bool hc_read2(const float* a, float* y, float* p) { __try { *y = a[1]; *p = a[0]; return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }   // a = this+0x3E4: [0] pitch, [1] yaw
bool hc_write(float* a, float v) { __try { *a = v; return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
bool hc_add(float* a, float v) { __try { *a = *a + v; return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
void __fastcall aimcam_h(void* self, void* edx, void* ctx) {
    if (hcMode.load(std::memory_order_relaxed) == 3) { aimCamO(self, edx, ctx); ++hcCalls; return; }
    if (hcMode.load(std::memory_order_relaxed) == 2) {
        float dy = 0.f, dp = 0.f; bool on = false; float* in = ctx ? reinterpret_cast<float*>(static_cast<char*>(ctx) + 0x198) : nullptr;   // [0] yaw, [1] pitch
        if (headCam.load(std::memory_order_relaxed) && in && bvr::ac4::fx::aim_seen(250) && stereo_active() && haveGame && !menuNow.load() && !engineLoading.load()) {
            float y0 = 0, p0 = 0; if (hc_read2(in, &p0, &y0)) {   // hc_read2 reads [1] into the first out: here y0 = in[0]? see swap below
                const float yaw0 = in[0], pit0 = in[1];
                vr::HeadPose h = ha_pose();
                const float hy = std::atan2(2 * (h.qx * h.qz + h.qw * h.qy), 1 - 2 * (h.qx * h.qx + h.qy * h.qy));
                const float hp = std::asin(std::clamp(2 * (h.qx * h.qw - h.qy * h.qz), -1.f, 1.f));
                const float gh = std::atan2(gameMatrix[5], gameMatrix[4]), gp = std::asin(std::clamp(gameMatrix[6], -1.f, 1.f));
                const float sy = hcSignY.load(), sp = hcSignP.load(); const ULONGLONG now = GetTickCount64();
                if (!hcCalOk.load()) { hcCy = yaw0 - sy * gh; hcCp = pit0 - sp * gp; hcCalOk = true; ++hcCal; hcBlendMs = now;
                    if (hcCal.load() <= 3) BVR_LOG("[ac4 headcam] v2 calibrated on the input: yaw %.4f at heading %.2f deg, pitch %.4f at pitch %.2f deg", yaw0, gh * 57.2958f, pit0, gp * 57.2958f); }
                const float blend = std::clamp(float(now - hcBlendMs) / 100.f, 0.f, 1.f);
                dy = sy * hy * blend; if (hcPitch.load()) dp = (hcCp.load() + sp * hp - pit0) * blend;
                on = hc_add(in, dy) && (dp == 0.f || hc_add(in + 1, dp));
                hcPreY = yaw0; hcDy = hy * blend; hcLastMs = now; ++hcApplied;
            }
        } else hcCalOk = false;
        aimCamO(self, edx, ctx); ++hcCalls;
        if (on) { hc_add(in, -dy); if (dp != 0.f) hc_add(in + 1, -dp); }   // the game's own aim state never keeps our offset
        return;
    }
    aimCamO(self, edx, ctx); ++hcCalls;
    if (!headCam.load(std::memory_order_relaxed) || !self) { hcCalOk = false; return; }
    const bool aiming = bvr::ac4::fx::aim_seen(250) && stereo_active() && haveGame && !menuNow.load() && !engineLoading.load();
    float* base = reinterpret_cast<float*>(static_cast<char*>(self) + 0x3E4); float py = 0, pp = 0;
    if (!aiming || !hc_read2(base, &py, &pp)) { hcCalOk = false; return; }
    vr::HeadPose h = ha_pose();
    const float hy = std::atan2(2 * (h.qx * h.qz + h.qw * h.qy), 1 - 2 * (h.qx * h.qx + h.qy * h.qy));
    const float hp = std::asin(std::clamp(2 * (h.qx * h.qw - h.qy * h.qz), -1.f, 1.f));
    const float gh = std::atan2(gameMatrix[5], gameMatrix[4]), gp = std::asin(std::clamp(gameMatrix[6], -1.f, 1.f));
    const float sy = hcSignY.load(), sp = hcSignP.load(); const ULONGLONG now = GetTickCount64();
    if (!hcCalOk.load()) { hcCy = py - sy * gh; hcCp = pp - sp * gp; hcCalOk = true; ++hcCal; hcBlendMs = now;
        if (hcCal.load() <= 3) BVR_LOG("[ac4 headcam] calibrated: yaw value %.4f at heading %.2f deg, pitch value %.4f at pitch %.2f deg", py, gh * 57.2958f, pp, gp * 57.2958f); }
    const float blend = std::clamp(float(now - hcBlendMs) / 100.f, 0.f, 1.f);
    const float dy = hy * blend;
    hc_write(base + 1, py + sy * dy); hcPreY = py; hcDy = dy;
    if (hcPitch.load()) { const float want = hcCp.load() + sp * hp; hc_write(base, pp + (want - pp) * blend); }
    ++hcApplied; hcLastMs = now;
}
float hc_wrap(float a) { while (a > 3.14159265f) a -= 6.2831853f; while (a < -3.14159265f) a += 6.2831853f; return a; }
std::atomic<bool> hcRelTrig{true}, hcViewRing{true}; std::atomic<int> hcTrigOn{40}, hcTrigOff{20}; bool hcTrigHeld = false, hcExitLatch = false;
std::atomic<unsigned> hcTrigRels{0}, hcRingHits{0}, hcRingMiss{0};
float hcAimYaw = 0.f; float hcAimRot[4] = {0, 0, 0, 1}; std::atomic<int> hcRelPitch{1}; std::atomic<unsigned> hcRelPitchUndos{0}; float hcAimPitchDeg = 0.f;   /* v17 RELPITCH (JJ 2026-12-04: release after looking up snapped to level / dipped below): undo the FULL turn (yaw + pitch) at the pad read */
DWORD hcGameTid = 0; std::atomic<bool> hcPadLatch{false}; std::atomic<unsigned> hcPadUnturns{0};
std::atomic<unsigned long long> hcRing[16]; std::atomic<unsigned> hcRingN{0};
// v17b VIEWPITCH (JJ 2026-12-04: still 'snapping down' on release; LevelHorizon 0 = the eyes keep the game camera's tilt): each ring slot also
// keeps the whole applied rotation R (yaw + pitch); the eyes take R back out of the camera rows, not only the yaw. `headcam viewpitch on|off`.
float hcLastFp = 0, hcLastGp = 0, hcLastDp = 0; std::atomic<unsigned> hcUnturnHits{0}, hcUnturnMiss{0}, hcRingStale{0}; std::atomic<float> hcUnturnTol{.0349f}; /* v19b: 2 deg default (JJ 02:4x 'almost perfect' at 2; 0.23 missed 13 %) */ std::atomic<int> hcUnturnFreshMs{150}; std::atomic<unsigned> hcUnturnStale{0}; std::atomic<float> hcRingQ[16][4]; std::atomic<int> hcViewPitch{1}; std::atomic<unsigned> hcViewPitchN{0};
static inline void qrot_conj(const float R[4], const float v[3], float o[3]) {   // o = conj(R) v conj(R)^-1, R = xyzw
    const float x = -R[0], y = -R[1], z = -R[2], w = R[3]; const float tx = 2 * (y * v[2] - z * v[1]), ty = 2 * (z * v[0] - x * v[2]), tz = 2 * (x * v[1] - y * v[0]);
    o[0] = v[0] + w * tx + (y * tz - z * ty); o[1] = v[1] + w * ty + (z * tx - x * tz); o[2] = v[2] + w * tz + (x * ty - y * tx); }
// v19g (JJ 2026-12-05 'flickering during normal gameplay after having aimed'; log 01:24:24): (A) right after the pad un-turn the
// un-turned aim camera's heading equalled the OTHER turned system's ring entry (site both) -> the eyes were 'corrected' by 11.4 deg for
// 2 frames. RINGAIM: once the aim camera is un-turned, only ring entries of that camera count. (B) 0.44 s after release ONE eye frame
// rendered the walking system's untouched heading (+11.6 deg) - SPIKE: for `headcam spike <ms>` after release a one/two-frame jump of
// the eyes' forward (> spikedeg, head still) shows the previous frame's rotation; logged every time.
std::atomic<uintptr_t> hcRingCs[16]; std::atomic<bool> hcRingAim{true}; std::atomic<uintptr_t> hcUnturnCs{0}; std::atomic<ULONGLONG> hcUnturnMs{0}; std::atomic<unsigned> hcRingAimSkips{0};
std::atomic<int> hcSpikeMs{1500}, hcSpikeMax{2}; std::atomic<float> hcSpikeDeg{4.f}; std::atomic<unsigned> hcSpikeHolds{0};
static inline unsigned long long ring_pack(float a, float b) { unsigned long long v; uint32_t x, y; memcpy(&x, &a, 4); memcpy(&y, &b, 4); v = (unsigned long long)x | ((unsigned long long)y << 32); return v; }
static inline void ring_unpack(unsigned long long v, float* a, float* b) { uint32_t x = uint32_t(v), y = uint32_t(v >> 32); memcpy(a, &x, 4); memcpy(b, &y, 4); }
float hcOut[16]; ULONGLONG hcVrT0 = 0; float hcVrB0 = 0, hcVrH0 = 0, hcVrR0 = 0, hcVrN0 = 0; bool hcVrOn = false, hcVrFollow = false;
const float* headcam_view_impl(const float* g) {   // render thread: take the head offset back out of the camera the eyes are built from
    const int mode = hcView.load(std::memory_order_relaxed);
    if (hcViewRing.load() && headCam.load(std::memory_order_relaxed) && mode == 1) {   // v16 VIEWRING
        if (GetTickCount64() - hcAimMs > ULONGLONG(hcUnturnFreshMs.load()) + 100) { hcViewDeg = 0.f; hcWasActive = false; ++hcRingStale; return g; }   /* v19f (JJ 03:37:23: 49 deg view jump, not aiming, 1.5 s): ring history matched by chance -> only near a live aim */
        const float gh = std::atan2(g[5], g[4]); float best = 1e9f, yaw = 0.f; int bj = -1; const unsigned n = hcRingN.load();
        const uintptr_t onlyCs = (hcRingAim.load() && hcUnturnMs.load() >= hcAimStartMs && hcUnturnMs.load() != 0) ? hcUnturnCs.load() : 0;
        for (unsigned j = 0; j < 16 && j < n; ++j) { if (onlyCs && hcRingCs[(n - 1 - j) & 15].load() != onlyCs) { ++hcRingAimSkips; continue; } float th, y; ring_unpack(hcRing[(n - 1 - j) & 15].load(), &th, &y); const float d = std::fabs(hc_wrap(th - gh)); if (d < best) { best = d; yaw = y; bj = int((n - 1 - j) & 15); } }
        if (hcViewPitch.load() && bj >= 0 && best < .004f) { const float R[4] = {hcRingQ[bj][0].load(), hcRingQ[bj][1].load(), hcRingQ[bj][2].load(), hcRingQ[bj][3].load()};
            if (R[3] < .99999f && R[3] > .5f) { ++hcRingHits; ++hcViewPitchN; memcpy(hcOut, g, 64); for (int row = 0; row < 3; ++row) { float o[3]; qrot_conj(R, g + row * 4, o); hcOut[row * 4] = o[0]; hcOut[row * 4 + 1] = o[1]; hcOut[row * 4 + 2] = o[2]; }
                hcViewDeg = -yaw * 57.2958f; return hcOut; } }
        if (!(best < .004f) || std::fabs(yaw) < 1e-5f) { if (best < .004f) ++hcRingHits; else ++hcRingMiss; hcViewDeg = 0.f; hcWasActive = false; return g; }
        ++hcRingHits; const float r = -yaw, c = std::cos(r), sn = std::sin(r); memcpy(hcOut, g, 64);
        for (int row = 0; row < 3; ++row) { const float x = g[row * 4], y = g[row * 4 + 1]; hcOut[row * 4] = c * x - sn * y; hcOut[row * 4 + 1] = sn * x + c * y; }
        hcViewDeg = r * 57.2958f; return hcOut; }
    {   // HEADCAM v7 release absorb
        const ULONGLONG nowV = GetTickCount64(); const bool activeNow = headCam.load() && mode && nowV - hcLastMs.load() <= ULONGLONG(hcViewFreshMs.load());
        const float gh = std::atan2(g[5], g[4]);
        if (hcWasActive && !activeNow && (hcRelMode.load() == 1 || hcRelMode.load() == 3) && headCam.load()) {   // the release frame: the game's heading without our last turn
            hcRelH = (hcRelMode.load() == 3 ? hcLastActiveGh : gh) - hcRelLastD; hcRelOn = true; hcRelUntil2 = nowV + ULONGLONG(hcRelWinMs.load()); }
        if (hcCarryView.exchange(false)) { yawRef = yawRef + hcCarry; while (yawRef > 3.14159265f) yawRef -= 6.2831853f; while (yawRef < -3.14159265f) yawRef += 6.2831853f; }
        if (hcWasActive && !activeNow) { hcVrT0 = nowV; hcVrH0 = hcDy.load(); hcVrR0 = gh; hcVrN0 = hcNormHead.load(); hcVrOn = hcViewRel.load() != 0 && (hcRelMode.load() == 2 || hcRelMode.load() == 0 || hcRelMode.load() == 5); hcVrB0 = hcBaseHead.load(); if (hcViewRel.load() == 3 && !hcBaseOk.load()) hcVrOn = false;
            hcVrFollow = hcViewRel.load() == 2 && nowV - hcNormMs.load() < 200 && std::fabs(hc_wrap(hcVrR0 - hcVrN0)) > .035f;
            static unsigned lr = 0; if (lr++ < 12) BVR_LOG("[ac4 headcam] v9 release view: %s | last turn %.1f, render %.1f, walking camera %.1f deg", !hcVrOn ? "instant" : hcViewRel.load() == 3 ? "measured" : hcVrFollow ? "follow" : "fade", hcVrH0 * 57.2958f, hcVrR0 * 57.2958f, hcVrN0 * 57.2958f); }
        if (activeNow) hcVrOn = false;
        if (hcVrOn && !hcRelOn && hcViewRel.load() == 3) {
            const ULONGLONG el = nowV - hcVrT0; float r = hc_wrap(hcVrB0 - gh); const float cap = 2.5f * std::fabs(hcVrH0) + .09f; r = std::clamp(r, -cap, cap);
            if (hcRec.load() && hcRecLines < 4000) { static ULONGLONG lw = 0; if (nowV - lw >= 15) { lw = nowV; ++hcRecLines; BVR_LOG("[ac4 hcrec] view measured t %llu r %.1f render %.1f base %.1f", (unsigned long long)el, r * 57.2958f, gh * 57.2958f, hcVrB0 * 57.2958f); } }
            if ((el > 100 && std::fabs(r) < .017f) || el > 3000) hcVrOn = false;
            else { const float cs = std::cos(r), sn = std::sin(r); memcpy(hcOut, g, 64);
                for (int row = 0; row < 3; ++row) { const float x = g[row * 4], y = g[row * 4 + 1]; hcOut[row * 4] = cs * x - sn * y; hcOut[row * 4 + 1] = sn * x + cs * y; }
                hcWasActive = activeNow; hcViewDeg = r * 57.2958f; return hcOut; } }
        if (hcVrOn && !hcRelOn) {
            float w; const ULONGLONG el = nowV - hcVrT0;
            if (hcVrFollow) { w = hc_wrap(gh - hcNormHead.load()) / hc_wrap(hcVrR0 - hcVrN0); w = std::clamp(w, 0.f, 1.f); if (el > 1500) w = 0.f; }
            else w = 1.f - std::clamp(float(el) / float(std::max(1, hcRelFadeMs.load())), 0.f, 1.f);
            if (hcRec.load() && hcRecLines < 4000) { static ULONGLONG lw = 0; if (nowV - lw >= 15) { lw = nowV; ++hcRecLines; BVR_LOG("[ac4 hcrec] view t %llu w %.2f render %.1f walking %.1f", (unsigned long long)el, w, gh * 57.2958f, hcNormHead.load() * 57.2958f); } }
            if (w <= .01f) hcVrOn = false;
            else { const float r = -hcVrH0 * w, cs = std::cos(r), sn = std::sin(r); memcpy(hcOut, g, 64);
                for (int row = 0; row < 3; ++row) { const float x = g[row * 4], y = g[row * 4 + 1]; hcOut[row * 4] = cs * x - sn * y; hcOut[row * 4 + 1] = sn * x + cs * y; }
                hcWasActive = activeNow; hcViewDeg = r * 57.2958f; return hcOut; } }
        hcWasActive = activeNow; if (activeNow) { hcRelLastD = hcDy.load(); hcLastActiveGh = gh; hcRelOn = false; }
        if (hcRelOn) {
            float c = gh - hcRelH; while (c > 3.14159265f) c -= 6.2831853f; while (c < -3.14159265f) c += 6.2831853f;
            { const float cap = hcRelCap.load() * std::fabs(hcRelLastD) + .035f; if (hcRelCap.load() > 0.f && std::fabs(c) > cap) c = c > 0 ? cap : -cap; }   // v8: never the player's stick turns
            if (nowV >= hcRelUntil2 || !(std::fabs(c) < 3.f)) { yawRef = yawRef + c; while (yawRef > 3.14159265f) yawRef -= 6.2831853f; while (yawRef < -3.14159265f) yawRef += 6.2831853f; hcRelOn = false;
                static unsigned lg = 0; if (lg++ < 6) BVR_LOG("[ac4 headcam] release absorbed: camera turned %.1f deg after letting go -> straight-ahead moved", c * 57.2958f); }
            else { const float r = -c, cs = std::cos(r), sn = std::sin(r); memcpy(hcOut, g, 64);
                for (int row = 0; row < 3; ++row) { const float x = g[row * 4], y = g[row * 4 + 1]; hcOut[row * 4] = cs * x - sn * y; hcOut[row * 4 + 1] = sn * x + cs * y; }
                hcViewDeg = r * 57.2958f; return hcOut; } } }
    if (!headCam.load(std::memory_order_relaxed) || !mode || GetTickCount64() - hcLastMs.load() > ULONGLONG(hcViewFreshMs.load())) { hcViewDeg = 0.f; return g; }
    float r = 0.f;
    if (mode == 1) r = (hcViewAimM.load() && hcBaseOk.load()) ? hc_wrap(hcBaseHead.load() - std::atan2(g[5], g[4])) : -hcDy.load(); else if (mode == -1) r = hcDy.load();
    else { const float gh = std::atan2(g[5], g[4]), hu = (hcPreY.load() - hcCy.load()) / hcSignY.load(); r = hc_wrap(hu - gh); }
    if (!(std::fabs(r) < 1.6f)) return g;
    const float c = std::cos(r), sn = std::sin(r); memcpy(hcOut, g, 64);
    for (int row = 0; row < 3; ++row) { const float x = g[row * 4], y = g[row * 4 + 1]; hcOut[row * 4] = c * x - sn * y; hcOut[row * 4 + 1] = sn * x + c * y; }
    hcViewDeg = r * 57.2958f; return hcOut;
}
// HEADCAM v3 (2026-12-03). LIVE HW write watch on the AIM camera SYSTEM's target (+0x20, the 0x40BD20 getter's out-target): writers
// 0x4100F6 (0x410070: copies pos +0x10 / target +0x20 / fov +0x34 from a source camera, under lock 0x2ABE550) and 0x410653 (the computing
// variant, same lock). Both release the lock right after: call 0xAC6580 at 0x410108 and 0x410661, esi = the camera system. Those two
// call sites are re-pointed at a naked thunk that hands esi to hc3_turn() before the real unlock: while the reticle is up, the target is
// turned about the camera position by the head's yaw (relative to the straight-ahead) and, with pitch on, set to the head's pitch. The
// game rebuilds the target from its sources every update, so nothing accumulates. The eyes take the applied yaw back out (headcam_view
// mode 1 reads hcDy). `aa ac4 headcam mode 3` (+ on, pitch on|off, view, sign <yaw> <pitch>).
std::atomic<unsigned> hc3Calls{}, hc3Turned{};
float hc3_wrap(float a) { while (a > 3.14159265f) a -= 6.2831853f; while (a < -3.14159265f) a += 6.2831853f; return a; }
// HEADCAM v4 (2026-12-03, LIVE: v3 rewrote +0x20 as a POINT -> JJ "world turned upside down" = +0x20 IS the camera's orientation (the computing
// writer builds it with the quaternion-product shuffle 0xB1 / 0x28). v4 rotates that QUATERNION: q' = q_pitch(world right) * q_yaw(world Z) * q.
// Layout (xyzw or wxyz) is learned on the first aiming frame: the rotation matrix of each reading is compared with the game camera's rows
// (right / forward / up, any axis order and sign); only a clear match (score > 2.9 of 3, other < 2.5) enables writing; logged once.
std::atomic<int> hcLayout{-1}; std::atomic<unsigned> hcLayoutTries{};
// HEADCAM v6 (JJ 02:1x: pitch on = "the camera starts spinning"): the pitch error used the RENDER camera's pitch, which already carried
// last frame's tilt = feedback. v6 takes the game's own forward from the UNTURNED quaternion it just wrote (local axis learned at the
// layout check: column / row + sign matching the camera's forward row). Also RELREC: every turned camera system logged (pointer, turn)
// for 2 s after the reticle goes - the release wobble (`headcam relrec`).
std::atomic<int> hcFwdIdx{-1}, hcFwdSign{1}, hcFwdRows{0}; std::atomic<int> hcRelRec{0}; ULONGLONG hcRelUntil = 0;
// HEADCAM v5 live options (JJ 2026-12-03: "you said you weren't gonna just do one fix at a time" - every likely follow-up pre-built):
// `headcam smooth <s>` time-based tremor filter on the head yaw / pitch used for the aim (Head_Aim_Guide §7, default 0.045 s, 0 = off);
// `headcam blendout <ms>` the offset fades out after the reticle goes (default 120); `headcam pitchaxis world|local` (rotate about the
// turned heading's world right, or post-multiply about the camera's own local axis `headcam localaxis 0|1|2`); `headcam view -1` = correction reversed.
std::atomic<float> hcTau{.045f}; std::atomic<int> hcBlendOutMs{120}, hcPitchLocal{0}, hcLocalAxis{0}; float hcFy = 0, hcFp = 0; ULONGLONG hcFiltMs = 0; bool hcFilt = false; ULONGLONG hcAimLastMs = 0; float hcLastBlend = 0;
void quat_mat(const float q[4], float m[9]) {   // q = (x, y, z, w): columns = rotated local axes
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    m[0] = 1 - 2 * (y * y + z * z); m[1] = 2 * (x * y - z * w); m[2] = 2 * (x * z + y * w);
    m[3] = 2 * (x * y + z * w); m[4] = 1 - 2 * (x * x + z * z); m[5] = 2 * (y * z - x * w);
    m[6] = 2 * (x * z - y * w); m[7] = 2 * (y * z + x * w); m[8] = 1 - 2 * (x * x + y * y);
}
void learn_fwd_axis(const float q[4]) {   // which column (or row) of R(q) is the camera's forward row of gameMatrix
    float m[9]; quat_mat(q, m); const float* f = gameMatrix + 4; const float fl = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]); if (!(fl > 1e-6f)) return;
    float best = 0; int bi = -1, bs = 1, br = 0;
    for (int rows = 0; rows < 2; ++rows) for (int c = 0; c < 3; ++c) {
        const float v0 = rows ? m[c * 3] : m[c], v1 = rows ? m[c * 3 + 1] : m[3 + c], v2 = rows ? m[c * 3 + 2] : m[6 + c];
        const float d = (v0 * f[0] + v1 * f[1] + v2 * f[2]) / fl; if (std::fabs(d) > best) { best = std::fabs(d); bi = c; bs = d < 0 ? -1 : 1; br = rows; } }
    hcFwdIdx = bi; hcFwdSign = bs; hcFwdRows = br;
    BVR_LOG("[ac4 headcam] v6 forward axis: %s %d sign %+d (match %.3f)", br ? "row" : "column", bi, bs, best);
}
bool quat_forward(const float q[4], float out[3]) {
    const int i = hcFwdIdx.load(); if (i < 0) return false; float m[9]; quat_mat(q, m); const float sg = float(hcFwdSign.load());
    if (hcFwdRows.load()) { out[0] = sg * m[i * 3]; out[1] = sg * m[i * 3 + 1]; out[2] = sg * m[i * 3 + 2]; } else { out[0] = sg * m[i]; out[1] = sg * m[3 + i]; out[2] = sg * m[6 + i]; }
    return true;
}
float layout_score(const float q[4]) {   // how well the matrix's columns (or rows) match the game camera's three axes
    float m[9]; quat_mat(q, m); float best = 0;
    for (int useRows = 0; useRows < 2; ++useRows) { float sc = 0;
        for (int r = 0; r < 3; ++r) { const float* g = gameMatrix + r * 4; const float gl = std::sqrt(g[0] * g[0] + g[1] * g[1] + g[2] * g[2]); if (!(gl > 1e-6f)) return 0; float mx = 0;
            for (int c = 0; c < 3; ++c) { const float v0 = useRows ? m[c * 3] : m[c], v1 = useRows ? m[c * 3 + 1] : m[3 + c], v2 = useRows ? m[c * 3 + 2] : m[6 + c];
                mx = std::fmax(mx, std::fabs(v0 * g[0] + v1 * g[1] + v2 * g[2]) / gl); }
            sc += mx; }
        best = std::fmax(best, sc); }
    return best;
}
void qmul(const float a[4], const float b[4], float o[4]) {   // xyzw
    o[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    o[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    o[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    o[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}
// HEADCAM v8 (2026-12-03, NEXT-12: release "snapping back and then back even further than where I was looking" with instant AND fade;
// NEXT-11 RELREC: after release the game heading ends near ONE heading (~-80) whatever the head turn, while the aim heading had drifted
// 30-70 deg from it). Hypothesis: we also turn the PERSISTENT (normal) camera system while aiming; it keeps running in the background.
// `headcam only all|aim|normal`: turn every camera system (v7) / only systems NOT seen idle in the 1.5 s before this aim began (the aim
// camera, created per aim) / only those persistent ones. `headcam rec`: per camera system every ~30 ms while aiming + 2 s after release:
// class (A aim / N normal), the UNTURNED heading + pitch from its own quaternion, our turn, head yaw, render heading. `headcam relcap <x>`
// caps `release absorb` to x * the last applied turn (default 1.2; 0 = uncapped) - absorb took the player's stick turns (114 / 172 deg).
HcCs* hc_cs(float* cs) { HcCs* freeE = nullptr; HcCs* oldest = &hcCs[0];
    for (auto& e : hcCs) { if (e.p == uintptr_t(cs)) return &e; if (!e.p && !freeE) freeE = &e; if (e.lastIdle < oldest->lastIdle) oldest = &e; }
    HcCs* e = freeE ? freeE : oldest; e->p = uintptr_t(cs); e->lastIdle = 0; e->lastRec = 0; e->carried = false; e->firstSeen = 0; e->lastSeen = 0; e->fixPending = false; e->dMs = 0; e->outMs = 0; e->inhAim = 0; return e; }
int hcCurSite = 0;   // set by the thunk for this call (game thread)
// HEADCAM v16 RELTRIG + VIEWRING (2026-12-03, fake-headset trace re/ha_sim_20261203): every release ended with the game camera at the TURNED
// aim heading (-20 -> -55 -> -90 ... one head turn per aim, whatever we turned) after a swing the other way: the exit / walking cameras take
// the aim camera's heading as the trigger is let go, while the reticle (our aim flag) is still up - so they copied our turn.
// RELTRIG (`headcam reltrig on|off`, default on): the game's own left-trigger read (host pad_lt) going up -> aim over for the head turn at
// once (latched until the reticle goes or the trigger is pressed again). The game then hands over the UNTURNED aim heading.
// VIEWRING (`headcam viewring on|off`, default on): every compute-site turn is stored (turned heading, turn); the eyes take out exactly the
// turn of the frame they draw (matched by heading), and nothing for an unturned frame - so on release the picture goes from
// render(turned) - head to render(unturned) + head with the SAME seen heading, no fades, no measuring, no latency mismatch.
std::atomic<ULONGLONG> hcFireMs{0}; std::atomic<int> hcFireFrames{2}, hcFireResumeMs{500}, hcFireMode{0}, hcFireGapMs{14}, hcFireWaitMs{150};   /* v16f firemode 0 = 2 aim-camera writes after the shot (DEFAULT, clean in every sim fire trial), 1 = reticle gone (late when the reticle lingers: one 50 deg swing in 6) */ std::atomic<unsigned> hcFireLatches{0}, hcFireResumes{0}; unsigned hcFireWrites = 0; bool hcFireLatched = false;
// v19d (JJ 2026-12-04 02:58: 'a weird camera snap after returning from aiming'): the aim ended by a MENU (A presses, menu 1), not the
// trigger -> no un-turn -> after the menu the walking camera took the 53.8 deg turned heading (-29 -> -87 -> -41). Any aim end un-turns now.
std::atomic<unsigned> hcOtherUnturns{0};
bool unturn_aim_camera(bool fromPad) {
    if (!hcAimCs || (std::fabs(hcAimYaw) < 1e-4f && (!hcRelPitch.load() || hcAimRot[3] > .99999f)) || hcLayout.load() < 0 || (fromPad && GetTickCount64() - hcAimMs > 200)) return false;
    // The pad is read on the game's INPUT thread (not the camera thread): take the camera writers' own lock (0x2ABE550 holds the
    // CRITICAL_SECTION* used by 0x410070 / the compute writer) and un-turn only if the aim camera still holds our turned heading.
    if (fromPad) hcPadLatch = true;
    CRITICAL_SECTION* camLock = nullptr; __try { camLock = *reinterpret_cast<CRITICAL_SECTION**>(0x2ABE550); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (!camLock) return false;
    EnterCriticalSection(camLock);
    __try { float* t = reinterpret_cast<float*>(hcAimCs) + 8; float q[4]; if (hcLayout.load() == 0) { q[0] = t[0]; q[1] = t[1]; q[2] = t[2]; q[3] = t[3]; } else { q[0] = t[1]; q[1] = t[2]; q[2] = t[3]; q[3] = t[0]; }
        const float n = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]; float fw[3];
        if (!(n > .96f && n < 1.04f) || !quat_forward(q, fw) || std::fabs(hc_wrap(std::atan2(fw[1], fw[0]) - hcAimTurned)) > .017f) {
            static unsigned lm = 0; if (lm++ < 8) BVR_LOG("[ac4 headcam] v16b pad un-turn skipped: aim camera no longer holds our turned heading"); LeaveCriticalSection(camLock); return false; }
        const float d = -hcAimYaw; float o[4]; if (hcRelPitch.load()) { const float rc[4] = {-hcAimRot[0], -hcAimRot[1], -hcAimRot[2], hcAimRot[3]}; qmul(rc, q, o); ++hcRelPitchUndos; } else { const float qy[4] = {0, 0, std::sin(d * .5f), std::cos(d * .5f)}; qmul(qy, q, o); }
        if (hcLayout.load() == 0) { t[0] = o[0]; t[1] = o[1]; t[2] = o[2]; t[3] = o[3]; } else { t[1] = o[0]; t[2] = o[1]; t[3] = o[2]; t[0] = o[3]; }
        hcUnturnCs = hcAimCs; hcUnturnMs = GetTickCount64(); if (fromPad) ++hcPadUnturns; else ++hcOtherUnturns; if (hcRec.load()) BVR_LOG("[ac4 hcrec] ---- %s: aim camera %p un-turned by %.1f deg (pitch part %.1f deg, %s)", fromPad ? "v16b trigger let go at the pad read" : "v19d aim ended another way (menu / load / reticle)", (void*)hcAimCs, d * 57.2958f, hcAimPitchDeg, hcRelPitch.load() ? "v17 full turn" : "yaw only"); hcAimYaw = 0.f; hcAimRot[0] = hcAimRot[1] = hcAimRot[2] = 0.f; hcAimRot[3] = 1.f; }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    LeaveCriticalSection(camLock); return true; }
void ha_on_pad(int v) {   // v16b: the game's pad read - the trigger let go is acted on HERE, before the game's update samples the aim camera
    const int lt = v & 255, rt = (v >> 8) & 255;
    {   // v16e FIRE: the shot ends the aim ~50-90 ms later (exit cameras sample the aim heading) - stop the turn 2 camera frames after the press
        static bool rh = false; const bool rwas = rh; if (rt >= hcTrigOn.load()) rh = true; else if (rt <= hcTrigOff.load()) rh = false;
        if (rh && !rwas && hcRelTrig.load() && hcAimCs && GetTickCount64() - hcAimMs < 200) { hcFireMs = GetTickCount64(); if (hcRec.load()) BVR_LOG("[ac4 hcrec] ---- v16e fire pressed while aiming (rt %d)", rt); } }
    if (!hcRelTrig.load()) return;
    static bool held = false; const bool was = held; if (lt >= hcTrigOn.load()) held = true; else if (lt <= hcTrigOff.load()) held = false;
    static unsigned lt0 = 0; if (lt0++ == 0) BVR_LOG("[ac4 headcam] v16b pad callback live: pad thread %lu, camera-writer thread %lu", GetCurrentThreadId(), hcGameTid);
    if (!(was && !held)) return;
    unturn_aim_camera(true); }
bool rel_trig_update(bool aimRaw, float* cs) {   // game thread: true = the head turn's aim is over (trigger let go)
    if (!hcRelTrig.load() || !H->pad_lt) { hcExitLatch = false; return false; }
    unsigned age = 0; const int lt = H->pad_lt(&age); if (lt < 0 || age > 400) { hcExitLatch = false; return false; }
    const bool was = hcTrigHeld; if (lt >= hcTrigOn.load()) hcTrigHeld = true; else if (lt <= hcTrigOff.load()) hcTrigHeld = false;
    if (!aimRaw) { hcExitLatch = false; hcPadLatch = false; hcFireMs = 0; hcFireLatched = false; return false; }
    if (const ULONGLONG fm = hcFireMs.load()) {
        const ULONGLONG nowF = GetTickCount64();
        bool go = false;
        if (hcFireMode.load() == 1) { if (!hcFireLatched) { if (nowF - fm > ULONGLONG(hcFireWaitMs.load())) { hcFireMs = 0; if (hcRec.load()) BVR_LOG("[ac4 hcrec] ---- v16f reticle still up %d ms after the shot -> head turn kept", hcFireWaitMs.load()); return hcExitLatch; }
            go = !H->aim_seen(unsigned(hcFireGapMs.load())); } }
        else { if (hcCurSite == 2 && uintptr_t(cs) == hcAimCs) ++hcFireWrites; go = hcFireWrites >= unsigned(std::max(1, hcFireFrames.load())); }
        if (!hcFireLatched) { if (go) { hcFireLatched = true; hcExitLatch = true; ++hcFireLatches; if (hcRec.load()) BVR_LOG("[ac4 hcrec] ---- v16e head turn off %llu ms after the shot (exit cameras take the unturned heading)", (unsigned long long)(nowF - fm)); } }
        else if (nowF - fm > ULONGLONG(hcFireResumeMs.load())) { hcFireLatched = false; hcExitLatch = false; hcFireMs = 0; hcFireWrites = 0; hcCalOk = false; ++hcFireResumes; if (hcRec.load()) BVR_LOG("[ac4 hcrec] ---- v16e still aiming after the shot -> head turn back on"); } }
    else hcFireWrites = 0;
    if (hcPadLatch.exchange(false) && !hcExitLatch) { hcExitLatch = true; ++hcTrigRels; hcTrigHeld = false; return true; }
    if (hcTrigHeld && !was) hcExitLatch = false;   // pressed again: a new aim
    if (!hcTrigHeld && was && !hcExitLatch) { hcExitLatch = true; ++hcTrigRels; if (hcRec.load()) BVR_LOG("[ac4 hcrec] ---- v16 trigger released (lt %d) -> head turn off now", lt); }
    return hcExitLatch; }
void __stdcall hc3_turn(float* cs) {
    ++hc3Calls;
    if (hcMode.load(std::memory_order_relaxed) != 3 || !headCam.load(std::memory_order_relaxed) || !cs) return;
    hcGameTid = GetCurrentThreadId();
    bool aimRaw = bvr::ac4::fx::aim_seen(unsigned(hcAimGateMs.load())); bool ltOnly = false;
    if (!aimRaw && hcLtStartMs.load() > 0 && H->pad_lt) {   // v19i LTSTART: the game shows its reticle only after the zoom -> start at the press
        unsigned age = 0; const int lt = H->pad_lt(&age); static bool ltH = false; static ULONGLONG ltEdge = 0; const ULONGLONG nL = GetTickCount64();
        if (lt >= 0 && age <= 400) { const bool w = ltH; if (lt >= hcTrigOn.load()) ltH = true; else if (lt <= hcTrigOff.load()) ltH = false; if (ltH && !w) ltEdge = nL; }
        if (ltH && ltEdge && nL - ltEdge < ULONGLONG(hcLtStartMs.load())) { aimRaw = true; ltOnly = true; ++hcLtStarts; } }
    const bool aimNow = aimRaw && !rel_trig_update(aimRaw, cs);
    if (!aimRaw) rel_trig_update(false, cs);   // keep the trigger edges and clear the latches between aims
    const bool okWorld = stereo_active() && haveGame && !menuNow.load() && !engineLoading.load();
    const ULONGLONG nowA = GetTickCount64(); if (aimNow && okWorld) hcAimLastMs = nowA;
    HcCs* ce = hc_cs(cs); const bool aimingW = aimNow && okWorld;
    if (hcCurSite == 2 && ce->fixPending && hcKfix.load() && hcLayout.load() >= 0 && nowA - ce->dMs < 500) {
        ce->fixPending = false; __try { float* t = cs + 8; float q[4]; if (hcLayout.load() == 0) { q[0] = t[0]; q[1] = t[1]; q[2] = t[2]; q[3] = t[3]; } else { q[0] = t[1]; q[1] = t[2]; q[2] = t[3]; q[3] = t[0]; }
            const float Dc[4] = {-ce->D[0], -ce->D[1], -ce->D[2], ce->D[3]}; float o[4]; qmul(Dc, q, o);
            if (hcLayout.load() == 0) { t[0] = o[0]; t[1] = o[1]; t[2] = o[2]; t[3] = o[3]; } else { t[1] = o[0]; t[2] = o[1]; t[3] = o[2]; t[0] = o[3]; }
            ++hcKfixes; } __except (EXCEPTION_EXECUTE_HANDLER) {} }
    if ((hcCurSite == 1 || (hcCurSite == 2 && hcExitK.load())) && hcWalkMode.load() == 2 && hcAimCs && uintptr_t(cs) != hcAimCs && hcLayout.load() >= 0
        && (aimingW || nowA - hcRelMs < ULONGLONG(hcWalkWinMs.load()))) {
        const float turn = hc_wrap(hcAimTurned - hcAimBase);
        float w = 1.f; if (!aimingW) { const float left = float(hcWalkWinMs.load()) - float(nowA - hcRelMs); w = std::clamp(left / float(std::max(1, hcWalkFadeMs.load())), 0.f, 1.f); }
        if (std::fabs(turn) > .009f && w > 0.f) { __try { float* t = cs + 8; float q[4]; if (hcLayout.load() == 0) { q[0] = t[0]; q[1] = t[1]; q[2] = t[2]; q[3] = t[3]; } else { q[0] = t[1]; q[1] = t[2]; q[2] = t[3]; q[3] = t[0]; }
            const float d = -turn * w; const float qy[4] = {0, 0, std::sin(d * .5f), std::cos(d * .5f)}; float o[4]; qmul(qy, q, o);
            if (hcLayout.load() == 0) { t[0] = o[0]; t[1] = o[1]; t[2] = o[2]; t[3] = o[3]; } else { t[1] = o[0]; t[2] = o[1]; t[3] = o[2]; t[0] = o[3]; }
            ++hcExitFixes; static unsigned le = 0; if (le++ < 10) BVR_LOG("[ac4 headcam] v15 exitfix: system %p rotated by %.1f deg (turn %.1f, weight %.2f, %s)", (void*)cs, d * 57.2958f, turn * 57.2958f, w, aimingW ? "aiming" : "after release"); }
            __except (EXCEPTION_EXECUTE_HANDLER) {} } }
    if (hcCurSite == 1 && hcWalkMode.load() == 1 && hcAimCs && uintptr_t(cs) != hcAimCs && hcLayout.load() >= 0 && nowA - hcAimMs < 300
        && (aimingW || nowA - hcRelMs < ULONGLONG(hcWalkWinMs.load())) && std::fabs(hc_wrap(hcAimTurned - hcAimBase)) > .035f) {
        __try { float* t = cs + 8; float q[4]; if (hcLayout.load() == 0) { q[0] = t[0]; q[1] = t[1]; q[2] = t[2]; q[3] = t[3]; } else { q[0] = t[1]; q[1] = t[2]; q[2] = t[3]; q[3] = t[0]; }
            float fw[3]; if (quat_forward(q, fw)) { const float own = std::atan2(fw[1], fw[0]);
                if (std::fabs(hc_wrap(own - hcAimTurned)) < std::fabs(hc_wrap(own - hcAimBase))) {
                    const float d = hc_wrap(hcAimBase - own); const float qy[4] = {0, 0, std::sin(d * .5f), std::cos(d * .5f)}; float o[4]; qmul(qy, q, o);
                    if (hcLayout.load() == 0) { t[0] = o[0]; t[1] = o[1]; t[2] = o[2]; t[3] = o[3]; } else { t[1] = o[0]; t[2] = o[1]; t[3] = o[2]; t[0] = o[3]; }
                    ++hcWalkfixes;
                    float* src = *reinterpret_cast<float**>(reinterpret_cast<char*>(cs) + 0x68);
                    if (src && src != cs) { float* ts = src + 8; const float n = ts[0] * ts[0] + ts[1] * ts[1] + ts[2] * ts[2] + ts[3] * ts[3];
                        if (n > .96f && n < 1.04f) { ts[0] = t[0]; ts[1] = t[1]; ts[2] = t[2]; ts[3] = t[3]; ++hcWalkSrc; } }
                    static unsigned lw = 0; if (lw++ < 12) BVR_LOG("[ac4 headcam] v13 walkfix: system %p (source %p) heading %.1f -> base %.1f (aim turned %.1f)", (void*)cs, (void*)src, own * 57.2958f, hcAimBase * 57.2958f, hcAimTurned * 57.2958f); } } }
        __except (EXCEPTION_EXECUTE_HANDLER) {} }
    if (aimingW && !hcAimPrev) { hcAimStartMs = nowA; hcBaseCs = 0; hcBaseOk = false; for (auto& e : hcCs) e.carried = false; if (hcRec.load()) BVR_LOG("[ac4 hcrec] ---- aim START"); }
    if (!aimingW && hcAimPrev && !hcPadLatch.load()) unturn_aim_camera(false);   // v19d: the pad did not end it (menu / load / reticle)
    if (!aimingW && hcAimPrev) { hcRecUntil = nowA + 2000; hcRelMs = nowA; hcRelRender = std::atan2(gameMatrix[5], gameMatrix[4]); hcBaseRel = hcBaseHead.load();
        if (hcRelMode.load() == 5) BVR_LOG("[ac4 headcam] v10 release: render %.1f, aim base %.1f (%s) -> undo window %d ms", hcRelRender * 57.2958f, hcBaseRel * 57.2958f, hcBaseOk.load() ? "ok" : "NO BASE", hcRelUndoMs.load()); if (hcRelMode.load() == 4) { hcCarry = hcDy.load(); hcCarryUntil = nowA + 300; hcCarryView = true; } if (hcRec.load()) BVR_LOG("[ac4 hcrec] ---- aim RELEASE (last turn %.1f deg)", hcDy.load() * 57.2958f); }
    hcAimPrev = aimingW;
    if (!aimingW) ce->lastIdle = nowA;
    if (!ce->firstSeen || nowA - ce->lastSeen > 1000) ce->firstSeen = nowA;   // new object (or a reused address after a gap)
    ce->lastSeen = nowA;
    const bool isNormal = ce->firstSeen + ULONGLONG(hcNewMs.load()) < hcAimStartMs;   // v9: older than this aim = the walking camera
    if (hcLayout.load() >= 0 && hcFwdIdx.load() < 0) { hcFwdIdx = 1; hcFwdSign = 1; hcFwdRows = 0; BVR_LOG("[ac4 headcam] v9 forward axis default: column 1 +1 (all launches so far)"); }
    if (isNormal && hcLayout.load() >= 0) { __try { const float* t0 = cs + 8; float q0[4]; if (hcLayout.load() == 0) { q0[0] = t0[0]; q0[1] = t0[1]; q0[2] = t0[2]; q0[3] = t0[3]; } else { q0[0] = t0[1]; q0[1] = t0[2]; q0[2] = t0[3]; q0[3] = t0[0]; }
        float fw[3]; if (quat_forward(q0, fw)) { hcNormHead = std::atan2(fw[1], fw[0]); hcNormMs = nowA; } } __except (EXCEPTION_EXECUTE_HANDLER) {} }
    if (aimingW && !isNormal) hcLastAMs = nowA;   // seen idle shortly before this aim began (or now)
    if (hcRec.load() && hcLayout.load() >= 0 && (aimingW || nowA < hcRecUntil) && nowA - ce->lastRec >= 30 && hcRecLines < 4000) {
        __try { const float* t0 = cs + 8; float q0[4]; if (hcLayout.load() == 0) { q0[0] = t0[0]; q0[1] = t0[1]; q0[2] = t0[2]; q0[3] = t0[3]; } else { q0[0] = t0[1]; q0[1] = t0[2]; q0[2] = t0[3]; q0[3] = t0[0]; }
            float fw[3]; if (quat_forward(q0, fw)) { ce->lastRec = nowA; ++hcRecLines;
                vr::HeadPose h = ha_pose();
                const float hy = std::atan2(2 * (h.qx * h.qz + h.qw * h.qy), 1 - 2 * (h.qx * h.qx + h.qy * h.qy));
                BVR_LOG("[ac4 hcrec] t %llu site %c src %p cs %p %c %s | own heading %.1f pitch %.1f | our turn %.1f | head yaw %.1f | render heading %.1f | pos %.2f %.2f %.2f | v19c head pitch %.1f game pitch %.1f applied pitch %.1f",
                    (unsigned long long)(nowA - hcAimStartMs), hcCurSite == 1 ? 'C' : 'K', hcCurSite == 1 ? *reinterpret_cast<void**>(reinterpret_cast<char*>(cs) + 0x68) : nullptr, (void*)cs, isNormal ? 'N' : 'A', aimingW ? "AIM" : "rel", std::atan2(fw[1], fw[0]) * 57.2958f,
                    std::asin(std::clamp(fw[2], -1.f, 1.f)) * 57.2958f, hcDy.load() * 57.2958f, hy * 57.2958f, std::atan2(gameMatrix[5], gameMatrix[4]) * 57.2958f, cs[4], cs[5], cs[6], hcLastFp * 57.2958f, hcLastGp * 57.2958f, hcLastDp * 57.2958f); } }
        __except (EXCEPTION_EXECUTE_HANDLER) {} }
    if (hcLayout.load() >= 0) { __try { float* t = cs + 8; float q[4]; if (hcLayout.load() == 0) { q[0] = t[0]; q[1] = t[1]; q[2] = t[2]; q[3] = t[3]; } else { q[0] = t[1]; q[1] = t[2]; q[2] = t[3]; q[3] = t[0]; }
        float fw[3]; if (quat_forward(q, fw)) { const float own = std::atan2(fw[1], fw[0]);
            if (aimingW && !isNormal) { if (!hcBaseCs) hcBaseCs = uintptr_t(cs); if (hcBaseCs == uintptr_t(cs) && hcCurSite == 1) { hcBaseHead = own; hcBaseOk = true; } }
            if (!aimingW && hcRelMode.load() == 5 && hcBaseOk.load() && nowA - hcRelMs < ULONGLONG(hcRelUndoMs.load()) && std::fabs(hc_wrap(own - hcRelRender)) < .105f && std::fabs(hc_wrap(hcRelRender - hcBaseRel)) > .035f) {
                const float d = hc_wrap(hcBaseRel - own); const float qy[4] = {0, 0, std::sin(d * .5f), std::cos(d * .5f)}; float o[4]; qmul(qy, q, o);
                if (hcLayout.load() == 0) { t[0] = o[0]; t[1] = o[1]; t[2] = o[2]; t[3] = o[3]; } else { t[1] = o[0]; t[2] = o[1]; t[3] = o[2]; t[0] = o[3]; }
                ++hcUndos; static unsigned lu = 0; if (lu++ < 16) BVR_LOG("[ac4 headcam] v10 undo: camera system %p own %.1f -> base %.1f (t %llu ms after release)", (void*)cs, own * 57.2958f, hcBaseRel * 57.2958f, (unsigned long long)(nowA - hcRelMs)); } } }
        __except (EXCEPTION_EXECUTE_HANDLER) {} }
    const bool aFallback = hcOnly.load() == 1 && nowA - hcAimStartMs > 300 && nowA - hcLastAMs.load() > 300;   // no aim system written: turn all
    if (aFallback && aimingW) { static ULONGLONG lf = 0; if (lf != hcAimStartMs) { lf = hcAimStartMs; ++hcFallbacks; BVR_LOG("[ac4 headcam] v9 only aim: no new camera system this aim -> turning all (fallback)"); } }
    if (aimingW && ltOnly && isNormal && hcLtNoWalk.load()) { ++hcLtWalkSkips; return; }   // v19j: the zoom builds the aim camera FROM the walking camera every frame - turning it too = double turn (JJ 02:03 'jolt and correction')
    if (aimingW && hcSite.load() != 0 && hcCurSite != hcSite.load()) return;   // v11: turn only at the chosen writer
    if (aimingW && (hcOnly.load() == 3 || (hcOnly.load() == 1 && isNormal && !aFallback) || (hcOnly.load() == 2 && !isNormal) || (hcOnly.load() == 4 && uintptr_t(cs) != hcBaseCs))) return;   // v8: leave this camera system alone (3 = none: recorder control)
    if (!aimingW && hcRelMode.load() == 4 && nowA < hcCarryUntil && isNormal && !ce->carried && hcLayout.load() >= 0) {   // v8 release carry: ONE turn of the persistent camera by the last aim turn
        ce->carried = true; __try { float* t = cs + 8; float q[4]; if (hcLayout.load() == 0) { q[0] = t[0]; q[1] = t[1]; q[2] = t[2]; q[3] = t[3]; } else { q[0] = t[1]; q[1] = t[2]; q[2] = t[3]; q[3] = t[0]; }
            const float qy[4] = {0, 0, std::sin(hcCarry * .5f), std::cos(hcCarry * .5f)}; float o[4]; qmul(qy, q, o);
            if (hcLayout.load() == 0) { t[0] = o[0]; t[1] = o[1]; t[2] = o[2]; t[3] = o[3]; } else { t[1] = o[0]; t[2] = o[1]; t[3] = o[2]; t[0] = o[3]; }
            static unsigned lc = 0; if (lc++ < 8) BVR_LOG("[ac4 headcam] release carry: camera system %p turned once by %.1f deg", (void*)cs, hcCarry * 57.2958f); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
    const bool fading = hcRelMode.load() == 0 && !aimNow && okWorld && hcCalOk.load() && nowA - hcAimLastMs < ULONGLONG(hcBlendOutMs.load());
    if (!(aimNow && okWorld) && !fading) { hcCalOk = false; hcFilt = false; hcPitch0Set = false; return; }
    __try {
        float* t = cs + 8;   // +0x20: orientation quaternion
        const float n = std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2] + t[3] * t[3]); if (!(n > .98f && n < 1.02f)) return;
        if (hcLayout.load() < 0) {
            const float qa[4] = {t[0], t[1], t[2], t[3]}, qb[4] = {t[1], t[2], t[3], t[0]};
            const float sa = layout_score(qa), sb = layout_score(qb);
            const int L = sa > 2.95f && sa - sb > .15f ? 0 : sb > 2.95f && sb - sa > .15f ? 1 : (sa > 2.99f && sa >= sb) ? 0 : -1;   /* v9: 3.000 vs 2.962 at heading ~180 refused for minutes; every launch was xyzw */   /* LIVE 01:5x: xyzw 3.000 vs wxyz 2.674 was refused by the old 'other < 2.5' rule */
            if (hcLayoutTries.fetch_add(1) < 6) BVR_LOG("[ac4 headcam] v4 layout check: xyzw %.3f, wxyz %.3f -> %s | q %.4f %.4f %.4f %.4f", sa, sb, L == 0 ? "xyzw" : L == 1 ? "wxyz" : "UNCLEAR - not writing", t[0], t[1], t[2], t[3]);
            if (L < 0) return; hcLayout = L; learn_fwd_axis(L == 0 ? qa : qb); }
        vr::HeadPose h = ha_pose();
        const float hy = std::atan2(2 * (h.qx * h.qz + h.qw * h.qy), 1 - 2 * (h.qx * h.qx + h.qy * h.qy));
        const float hp = std::asin(std::clamp(2 * (h.qx * h.qw - h.qy * h.qz), -1.f, 1.f));
        const ULONGLONG now = GetTickCount64(); if (!hcCalOk.load()) { hcCalOk = true; hcBlendMs = now; ++hcCal; }
        float blend = hcBlendInMs.load() <= 0 ? 1.f : std::clamp(float(now - hcBlendMs) / float(hcBlendInMs.load()), 0.f, 1.f);   // v16: 0 = full turn on the first aim frame (DEFAULT; JJ spec 5)
        if (fading) blend = hcLastBlend * (1.f - std::clamp(float(now - hcAimLastMs) / float(std::max(1, hcBlendOutMs.load())), 0.f, 1.f)); else hcLastBlend = blend;
        {   // tremor filter in head space (time based)
            const float tau = hcTau.load(); const float dt = std::clamp((now - hcFiltMs) / 1000.f, 0.f, .25f); hcFiltMs = now;
            if (!hcFilt || tau < .001f) { hcFy = hy; hcFp = hp; hcFilt = true; } else if (dt > 0.f) { const float k = 1.f - std::exp(-dt / tau); hcFy += (hy - hcFy) * k; hcFp += (hp - hcFp) * k; } }
        const float fy = hcFy, fp = hcFp;
        const float yaw = -hcSignY.load() * fy * blend * hcGain.load();   // heading change, + = left (about +Z)
        float q[4]; if (hcLayout.load() == 0) { q[0] = t[0]; q[1] = t[1]; q[2] = t[2]; q[3] = t[3]; } else { q[0] = t[1]; q[1] = t[2]; q[2] = t[3]; q[3] = t[0]; }
        if (hcInherit.load() && !fading && ce->inhAim != hcAimStartMs) { ce->inhAim = hcAimStartMs;   // v19h INHERIT
            for (auto& e : hcCs) { if (&e == ce || !e.p || !e.outMs || now - e.outMs > 300) continue;
                const float dq = std::fabs(q[0] * e.lastOut[0] + q[1] * e.lastOut[1] + q[2] * e.lastOut[2] + q[3] * e.lastOut[3]);
                const float ang = 2.f * std::acos(std::fmin(1.f, dq)), rang = 2.f * std::acos(std::fmin(1.f, std::fabs(e.lastR[3])));
                if (ang < .0105f && rang > .0175f) { const float rc[4] = {-e.lastR[0], -e.lastR[1], -e.lastR[2], e.lastR[3]}; float qb[4]; qmul(rc, q, qb);
                    q[0] = qb[0]; q[1] = qb[1]; q[2] = qb[2]; q[3] = qb[3];
                    if (hcLayout.load() == 0) { t[0] = q[0]; t[1] = q[1]; t[2] = q[2]; t[3] = q[3]; } else { t[1] = q[0]; t[2] = q[1]; t[3] = q[2]; t[0] = q[3]; }
                    float* src = *reinterpret_cast<float**>(reinterpret_cast<char*>(cs) + 0x68); bool srcW = false;
                    if (src && src != cs) { float* ts = src + 8; const float sn = ts[0] * ts[0] + ts[1] * ts[1] + ts[2] * ts[2] + ts[3] * ts[3]; if (sn > .96f && sn < 1.04f) { ts[0] = t[0]; ts[1] = t[1]; ts[2] = t[2]; ts[3] = t[3]; srcW = true; } }
                    ++hcInherits; BVR_LOG("[ac4 headcam] v19h INHERIT: system %p started as a copy of turned system %p (%.1f deg) -> put back to its clean base%s (site %d)", (void*)cs, (void*)e.p, rang * 57.2958f, srcW ? " + source" : "", hcCurSite);
                    break; } } }
        const float qy[4] = {0, 0, std::sin(yaw * .5f), std::cos(yaw * .5f)}; float r1[4]; qmul(qy, q, r1);
        float out[4] = {r1[0], r1[1], r1[2], r1[3]};
        if (hcPitch.load()) {
            float fw[3]; if (hcFwdIdx.load() < 0) learn_fwd_axis(q);
            if (!quat_forward(q, fw)) { fw[0] = gameMatrix[4]; fw[1] = gameMatrix[5]; fw[2] = gameMatrix[6]; }   // the game's OWN forward, before our turn
            const float gh = std::atan2(fw[1], fw[0]) + yaw, gp = std::asin(std::clamp(fw[2] / std::fmax(1e-6f, std::sqrt(fw[0] * fw[0] + fw[1] * fw[1] + fw[2] * fw[2])), -1.f, 1.f));
            if (!hcPitch0Set) { hcPitch0 = fp; hcPitch0Set = true; }
            const float dp = (hcPitchRel.load() == 2 ? (fp - hcPitch0) : hcPitchRel.load() ? fp : (fp - gp)) * blend * (hcSignP.load() < 0 ? 1.f : -1.f);
            hcLastFp = fp; hcLastGp = gp; hcLastDp = dp;   /* v19c: logged by hcrec */
            const float s2 = std::sin(dp * .5f), c2 = std::cos(dp * .5f);
            if (hcPitchLocal.load()) { const int k = std::clamp(hcLocalAxis.load(), 0, 2); float ql[4] = {0, 0, 0, c2}; ql[k] = s2; qmul(r1, ql, out); }   // about the camera's own axis k
            else { const float ax[3] = {std::sin(gh), -std::cos(gh), 0.f}; const float qp[4] = {ax[0] * s2, ax[1] * s2, 0.f, c2}; qmul(qp, r1, out); } }   // world right of the turned heading
        if (hcCurSite == 2 && hcOrbit.load() > 0.f) { float f0[3]; if (quat_forward(q, f0)) { const float d = hcOrbit.load(); const float fl = std::sqrt(f0[0] * f0[0] + f0[1] * f0[1]);
            if (fl > .1f) { const float px = cs[4] + f0[0] / fl * d, py = cs[5] + f0[1] / fl * d, ox = cs[4] - px, oy = cs[5] - py, c = std::cos(yaw), sn = std::sin(yaw);
                cs[4] = px + c * ox - sn * oy; cs[5] = py + sn * ox + c * oy; ++hcOrbits; } } }   // v14: position about the pivot, same yaw
        if (hcLayout.load() == 0) { t[0] = out[0]; t[1] = out[1]; t[2] = out[2]; t[3] = out[3]; } else { t[1] = out[0]; t[2] = out[1]; t[3] = out[2]; t[0] = out[3]; }
        { const float qc[4] = {-q[0], -q[1], -q[2], q[3]}; float R[4]; qmul(out, qc, R); for (int c = 0; c < 4; ++c) { ce->lastOut[c] = out[c]; ce->lastR[c] = R[c]; } ce->outMs = now; }   // v19h
        if (hcCurSite == 1) { const float qc[4] = {-q[0], -q[1], -q[2], q[3]}; qmul(out, qc, ce->D); ce->fixPending = true; ce->dMs = now; }
        if (hcCurSite == 2) { float f0[3], f1[3]; if (quat_forward(q, f0) && quat_forward(out, f1)) { hcAimCs = uintptr_t(cs); hcAimBase = std::atan2(f0[1], f0[0]); hcAimTurned = std::atan2(f1[1], f1[0]);
            hcAimMs = now; hcBaseHead = hcAimBase; hcBaseOk = true;
            const unsigned k = hcRingN.load(); hcAimYaw = yaw;
            { const float qc[4] = {-q[0], -q[1], -q[2], q[3]}; float R[4]; qmul(out, qc, R); hcAimRot[0] = R[0]; hcAimRot[1] = R[1]; hcAimRot[2] = R[2]; hcAimRot[3] = R[3]; for (int c = 0; c < 4; ++c) hcRingQ[k & 15][c].store(R[c]); hcRingCs[k & 15].store(uintptr_t(cs)); hcRing[k & 15].store(ring_pack(hcAimTurned, yaw)); hcRingN.fetch_add(1);   /* v17: the whole applied rotation (world frame) */
              hcAimPitchDeg = (std::asin(std::clamp(f1[2], -1.f, 1.f)) - std::asin(std::clamp(f0[2], -1.f, 1.f))) * 57.2958f; } } }   // v13: the aim system's clean / turned heading   // v12 KFIX: D = turned * conj(clean)
        hcDy = yaw; hcLastMs = now; ++hcApplied; ++hc3Turned;
        if (hcRelRec.load() > 0 && (fading || !aimNow)) { static unsigned n = 0; if (n++ < 400) BVR_LOG("[ac4 relrec] cs %p turn %.2f deg blend %.2f fading %d | game cam heading %.2f", (void*)cs, yaw * 57.2958f, blend, int(fading), std::atan2(gameMatrix[5], gameMatrix[4]) * 57.2958f); }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// v15 HCTRACE: one line per rendered frame while aiming and 2.5 s after release: the game's render heading, the heading the eyes are
// built from (after our correction) and the head yaw -> what the player sees = eyes heading + head yaw. Scored offline (tools/hctrace.py).
std::atomic<int> hcTrace{1}; unsigned hcTraceLines = 0; std::atomic<ULONGLONG> hcTraceUntil{0};   /* v19e: `headcam trace <s>` = every frame for s seconds (running flicker) */
static float hcSpikeOut[16], hcSpikeLastF[3] = {0, 0, 0}, hcSpikeLastHy = 0; static bool hcSpikeHave = false; static int hcSpikeRun = 0;
static const float* spike_guard(const float* r) {   // v19g SPIKE (render thread)
    const int win = hcSpikeMs.load(); if (win <= 0) { hcSpikeHave = false; return r; }
    const ULONGLONG now = GetTickCount64(); vr::HeadPose h = ha_pose();
    const float hy = std::atan2(2 * (h.qx * h.qz + h.qw * h.qy), 1 - 2 * (h.qx * h.qx + h.qy * h.qy));
    const float f[3] = {r[4], r[5], r[6]}; const float fl = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    const bool inWin = !bvr::ac4::fx::aim_seen(40) && hcRelMs != 0 && now - hcRelMs < ULONGLONG(win);
    if (inWin && hcSpikeHave && fl > .5f) {
        const float dot = std::clamp((f[0] * hcSpikeLastF[0] + f[1] * hcSpikeLastF[1] + f[2] * hcSpikeLastF[2]) / fl, -1.f, 1.f);
        const float stepDeg = std::acos(dot) * 57.2958f, headDeg = std::fabs(hc_wrap(hy - hcSpikeLastHy)) * 57.2958f;
        if (stepDeg > hcSpikeDeg.load() && headDeg < 2.f && hcSpikeRun < hcSpikeMax.load()) {
            ++hcSpikeRun; ++hcSpikeHolds; float pos[4]; memcpy(pos, r + 12, 16); memcpy(hcSpikeOut + 12, pos, 16);
            BVR_LOG("[ac4 headcam] v19g SPIKE held: eyes jumped %.1f deg (head %.1f deg) %llu ms after release, frame %d of the run", stepDeg, headDeg, (unsigned long long)(now - hcRelMs), hcSpikeRun);
            return hcSpikeOut; } }
    hcSpikeRun = 0; memcpy(hcSpikeOut, r, 64); if (fl > .5f) { hcSpikeLastF[0] = f[0] / fl; hcSpikeLastF[1] = f[1] / fl; hcSpikeLastF[2] = f[2] / fl; } hcSpikeLastHy = hy; hcSpikeHave = true; return r; }
const float* headcam_view(const float* g) {
    const float* r = spike_guard(headcam_view_impl(g));
    if (hcTrace.load() && hcTraceLines < 30000) {
        const ULONGLONG now = GetTickCount64(); const bool aim = bvr::ac4::fx::aim_seen(40);
        const bool forced = now < hcTraceUntil.load(); if (forced && hcTraceLines >= 30000) hcTraceLines = 29000;
        if (aim || now - hcRelMs < 2500 || forced) { vr::HeadPose h = ha_pose();
            const float hy = std::atan2(2 * (h.qx * h.qz + h.qw * h.qy), 1 - 2 * (h.qx * h.qx + h.qy * h.qy));
            ++hcTraceLines; BVR_LOG("[ac4 hctrace] t %lld %s | render %.2f | eyes %.2f | head %.2f | pitch %.2f | yawref %.2f | pos %.2f %.2f %.2f", aim ? (long long)(now - hcAimStartMs) : (long long)(now - hcRelMs), aim ? "AIM" : forced ? "run" : "rel",
                std::atan2(g[5], g[4]) * 57.2958f, std::atan2(r[5], r[4]) * 57.2958f, hy * 57.2958f, std::asin(std::clamp(g[6], -1.f, 1.f)) * 57.2958f, (H && H->yaw_ref ? *H->yaw_ref : 0.f) * 57.2958f, g[12], g[13], g[14]); } }
    return r; }
bool ha_command(const char* args) {
    if (!_strnicmp(args, "headcam", 7) && (args[7] == 0 || args[7] == ' ')) { const char* a = args + 7; while (*a == ' ') ++a;
        if (!_stricmp(a, "on") || !_stricmp(a, "off")) { headCam = !_stricmp(a, "on"); hcCalOk = false; WritePrivateProfileStringW(L"AC4VR", L"HeadCam", headCam ? L"1" : L"0", settingsPath); }
        else if (!_stricmp(a, "pitch on") || !_stricmp(a, "pitch off")) { hcPitch = !_stricmp(a, "pitch on"); hcCalOk = false; }
        else if (!_strnicmp(a, "view ", 5)) hcView = std::clamp(atoi(a + 5), -1, 2);
        else if (!_strnicmp(a, "smooth ", 7)) hcTau = std::clamp(float(atof(a + 7)), 0.f, .5f);
        else if (!_strnicmp(a, "blendout ", 9)) hcBlendOutMs = std::clamp(atoi(a + 9), 0, 2000);
        else if (!_stricmp(a, "pitchaxis world") || !_stricmp(a, "pitchaxis local")) hcPitchLocal = !_stricmp(a, "pitchaxis local") ? 1 : 0;
        else if (!_strnicmp(a, "localaxis ", 10)) hcLocalAxis = std::clamp(atoi(a + 10), 0, 2);
        else if (!_strnicmp(a, "mode ", 5)) { hcMode = std::clamp(atoi(a + 5), 1, 3); hcCalOk = false; }
        else if (!_stricmp(a, "pitchmode abs") || !_stricmp(a, "pitchmode rel") || !_stricmp(a, "pitchmode delta")) hcPitchRel = !_stricmp(a, "pitchmode rel") ? 1 : !_stricmp(a, "pitchmode delta") ? 2 : 0;
        else if (!_stricmp(a, "release absorb") || !_stricmp(a, "release absorb2") || !_stricmp(a, "release fade") || !_stricmp(a, "release instant")) hcRelMode = !_stricmp(a, "release absorb") ? 1 : !_stricmp(a, "release absorb2") ? 3 : !_stricmp(a, "release fade") ? 0 : 2;
        else if (!_stricmp(a, "release carry")) hcRelMode = 4;
        else if (!_stricmp(a, "reltrig on") || !_stricmp(a, "reltrig off")) hcRelTrig = !_stricmp(a, "reltrig on");
        else if (!_stricmp(a, "relpitch on") || !_stricmp(a, "relpitch off")) hcRelPitch = !_stricmp(a, "relpitch on") ? 1 : 0;
        else if (!_strnicmp(a, "trace ", 6)) { hcTraceUntil = GetTickCount64() + ULONGLONG(std::clamp(atoi(a + 6), 1, 600)) * 1000; hcTraceLines = 0; BVR_LOG("[ac4 hctrace] forced for %d s", atoi(a + 6)); }
        else if (!_stricmp(a, "ltwalk on") || !_stricmp(a, "ltwalk off")) hcLtNoWalk = !_stricmp(a, "ltwalk off");
        else if (!_strnicmp(a, "ltstart ", 8)) hcLtStartMs = std::clamp(atoi(a + 8), 0, 3000);
        else if (!_stricmp(a, "inherit on") || !_stricmp(a, "inherit off")) hcInherit = !_stricmp(a, "inherit on");
        else if (!_stricmp(a, "ringaim on") || !_stricmp(a, "ringaim off")) hcRingAim = !_stricmp(a, "ringaim on");
        else if (!_strnicmp(a, "spike ", 6) && a[6] >= '0' && a[6] <= '9') hcSpikeMs = std::clamp(atoi(a + 6), 0, 10000);
        else if (!_strnicmp(a, "spikedeg ", 9)) hcSpikeDeg = std::clamp(float(atof(a + 9)), .5f, 90.f);
        else if (!_strnicmp(a, "spikemax ", 9)) hcSpikeMax = std::clamp(atoi(a + 9), 0, 10);
        else if (!_strnicmp(a, "unturnfresh ", 12)) hcUnturnFreshMs = std::clamp(atoi(a + 12), 0, 100000);
        else if (!_strnicmp(a, "unturntol ", 10)) hcUnturnTol = std::clamp(float(atof(a + 10)), .01f, 10.f) / 57.2958f;   /* v19: heading match tolerance (deg) for the culling unturn */
        else if (!_stricmp(a, "viewpitch on") || !_stricmp(a, "viewpitch off")) hcViewPitch = !_stricmp(a, "viewpitch on") ? 1 : 0;
        else if (!_stricmp(a, "firemode reticle") || !_stricmp(a, "firemode frames")) hcFireMode = !_stricmp(a, "firemode reticle") ? 1 : 0;
        else if (!_strnicmp(a, "firegap ", 8)) hcFireGapMs = std::clamp(atoi(a + 8), 4, 100);
        else if (!_strnicmp(a, "fireframes ", 11)) hcFireFrames = std::clamp(atoi(a + 11), 1, 20);
        else if (!_strnicmp(a, "fireresume ", 11)) hcFireResumeMs = std::clamp(atoi(a + 11), 100, 5000);
        else if (!_stricmp(a, "viewring on") || !_stricmp(a, "viewring off")) hcViewRing = !_stricmp(a, "viewring on");
        else if (!_stricmp(a, "release undo")) hcRelMode = 5;
        else if (!_stricmp(a, "kfix on") || !_stricmp(a, "kfix off")) hcKfix = !_stricmp(a, "kfix on");
        else if (!_strnicmp(a, "orbit ", 6)) hcOrbit = std::clamp(float(atof(a + 6)), 0.f, 10.f);
        else if (!_stricmp(a, "walkfix on") || !_stricmp(a, "walkfix 1")) { hcWalkMode = 1; hcWalkfix = true; }
        else if (!_stricmp(a, "walkfix 2")) { hcWalkMode = 2; hcWalkfix = false; }
        else if (!_stricmp(a, "trace on") || !_stricmp(a, "trace off")) { hcTrace = !_stricmp(a, "trace on"); hcTraceLines = 0; }
        else if (!_stricmp(a, "exitk on") || !_stricmp(a, "exitk off")) hcExitK = !_stricmp(a, "exitk on");
        else if (!_stricmp(a, "walkfix off")) { hcWalkMode = 0; hcWalkfix = false; }
        else if (!_strnicmp(a, "walkfade ", 9)) hcWalkFadeMs = std::clamp(atoi(a + 9), 1, 3000);
        else if (!_strnicmp(a, "walkwin ", 8)) hcWalkWinMs = std::clamp(atoi(a + 8), 0, 3000);
        else if (!_stricmp(a, "site copy") || !_stricmp(a, "site compute") || !_stricmp(a, "site both")) hcSite = !_stricmp(a, "site copy") ? 1 : !_stricmp(a, "site compute") ? 2 : 0;
        else if (!_strnicmp(a, "relundo ", 8)) hcRelUndoMs = std::clamp(atoi(a + 8), 0, 5000);
        else if (!_strnicmp(a, "gain ", 5)) hcGain = std::clamp(float(atof(a + 5)), 0.f, 3.f);
        else if (!_stricmp(a, "viewaim measured") || !_stricmp(a, "viewaim applied")) hcViewAimM = !_stricmp(a, "viewaim measured") ? 1 : 0;
        else if (!_stricmp(a, "viewrel measured")) hcViewRel = 3;
        else if (!_stricmp(a, "only first")) hcOnly = 4;
        else if (!_stricmp(a, "viewrel instant") || !_stricmp(a, "viewrel fade") || !_stricmp(a, "viewrel follow")) hcViewRel = !_stricmp(a, "viewrel fade") ? 1 : !_stricmp(a, "viewrel follow") ? 2 : 0;
        else if (!_strnicmp(a, "relfade ", 8)) hcRelFadeMs = std::clamp(atoi(a + 8), 1, 3000);
        else if (!_strnicmp(a, "hcnew ", 6)) hcNewMs = std::clamp(atoi(a + 6), 0, 20000);
        else if (!_stricmp(a, "only all") || !_stricmp(a, "only aim") || !_stricmp(a, "only normal") || !_stricmp(a, "only none")) hcOnly = !_stricmp(a, "only aim") ? 1 : !_stricmp(a, "only normal") ? 2 : !_stricmp(a, "only none") ? 3 : 0;
        else if (!_stricmp(a, "rec") || !_stricmp(a, "rec on")) { hcRec = 1; hcRecLines = 0; BVR_LOG("[ac4 hcrec] armed: camera systems logged while aiming + 2 s after release"); }
        else if (!_stricmp(a, "rec off")) hcRec = 0;
        else if (!_strnicmp(a, "relcap ", 7)) hcRelCap = std::clamp(float(atof(a + 7)), 0.f, 10.f);
        else if (!_strnicmp(a, "relwin ", 7)) hcRelWinMs = std::clamp(atoi(a + 7), 0, 3000);
        else if (!_strnicmp(a, "blendin ", 8)) hcBlendInMs = std::clamp(atoi(a + 8), 0, 2000);
        else if (!_strnicmp(a, "aimgate ", 8)) hcAimGateMs = std::clamp(atoi(a + 8), 10, 1000);
        else if (!_strnicmp(a, "viewfresh ", 10)) hcViewFreshMs = std::clamp(atoi(a + 10), 10, 1000);
        else if (!_stricmp(a, "relrec")) { hcRelRec = 1; BVR_LOG("[ac4 relrec] armed: turned camera systems are logged while the reticle fades"); }
        else if (!_strnicmp(a, "layout ", 7)) { hcLayout = std::clamp(atoi(a + 7), -1, 1); hcLayoutTries = 0; }   // -1 = learn again, 0 xyzw, 1 wxyz
        else if (!_strnicmp(a, "sign ", 5)) { float y = -1, pp = -1; sscanf_s(a + 5, "%f %f", &y, &pp); hcSignY = y < 0 ? -1.f : 1.f; hcSignP = pp < 0 ? -1.f : 1.f; hcCalOk = false; }
        BVR_LOG("[ac4 headcam] v19i ltstart %d ms (%u frames, walking skipped %u) | v19h inherit %s (%u) | v19g ringaim %s (skips %u) spike %d ms / %.1f deg / max %d (holds %u) | v19d other aim-end un-turns %u | v19 cull unturn %u (aiming misses %u, tol %.2f deg, fresh %d ms, stale skips %u) | v17b viewpitch %s (%u frames) | v17 relpitch %s (full-turn undos %u) | v16 reltrig %s (releases %u, pad un-turns %u, fire stops %u resumes %u) viewring %s (hits %u miss %u) | v15 walkfix mode %d win %d fade %d (exit fixes %u) | v14 orbit %.2f m (%u) | v13 walkfix %s win %d (%u, sources %u) | v12 kfix %s (%u) | v11 site %s (calls copy %u compute %u) | v10 gain %.2f viewaim %s undos %u relundo %d | v9 viewrel %s relfade %d hcnew %d fallbacks %u | only %s rec %d (%u lines) relcap %.1f | release %s win %d blendin %d | aimgate %d viewfresh %d pitchmode %s fwd axis %d%+d | layout %d smooth %.3f blendout %d pitchaxis %s/%d | v3 target turns %u / calls %u | mode %d (1 final values, 2 input for the call, 3 camera system target) | %s (hooked %d) pitch %s view %d signs yaw %+.0f pitch %+.0f | calls %u, applied %u, calibrations %u | head offset %.1f deg, view correction %.1f deg",
            hcLtStartMs.load(), hcLtStarts.load(), hcLtWalkSkips.load(), hcInherit.load() ? "on" : "off", hcInherits.load(), hcRingAim.load() ? "on" : "off", hcRingAimSkips.load(), hcSpikeMs.load(), hcSpikeDeg.load(), hcSpikeMax.load(), hcSpikeHolds.load(), hcOtherUnturns.load(), hcUnturnHits.load(), hcUnturnMiss.load(), hcUnturnTol.load() * 57.2958f, hcUnturnFreshMs.load(), hcUnturnStale.load(), hcViewPitch.load() ? "on" : "off", hcViewPitchN.load(), hcRelPitch.load() ? "on" : "off", hcRelPitchUndos.load(), hcRelTrig.load() ? "on" : "off", hcTrigRels.load(), hcPadUnturns.load(), hcFireLatches.load(), hcFireResumes.load(), hcViewRing.load() ? "on" : "off", hcRingHits.load(), hcRingMiss.load(), hcWalkMode.load(), hcWalkWinMs.load(), hcWalkFadeMs.load(), hcExitFixes.load(), hcOrbit.load(), hcOrbits.load(), hcWalkfix.load() ? "on" : "off", hcWalkWinMs.load(), hcWalkfixes.load(), hcWalkSrc.load(),
            hcKfix.load() ? "on" : "off", hcKfixes.load(),
            hcSite.load() == 1 ? "copy" : hcSite.load() == 2 ? "compute" : "both", hcSiteCalls[1].load(), hcSiteCalls[2].load(),
            hcGain.load(), hcViewAimM.load() ? "measured" : "applied", hcUndos.load(), hcRelUndoMs.load(),
            hcViewRel.load() == 3 ? "measured" : hcViewRel.load() == 2 ? "follow" : hcViewRel.load() == 1 ? "fade" : "instant", hcRelFadeMs.load(), hcNewMs.load(), hcFallbacks.load(),
            hcOnly.load() == 4 ? "first" : hcOnly.load() == 1 ? "aim" : hcOnly.load() == 2 ? "normal" : hcOnly.load() == 3 ? "none" : "all", hcRec.load(), hcRecLines, hcRelCap.load(),
            hcRelMode.load() == 1 ? "absorb" : hcRelMode.load() == 3 ? "absorb2" : hcRelMode.load() == 5 ? "undo" : hcRelMode.load() == 4 ? "carry" : hcRelMode.load() == 0 ? "fade" : "instant", hcRelWinMs.load(), hcBlendInMs.load(), hcAimGateMs.load(), hcViewFreshMs.load(), hcPitchRel.load() == 2 ? "delta" : hcPitchRel.load() ? "rel" : "abs", hcFwdIdx.load(), hcFwdSign.load(), hcLayout.load(), hcTau.load(), hcBlendOutMs.load(), hcPitchLocal.load() ? "local" : "world", hcLocalAxis.load(), hc3Turned.load(), hc3Calls.load(), hcMode.load(), headCam.load() ? "ON" : "off", int(hcHooked.load()), hcPitch.load() ? "on" : "off", hcView.load(), hcSignY.load(), hcSignP.load(), hcCalls.load(), hcApplied.load(), hcCal.load(), hcDy.load() * 57.2958f, hcViewDeg.load()); return true; }
    return false;
}
void ha_on_write(float* cs, int site) { hcCurSite = site; ++hcSiteCalls[site]; hc3_turn(cs); }
void ha_shutdown() {}
} // namespace
// v19 CULLUNTURN (JJ 2026-12-04: head turned far RIGHT while aiming = Edward T-poses, shadows vanish; `cullfrust off` cured the T-pose):
// the culling writes build their camera from the game camera + the head, and the game camera now carries our turn = head counted twice.
// Thread-safe (culling runs on workers): match m's heading in the ring, return m with the whole stored rotation taken out.

bool ha_unturn(const float* m, float* out) {
    if (!m || !out || !headCam.load(std::memory_order_relaxed)) return false;
    if (GetTickCount64() - hcAimMs > ULONGLONG(hcUnturnFreshMs.load())) { ++hcUnturnStale; return false; }   /* v19b: after release the ring is history - a chance match there = a 1-frame wrong cull (JJ: flicker when walking off after aiming) */
    const float gh = std::atan2(m[5], m[4]); float best = 1e9f; int bj = -1; const unsigned n = hcRingN.load();
    for (unsigned j = 0; j < 16 && j < n; ++j) { float th, y; ring_unpack(hcRing[(n - 1 - j) & 15].load(), &th, &y); const float d = std::fabs(hc_wrap(th - gh)); if (d < best) { best = d; bj = int((n - 1 - j) & 15); } }
    if (bj < 0 || !(best < hcUnturnTol.load())) { if (bvr::ac4::fx::aim_seen(60)) ++hcUnturnMiss; return false; }
    const float R[4] = {hcRingQ[bj][0].load(), hcRingQ[bj][1].load(), hcRingQ[bj][2].load(), hcRingQ[bj][3].load()};
    if (!(R[3] < .99999f && R[3] > .5f)) return false;
    memcpy(out, m, 64); for (int row = 0; row < 3; ++row) { float o[3]; qrot_conj(R, m + row * 4, o); out[row * 4] = o[0]; out[row * 4 + 1] = o[1]; out[row * 4 + 2] = o[2]; }
    ++hcUnturnHits; return true;
}
extern "C" __declspec(dllexport) bool ha_init(const HaHost* host, HaPlugin* out) {
    if (!host || host->version < 1 || host->version > HA_VERSION) return false;   /* v19: a v1 host (older ac4vr.dll) still loads us, without unturn */
    H = host; menuNow.f = host->menu_now; engineLoading.f = host->engine_loading;
    headCam = GetPrivateProfileIntW(L"AC4VR", L"HeadCam", 1, settingsPath) != 0; hcHooked = true;   /* 0.2.0: on unless the player switched it off (upgraders keep their old ini) */
    out->version = host && host->version >= 2 ? 2 : 1; if (out->version >= 2) out->unturn = ha_unturn;   /* v19: never write past an old host's struct */
    out->on_write = ha_on_write; out->view = headcam_view; out->command = ha_command; out->shutdown = ha_shutdown; out->on_pad = ha_on_pad;
    BVR_LOG("[ac4 headaim-plugin] plugin %s %s ready (head aim %s)", __DATE__, __TIME__, headCam.load() ? "ON" : "off");
    return true;
}
