// ACBVR world markers - see acb_markers.h. Implements the bvr::aa::markers9 interface that hud9 (every HUD draw after the scene)
// and the D3D9 bridge (per-eye marker layers composited over each eye) already call.
#include "game/acb/acb_markers.h"
#include "game/asylum/markers9.h"
#include "game/asylum/managed9.h"
#include "game/asylum/hud9.h"
#include <algorithm>
#include <MinHook.h>
#include <vector>
#include "core/vr/openxr_runtime.h"
#include "core/util/log.h"
#include <wrl/client.h>
#include <windows.h>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
using Microsoft::WRL::ComPtr;
namespace bvr::acb::markers {
using bvr::aa::math::M;
namespace {
struct Anchor { float world[3]{}, ref[2]{}, mine[2]{}; bool onScreen{}; };
SRWLOCK lock = SRWLOCK_INIT;
Anchor building[64]; unsigned nb{}; Anchor ready[64]; unsigned nr{}; ULONGLONG readyAt{};
struct Pass { bool valid{}; float sizeScale{1.f}; uint32_t gen{}; M baseView{}, baseVP{}, eyeVP[2]{}; };
Pass pass{};                                    // render thread only
std::atomic<bool> route{true}; float reach = .07f;
std::atomic<unsigned> noVertices{}, anchors{}, sets{}, routed{}, rightSkipped{}, noMatch{}, noPass{}, notPlacement{}, cardFail{}, failed{};
std::atomic<int> dumpLeft{0}; bool dumpSeen{};
int currentEye{}; uint32_t currentGen{}; thread_local bool internal{};
struct Layer { ComPtr<IDirect3DTexture9> texture; ComPtr<IDirect3DSurface9> rt; bool painted{}; };
Layer layers[2];
const bvr::aa::transitions9::Draw* drawNow{};
std::atomic<int> in3D{0}; std::atomic<unsigned> multi{}, layerDraws{};
bool safe_copy(void* dst, const void* src, size_t n) { __try { memcpy(dst, src, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
// The HUD's 3D layer works on a 16:9 STAGE (R14: game ref x = mine x / 1.917 = eye aspect / (16/9), y equal), and the stage fills
// the eye's width and +-stageTop of its height (sprite mapping c1.w, 0.5219 at 1632x1760). Screen NDC = (ref.x, ref.y * stageTop).
std::atomic<float> stageTop{.5219f}, stageX{1.f};   // stageX = eye aspect / (16/9), set by acb_stereo
// CPU shadow of the HUD's own (native, dynamic) vertex buffers: the runtime's Lock / Unlock are hooked once; only buffers already
// seen in HUD draws are shadowed, and only the range the UI wrote (<= 64 KB per unlock).
struct Shadow { void* vb{}; std::vector<BYTE> bytes; UINT freshLo[128]{}, freshHi[128]{}; unsigned fresh{}; };   // P1: ranges copied since the frame began
SRWLOCK shadowLock = SRWLOCK_INIT; Shadow shadows[8]{}; unsigned shadowCount{};
std::atomic<unsigned long long> shadowBytes{}; std::atomic<unsigned> shadowUnlocks{}, shadowTooBig{};
struct Pending { void* vb{}; UINT off{}, size{}; void* ptr{}; }; thread_local Pending pending{};
std::atomic<bool> shadowGate{true}; std::atomic<unsigned> shadowSkipped{}, lockHist[4]{}, staleRefused{}; std::atomic<UINT> shadowCap{4096};   // P1c: 4 KB per unlock (was 64 KB)
std::atomic<int> gateEye{0};   // the frame label markers use (begin_eye); right-labelled frames skip their marker work, so their copies too
using VbLock_t = HRESULT(WINAPI*)(IDirect3DVertexBuffer9*, UINT, UINT, void**, DWORD); using VbUnlock_t = HRESULT(WINAPI*)(IDirect3DVertexBuffer9*);
VbLock_t vbLockO{}; VbUnlock_t vbUnlockO{}; void* hookedLock{};
Shadow* find_shadow(void* vb) { for (unsigned i = 0; i < shadowCount; ++i) if (shadows[i].vb == vb) return &shadows[i]; return nullptr; }
HRESULT WINAPI vbLock_h(IDirect3DVertexBuffer9* vb, UINT off, UINT size, void** p, DWORD f) {
    const HRESULT h = vbLockO(vb, off, size, p, f);
    if (SUCCEEDED(h) && p && *p) { AcquireSRWLockShared(&shadowLock); Shadow* s = find_shadow(vb); const size_t n = s ? s->bytes.size() : 0; ReleaseSRWLockShared(&shadowLock);
        if (s && off < n) { pending = {vb, off, UINT(std::min<size_t>(size ? size : n - off, n - off)), *p}; ++lockHist[!size ? 0 : size <= 4096 ? 1 : size <= 65536 ? 2 : 3]; } }
    return h;
}
// P1 SHADOWGATE (2026-11-20, profiler: this copy was 20.6 % of the render thread = ~7 ms a pair). The engine's dynamic vertex
// buffers are shared by scene geometry and the HUD, and the locked pointer is write-combined GPU memory: reading it back is very
// slow. Copy only while marker routing is on AND the render thread is in the HUD stage (after the scene picture), where the HUD
// pieces are written. `aa acb markers shadowgate on|off` (off = old behaviour: every unlock). Counters: copied / skipped.
HRESULT WINAPI vbUnlock_h(IDirect3DVertexBuffer9* vb) {
    if (pending.vb == vb && shadowGate.load(std::memory_order_relaxed) && (!route.load(std::memory_order_relaxed) || !bvr::aa::hud9::ui_lane() || gateEye.load(std::memory_order_relaxed) > 0)) { pending = {}; ++shadowSkipped; }
    if (pending.vb == vb) {
        UINT n = pending.size; const UINT cap = shadowCap.load(std::memory_order_relaxed); if (n > cap) { ++shadowTooBig; n = cap; }
        AcquireSRWLockExclusive(&shadowLock); if (Shadow* s = find_shadow(vb)) { if (pending.off + n <= s->bytes.size() && safe_copy(s->bytes.data() + pending.off, pending.ptr, n)) { shadowBytes += n; ++shadowUnlocks; const unsigned k = s->fresh++ % 128; s->freshLo[k] = pending.off; s->freshHi[k] = pending.off + n; } } ReleaseSRWLockExclusive(&shadowLock);
        pending = {};
    }
    return vbUnlockO(vb);
}
void watch_vb(IDirect3DVertexBuffer9* vb) {
    AcquireSRWLockShared(&shadowLock); const bool known = find_shadow(vb) != nullptr; ReleaseSRWLockShared(&shadowLock); if (known) return;
    D3DVERTEXBUFFER_DESC desc{}; if (FAILED(vb->GetDesc(&desc)) || !(desc.Usage & D3DUSAGE_DYNAMIC) || desc.Size > 8u << 20) return;
    void** vt = *reinterpret_cast<void***>(vb);
    if (!hookedLock) { if (MH_CreateHook(vt[11], (void*)vbLock_h, (void**)&vbLockO) != MH_OK || MH_CreateHook(vt[12], (void*)vbUnlock_h, (void**)&vbUnlockO) != MH_OK || MH_EnableHook(vt[11]) != MH_OK || MH_EnableHook(vt[12]) != MH_OK) { hookedLock = (void*)1; BVR_LOG("[acb markers] VB lock hooks FAILED"); return; } hookedLock = vt[11]; BVR_LOG("[acb markers] HUD vertex buffer Lock/Unlock hooked (%p)", vt[11]); }
    else if (hookedLock != vt[11]) return;   // a buffer of another class: not shadowed
    AcquireSRWLockExclusive(&shadowLock); if (shadowCount < 8 && !find_shadow(vb)) { shadows[shadowCount].vb = vb; shadows[shadowCount].bytes.assign(desc.Size, 0); ++shadowCount; BVR_LOG("[acb markers] shadowing HUD vertex buffer %p (%u bytes)", vb, desc.Size); } ReleaseSRWLockExclusive(&shadowLock);
}
// A piece's on-screen centre: its vertex positions (UP pointer or the facade's CPU copy) through c0 / c1.
bool piece_centre(IDirect3DDevice9* d, const float c[16], float out[2], float* size) {
    const auto* dr = drawNow; if (!dr) return false;
    ComPtr<IDirect3DVertexDeclaration9> decl; if (FAILED(d->GetVertexDeclaration(&decl)) || !decl) return false;
    D3DVERTEXELEMENT9 el[MAXD3DDECLLENGTH + 1]{}; UINT ne = 0; if (FAILED(decl->GetDeclaration(el, &ne))) return false;
    int posOff = -1; BYTE posType = 0; for (UINT i = 0; i < ne && el[i].Stream != 0xFF; ++i) if (el[i].Stream == 0 && el[i].Usage == D3DDECLUSAGE_POSITION) { posOff = el[i].Offset; posType = el[i].Type; }
    if (posOff < 0 || (posType != D3DDECLTYPE_FLOAT2 && posType != D3DDECLTYPE_FLOAT3 && posType != D3DDECLTYPE_FLOAT4)) return false;
    unsigned verts = dr->indexed ? dr->num : (dr->type == D3DPT_TRIANGLESTRIP || dr->type == D3DPT_TRIANGLEFAN ? dr->count + 2 : dr->count * 3);
    verts = std::min(verts, 64u); if (!verts) return false;
    static thread_local BYTE buf[64 * 128]; UINT stride = dr->stride;
    if (dr->vertices) { if (!stride || stride > 128) return false; const BYTE* src = static_cast<const BYTE*>(dr->vertices) + (dr->indexed ? dr->min * stride : 0); if (!safe_copy(buf, src, verts * stride)) return false; }
    else {
        ComPtr<IDirect3DVertexBuffer9> vb; UINT off = 0; if (FAILED(d->GetStreamSource(0, &vb, &off, &stride)) || !vb || !stride || stride > 128) return false;
        const UINT first = dr->indexed ? UINT(dr->base + int(dr->min)) : dr->start;
        if (!bvr::aa::managed9::copy_buffer(d, vb.Get(), off + first * stride, verts * stride, buf)) {
            watch_vb(vb.Get()); bool ok = false; const size_t at = size_t(off) + size_t(first) * stride, n = size_t(verts) * stride;
            AcquireSRWLockShared(&shadowLock); if (Shadow* s = find_shadow(vb.Get())) if (at + n <= s->bytes.size()) {
                bool freshRange = false; for (unsigned k = 0; k < std::min(s->fresh, 128u) && !freshRange; ++k) freshRange = at >= s->freshLo[k] && at + n <= s->freshHi[k];
                if (freshRange) { memcpy(buf, s->bytes.data() + at, n); ok = true; } else ++staleRefused; }   // P1c: never match on stale bytes
            ReleaseSRWLockShared(&shadowLock);
            if (!ok) return false;
        }
    }
    float lo[2]{1e9f, 1e9f}, hi[2]{-1e9f, -1e9f};
    for (unsigned v = 0; v < verts; ++v) { float p[3]{}; memcpy(p, buf + v * stride + posOff, posType == D3DDECLTYPE_FLOAT2 ? 8 : 12);
        for (int k = 0; k < 2; ++k) { const float* r = c + 4 * k; const float sc = r[0] * p[0] + r[1] * p[1] + r[2] * p[2] + r[3]; lo[k] = std::min(lo[k], sc); hi[k] = std::max(hi[k], sc); } }
    out[0] = .5f * (lo[0] + hi[0]); out[1] = .5f * (lo[1] + hi[1]); if (size) *size = std::max(hi[0] - lo[0], hi[1] - lo[1]); return std::isfinite(out[0] + out[1]);
}

bool project(const M& vp, const float* w, float* out) {
    float c[4]{}; for (int j = 0; j < 4; ++j) c[j] = w[0] * vp.v[0][j] + w[1] * vp.v[1][j] + w[2] * vp.v[2][j] + vp.v[3][j];
    if (!std::isfinite(c[3]) || c[3] <= .001f) return false; out[0] = c[0] / c[3]; out[1] = c[1] / c[3]; return std::isfinite(out[0]) && std::isfinite(out[1]);
}
// Upright card at the anchor facing the head-free game camera's position (guide §5c): maps a game-screen NDC point (x, y) near
// a.ref onto the card, then into eye e's clip space. Row-vector form: clip = (x, y, z, 1) * map.  (Batman Asylum markers9::card.)
std::atomic<unsigned> cardWhyLogs{};
bool why(int k) { if (cardWhyLogs++ < 6) BVR_LOG("[acb markers] card failed at step %d", k); return false; }
bool card(const Pass& p, const Anchor& a, int e, M& map) {
    M inv; if (!bvr::aa::math::inverse(p.baseView, inv)) return why(1);
    float normal[3], right[3], up[3], len = 0; for (int j = 0; j < 3; ++j) { normal[j] = inv.v[3][j] - a.world[j]; len += normal[j] * normal[j]; }
    len = std::sqrt(len); if (len < .01f) return why(2); for (float& v : normal) v /= len;
    const float h = std::hypot(normal[0], normal[1]); if (h < .05f) return why(3);
    right[0] = -normal[1] / h; right[1] = normal[0] / h; right[2] = 0;
    float align = 0; for (int j = 0; j < 3; ++j) align += right[j] * p.baseView.v[j][0]; if (align < 0) for (float& v : right) v = -v;
    up[0] = normal[1] * right[2] - normal[2] * right[1]; up[1] = normal[2] * right[0] - normal[0] * right[2]; up[2] = normal[0] * right[1] - normal[1] * right[0];
    if (up[2] < 0) for (float& v : up) v = -v;
    float clip[4]{}; for (int j = 0; j < 4; ++j) clip[j] = a.world[0] * p.baseVP.v[0][j] + a.world[1] * p.baseVP.v[1][j] + a.world[2] * p.baseVP.v[2][j] + p.baseVP.v[3][j];
    const float w = clip[3]; if (w < .001f) return why(4);
    auto deriv = [&](const float* axis, int c) { float dc = 0, dw = 0; for (int j = 0; j < 3; ++j) { dc += axis[j] * p.baseVP.v[j][c]; dw += axis[j] * p.baseVP.v[j][3]; } return (dc * w - clip[c] * dw) / (w * w); };
    const float dx = deriv(right, 0), dy = deriv(up, 1); if (dx <= 1e-7f || dy <= 1e-7f) return why(5);
    map = M{}; float centre[4]{};
    for (int j = 0; j < 4; ++j) {
        centre[j] = a.world[0] * p.eyeVP[e].v[0][j] + a.world[1] * p.eyeVP[e].v[1][j] + a.world[2] * p.eyeVP[e].v[2][j] + p.eyeVP[e].v[3][j];
        for (int k = 0; k < 3; ++k) { map.v[0][j] += p.sizeScale * right[k] * p.eyeVP[e].v[k][j] / dx; map.v[1][j] += p.sizeScale * up[k] * p.eyeVP[e].v[k][j] / dy; }
        map.v[3][j] = centre[j] - a.ref[0] * map.v[0][j] - a.ref[1] * map.v[1][j];
    }
    if (centre[3] <= .001f) return why(6);
    for (auto& row : map.v) for (float& v : row) v /= centre[3];
    for (auto& row : map.v) row[2] = .5f * row[3];
    return true;
}
bool ensure(IDirect3DDevice9* d) {
    UINT w{}, h{}; if (!bvr::vr::output_eye_size(&w, &h)) return false;
    for (auto& l : layers) {
        D3DSURFACE_DESC old{}; if (l.rt) l.rt->GetDesc(&old); if (l.rt && old.Width == w && old.Height == h) continue;
        l = {}; if (FAILED(d->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &l.texture, nullptr)) || FAILED(l.texture->GetSurfaceLevel(0, &l.rt))) { ++failed; return false; }
    }
    return true;
}
} // namespace

void set_stage_x(float x) { if (std::isfinite(x) && x > .1f && x < 4.f) stageX = x; }
void set_begin() {
    AcquireSRWLockExclusive(&lock);
    if (nb) { memcpy(ready, building, sizeof(Anchor) * nb); nr = nb; readyAt = GetTickCount64(); ++sets; }
    nb = 0; ReleaseSRWLockExclusive(&lock);
}
void anchor(const float world[3], const float clip[4]) {
    Anchor a{}; memcpy(a.world, world, 12);
    if (!std::isfinite(world[0] + world[1] + world[2])) return;
    if (clip[3] > .001f) { a.ref[0] = clip[0] / clip[3]; a.ref[1] = clip[1] / clip[3] * stageTop.load(); a.onScreen = std::fabs(a.ref[0]) <= 1.1f && std::fabs(a.ref[1]) <= 1.1f; }
    const unsigned n = ++anchors;
    AcquireSRWLockExclusive(&lock);
    bool dup = false; for (unsigned i = 0; i < nb; ++i) { float d = 0; for (int j = 0; j < 3; ++j) d += std::fabs(building[i].world[j] - world[j]); if (d < .01f) dup = true; }
    if (!dup && nb < 64) building[nb++] = a;
    ReleaseSRWLockExclusive(&lock);
    if (n <= 6) BVR_LOG("[acb markers] anchor #%u world %.2f %.2f %.2f game clip %.3f %.3f %.3f %.3f -> ref %.4f %.4f on %u", n, world[0], world[1], world[2], clip[0], clip[1], clip[2], clip[3], a.ref[0], a.ref[1], unsigned(a.onScreen));
}
void publish_pass(uint32_t gen, const M& baseView, const M& baseVP, const M eyeVP[2], float sizeScale) {
    pass.sizeScale = std::isfinite(sizeScale) && sizeScale > .05f && sizeScale <= 1.f ? sizeScale : 1.f;
    pass.valid = true; pass.gen = gen; pass.baseView = baseView; pass.baseVP = baseVP;
    for (int i = 0; i < 4; ++i) { pass.baseVP.v[i][0] *= stageX.load(); pass.baseVP.v[i][1] *= stageTop.load(); }   // into the HUD's screen NDC
    pass.eyeVP[0] = eyeVP[0]; pass.eyeVP[1] = eyeVP[1];
}
bool routing() { return route.load(); }
bool command(const char* a) {
    if (!_strnicmp(a, "shadowcap ", 10)) { shadowCap = std::clamp<UINT>(UINT(strtoul(a + 10, nullptr, 10)), 256u, 64u * 1024); BVR_LOG("[acb markers] shadow copy cap %u bytes per unlock", shadowCap.load()); return true; }
    if (!_stricmp(a, "shadowgate on")) { shadowGate = true; BVR_LOG("[acb markers] SHADOWGATE on: vertex copies only in the HUD stage with routing on"); return true; }
    if (!_stricmp(a, "shadowgate off")) { shadowGate = false; BVR_LOG("[acb markers] SHADOWGATE off: every unlock of a watched buffer is copied (old)"); return true; }
    if (!_stricmp(a, "route on")) { route = true; BVR_LOG("[acb markers] world markers drawn per eye as cards"); return true; }
    if (!_stricmp(a, "route off")) { route = false; BVR_LOG("[acb markers] world markers left on the HUD sheet"); return true; }
    if (!_strnicmp(a, "reach ", 6)) { reach = float(atof(a + 6)); BVR_LOG("[acb markers] reach %.3f", reach); return true; }
    if (!_strnicmp(a, "stagetop ", 9)) { stageTop = float(atof(a + 9)); BVR_LOG("[acb markers] stage top %.4f", stageTop.load()); return true; }
    if (!_stricmp(a, "dump")) { dumpLeft = 1; BVR_LOG("[acb markers] dumping the next left frame's HUD draws"); return true; }
    return false;
}
void status() {
    Anchor snap[8]{}; unsigned n{}; ULONGLONG at{}; AcquireSRWLockShared(&lock); n = nr; at = readyAt; memcpy(snap, ready, sizeof(Anchor) * (n < 8 ? n : 8)); ReleaseSRWLockShared(&lock);
    BVR_LOG("[acb markers] shadow: gate %u cap %u, skipped %u unlocks, stale reads refused %u | watched locks by size: whole buffer %u, <=4K %u, <=64K %u, bigger %u", unsigned(shadowGate.load()), shadowCap.load(), shadowSkipped.load(), staleRefused.load(), lockHist[0].load(), lockHist[1].load(), lockHist[2].load(), lockHist[3].load());
    BVR_LOG("[acb markers] shadow: %u unlocks, %llu KB, %u capped | route %u no-vertices %u anchors %u sets %u (last set %u points, %llu ms old) routed %u right-skipped %u no-match %u no-pass %u not-placement %u card-fail %u failed %u",
        shadowUnlocks.load(), shadowBytes.load() / 1024, shadowTooBig.load(), unsigned(route.load()), noVertices.load(), anchors.load(), sets.load(), n, GetTickCount64() - at, routed.load(), rightSkipped.load(), noMatch.load(), noPass.load(), notPlacement.load(), cardFail.load(), failed.load());
    if (n && pass.valid) { float c4[4]{}; for (int j = 0; j < 4; ++j) c4[j] = snap[0].world[0] * pass.eyeVP[0].v[0][j] + snap[0].world[1] * pass.eyeVP[0].v[1][j] + snap[0].world[2] * pass.eyeVP[0].v[2][j] + pass.eyeVP[0].v[3][j];
        M ie, ib; const bool ok = bvr::aa::math::inverse(pass.eyeVP[0], ie) && bvr::aa::math::inverse(pass.baseView, ib);
        BVR_LOG("[acb markers]   eye0 clip %.3f %.3f %.3f %.3f | base camera %.2f %.2f %.2f | eyeVP row2 %.3f %.3f %.3f %.3f row3 %.3f %.3f %.3f %.3f (inv ok %u)", c4[0], c4[1], c4[2], c4[3], ib.v[3][0], ib.v[3][1], ib.v[3][2],
            pass.eyeVP[0].v[2][0], pass.eyeVP[0].v[2][1], pass.eyeVP[0].v[2][2], pass.eyeVP[0].v[2][3], pass.eyeVP[0].v[3][0], pass.eyeVP[0].v[3][1], pass.eyeVP[0].v[3][2], pass.eyeVP[0].v[3][3], unsigned(ok)); }
    for (unsigned i = 0; i < n && i < 4; ++i) { float mine[2]{}; const bool ok = pass.valid && project(pass.baseVP, snap[i].world, mine);
        BVR_LOG("[acb markers]   point %u world %.2f %.2f %.2f game ref %.4f %.4f | mine %s %.4f %.4f", i, snap[i].world[0], snap[i].world[1], snap[i].world[2], snap[i].ref[0], snap[i].ref[1], ok ? "" : "(none)", mine[0], mine[1]); }
}
} // namespace bvr::acb::markers

namespace bvr::aa::markers9 {
using namespace bvr::acb::markers;
bool install_engine(uintptr_t) { return true; }
void publish(uint32_t, uint32_t, uint32_t, void*, const math::M&, const math::M&, const math::M[2], float, const float*, const math::M*, bool, float) {}
void end_game_pass() {}
void begin_render(uint32_t, bool) {}
void begin_eye(int eye, uint32_t gen) { if (eye > 0 && dumpSeen) { dumpLeft = 0; dumpSeen = false; } currentEye = eye; gateEye = eye;
    AcquireSRWLockExclusive(&shadowLock); for (unsigned i = 0; i < shadowCount; ++i) shadows[i].fresh = 0; ReleaseSRWLockExclusive(&shadowLock); currentGen = gen; if (eye <= 0) for (auto& l : layers) l.painted = false; }
void vertex_created(IDirect3DVertexShader9*) {}
void note_draw(const transitions9::Draw* dr) { drawNow = dr; }
} namespace bvr::acb::markers { void layer_enter() { ++in3D; } void layer_leave() { --in3D; } }
namespace bvr::aa::markers9 {
bool draw(IDirect3DDevice9* d, bool uiLane, UINT primitives, const std::function<HRESULT()>& original, HRESULT& result) {
    if (internal || !uiLane || !currentEye) return false;
    float c[16]{}; if (FAILED(d->GetVertexShaderConstantF(0, c, 4))) return false;
    const bool dumping = currentEye < 0 && dumpLeft.load() > 0;
    const bool layer = in3D.load() > 0; if (layer && currentEye < 0) ++layerDraws;
    if (dumping) { dumpSeen = true;
        ComPtr<IDirect3DBaseTexture9> tex; d->GetTexture(0, &tex); ComPtr<IDirect3DTexture9> t2; D3DSURFACE_DESC td{}; if (tex && SUCCEEDED(tex.As(&t2))) t2->GetLevelDesc(0, &td);
        ComPtr<IDirect3DVertexShader9> vs; d->GetVertexShader(&vs);
        float ctr[2]{}, sz{}; const bool hv = piece_centre(d, c, ctr, &sz);
        BVR_LOG("[acb uidump] %s%s centre %.3f %.3f size %.3f | prims %u vs %p tex %p %ux%u | c0 %.6f %.6f %.6f %.4f | c1 %.6f %.6f %.6f %.4f | c3 %.3f %.3f %.3f %.3f",
            layer ? "3D " : "", hv ? (drawNow && drawNow->vertices ? "UP" : "VB") : "--", ctr[0], ctr[1], sz, primitives, vs.Get(), tex.Get(), td.Width, td.Height, c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], c[12], c[13], c[14], c[15]);
    }
    if (!route) return false;
    // A placed sprite: rows x = c0, y = c1 give pixel -> NDC with the piece's translation in c0.w / c1.w; z row identity, w row (0 0 0 1).
    if (std::fabs(c[12]) + std::fabs(c[13]) + std::fabs(c[14]) > .002f || std::fabs(c[15] - 1) > .002f) { ++notPlacement; return false; }
    if (!pass.valid || pass.gen != currentGen) { ++noPass; return false; }
    Anchor set[64]; unsigned n{}; AcquireSRWLockShared(&lock); if (GetTickCount64() - readyAt <= 250) { n = nr; memcpy(set, ready, sizeof(Anchor) * n); } ReleaseSRWLockShared(&lock);
    if (!n) { ++noMatch; return false; }
    float ctr[2]{}, sz{}; if (!piece_centre(d, c, ctr, &sz)) { ++noVertices; return false; }
    if (sz > .5f) { ++noMatch; return false; }   // full-screen pieces are never markers
    unsigned best = n; float nearest = reach * reach;
    for (unsigned i = 0; i < n; ++i) { if (!set[i].onScreen) continue; const float x = ctr[0] - set[i].ref[0], y = ctr[1] - set[i].ref[1], dd = x * x + y * y; if (dd < nearest) { nearest = dd; best = i; } }
    if (best == n) { ++noMatch; return false; }
    if (currentEye > 0) { ++rightSkipped; result = S_OK; return true; }   // the LEFT frame drew both eyes' cards
    M placement{}; for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) placement.v[i][j] = c[j * 4 + i];   // row-vector form
    M mapped[2]; for (int e = 0; e < 2; ++e) { M k; if (!card(pass, set[best], e, k)) { ++cardFail; return false; } mapped[e] = bvr::aa::math::mul(placement, k); }
    if (!ensure(d)) return false;
    ComPtr<IDirect3DSurface9> rt, ds; D3DVIEWPORT9 vp{}; if (FAILED(d->GetRenderTarget(0, &rt)) || FAILED(d->GetViewport(&vp))) return false; d->GetDepthStencilSurface(&ds);
    constexpr D3DRENDERSTATETYPE keys[] = {D3DRS_SCISSORTESTENABLE, D3DRS_STENCILENABLE, D3DRS_ZENABLE, D3DRS_SRGBWRITEENABLE};
    DWORD saved[4]{}; for (int i = 0; i < 4; ++i) d->GetRenderState(keys[i], saved + i);
    internal = true; result = S_OK;
    for (int e = 0; e < 2; ++e) {
        auto& l = layers[e]; D3DSURFACE_DESC desc{}; l.rt->GetDesc(&desc);
        d->SetDepthStencilSurface(nullptr); if (FAILED(d->SetRenderTarget(0, l.rt.Get()))) { ++failed; result = E_FAIL; break; }
        D3DVIEWPORT9 full{0, 0, desc.Width, desc.Height, 0, 1}; d->SetViewport(&full);
        d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE); d->SetRenderState(D3DRS_STENCILENABLE, FALSE); d->SetRenderState(D3DRS_ZENABLE, FALSE); d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
        if (!l.painted) d->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1, 0);
        float m[16]; for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) m[j * 4 + i] = mapped[e].v[i][j];
        d->SetVertexShaderConstantF(0, m, 4); result = original(); if (FAILED(result)) { ++failed; break; } l.painted = true;
    }
    ++routed;
    d->SetRenderTarget(0, rt.Get()); d->SetDepthStencilSurface(ds.Get()); d->SetVertexShaderConstantF(0, c, 4);
    for (int i = 0; i < 4; ++i) d->SetRenderState(keys[i], saved[i]); d->SetViewport(&vp); internal = false;
    if (FAILED(result)) { for (auto& l : layers) l.painted = false; return false; }
    return true;
}
void publish_hud_plane(const float[4][3], bool, const float*) {}
void invalidate_hud_plane() {}
IDirect3DSurface9* sheet(int eye) { return eye >= 0 && eye < 2 && layers[eye].painted ? layers[eye].rt.Get() : nullptr; }
uint32_t generation() { return pass.gen; }
void reset() { for (auto& l : layers) l = {}; pass = {}; }
void draw_ui() {}
void status_line(char* out, size_t n) { if (out && n) snprintf(out, n, "route %u anchors %u routed %u no-match %u", unsigned(route.load()), anchors.load(), routed.load(), noMatch.load()); }
bool command(const char*) { return false; }
bool eye_origins(uint32_t, float[3], float[3]) { return false; }
bool fixture(IDirect3DDevice9*, const wchar_t*, bool (*)(IDirect3DSurface9*, IDirect3DSurface9*)) { return true; }
}
