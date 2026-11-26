// AC4VR FXOFF (2026-11-21, JJ: "there's also lens flares which should be removed" / "and rain drops on the lens"): screen
// effects drawn as if a camera lens existed never fuse in stereo (VR_ESSENTIALS 7). The game's shaders carry their constant
// block names in the bytecode's reflection data: shaders using "LensFlareConstscb" (lens flare) and
// "RainDropSystemConstantscb" (raindrops) are marked when the game creates them, and their draws are skipped.
// Each kind is a live switch: `aa fx flare on|off`, `aa fx drops on|off` (on = the effect is REMOVED). Settings saved.
#include "game/ac4/ac4_fx.h"
#include "game/ac4/acb_perf.h"
#include "game/ac4/ac4_hud.h"
#include "core/gfx/frame_inspector.h"
#include "core/util/log.h"
#include <windows.h>
#include <d3d11.h>
#include <MinHook.h>
#include "game/ac4/native_stereo.h"
#include <algorithm>
#include <atomic>
#include <unordered_map>
#include <vector>
#include <cstring>
#include <string>
#include <cwchar>
#include <cmath>

namespace bvr::ac4::fx {
namespace {
// LENSDIRT (2026-11-25, JJ: loading screen "dirt layer ... a 2D flat element that's attached to your face", seen looking at the sun):
// material shaders with "LensTextureIntensity_3" / lenstexture_0 (8 in the dump: 03EE942F 1EBA3ECD 227DDDF4 596BC89B 5ABA2C8C A170AD54
// B8C19587 BC9B5AF8). `aa fx lensdirt on|off` (on = removed), ini RemoveLensDirt.
enum Kind { kFlare = 0, kDrops = 1, kDirt = 2, kKinds = 3 };
const char* const kName[kKinds] = {"LensFlareConstscb", "RainDropSystemConstantscb", "LensTextureIntensity_3"};
const char* const kLabel[kKinds] = {"lens flare", "lens raindrops", "lens dirt"};
const wchar_t* const kKey[kKinds] = {L"RemoveLensFlare", L"RemoveLensDrops", L"RemoveLensDirt"};
std::atomic<bool> removeKind[kKinds]{{true}, {true}, {true}};
std::atomic<unsigned> marked[kKinds]{}, skipped[kKinds]{};
std::atomic<bool> lensDirtAll{false};
wchar_t settings[MAX_PATH]{};

// Marked shaders (pointers only compared, never dereferenced; the game keeps them for the session).
SRWLOCK lock = SRWLOCK_INIT; void* shaders[256]{}; unsigned char kinds[256]{}; unsigned count{};
std::atomic<unsigned> any{};
int kind_of(void* s) {
    if (!s) return -1; int k = -1;
    AcquireSRWLockShared(&lock); for (unsigned i = 0; i < count; ++i) if (shaders[i] == s) { k = kinds[i]; break; } ReleaseSRWLockShared(&lock);
    return k;
}
int scan(const void* code, SIZE_T size) {
    const char* b = static_cast<const char*>(code);
    for (int k = 0; k < kKinds; ++k) { const size_t n = strlen(kName[k]);
        for (SIZE_T i = 0; i + n <= size; ++i) if (b[i] == kName[k][0] && !memcmp(b + i, kName[k], n)) return k; }
    return -1;
}
void mark(void* s, int k) {
    AcquireSRWLockExclusive(&lock); if (count < 256) { shaders[count] = s; kinds[count] = unsigned char(k); ++count; } ReleaseSRWLockExclusive(&lock);
    if (marked[k].fetch_add(1) < 4) BVR_LOG("[ac4 fx] %s shader %p marked", kLabel[k], s);
    any = 1;
}
// CENSUS (2026-11-21, birds / far people missing in the right eye): draws per (vertex, pixel shader) pair on left vs right eye
// frames; `aa fx census on|off`, every status lists pairs drawn on left frames but (almost) never on right frames. Shaders are
// named by an FNV-1a hash of their bytecode (stable across launches).
SRWLOCK hashLock = SRWLOCK_INIT; std::unordered_map<void*, uint32_t> shaderHash;
uint32_t fnv(const void* p, SIZE_T n) { uint32_t h = 2166136261u; const unsigned char* b = static_cast<const unsigned char*>(p); for (SIZE_T i = 0; i < n; ++i) { h ^= b[i]; h *= 16777619u; } return h; }
void note_eagle(void* s, uint32_t h);
void note_hash(void* s, const void* c, SIZE_T n) { if (!s || !c) return; const uint32_t h = fnv(c, n); note_eagle(s, h); AcquireSRWLockExclusive(&hashLock); shaderHash[s] = h; ReleaseSRWLockExclusive(&hashLock); }
uint32_t hash_of(void* s) { if (!s) return 0; AcquireSRWLockShared(&hashLock); auto it = shaderHash.find(s); const uint32_t h = it == shaderHash.end() ? 0 : it->second; ReleaseSRWLockShared(&hashLock); return h; }
// DRAWCACHE (2026-11-25 audit P3): the bound PS / VS and their hashes are fetched ONCE per draw inside draw_skip (was 4-5 Get*Shader +
// AddRef / Release + locked hash lookups per draw). Outside draw_skip the helpers query the context as before. `aa fx drawcache on|off`.
std::atomic<bool> drawCache{true}; thread_local bool t_inDraw = false; thread_local unsigned t_drawSeq = 1;
thread_local unsigned t_psSeq = 0, t_vsSeq = 0; thread_local void* t_ps = nullptr; thread_local void* t_vs = nullptr; thread_local uint32_t t_ph = 0, t_vh = 0;
void* cur_ps(ID3D11DeviceContext* ctx) {
    if (t_inDraw && t_psSeq == t_drawSeq) return t_ps;
    ID3D11PixelShader* ps = nullptr; ctx->PSGetShader(&ps, nullptr, nullptr); if (ps) ps->Release();
    if (t_inDraw) { t_ps = ps; t_ph = hash_of(ps); t_psSeq = t_drawSeq; } return ps; }
void* cur_vs(ID3D11DeviceContext* ctx) {
    if (t_inDraw && t_vsSeq == t_drawSeq) return t_vs;
    ID3D11VertexShader* vs = nullptr; ctx->VSGetShader(&vs, nullptr, nullptr); if (vs) vs->Release();
    if (t_inDraw) { t_vs = vs; t_vh = hash_of(vs); t_vsSeq = t_drawSeq; } return vs; }
uint32_t cur_ph(ID3D11DeviceContext* ctx) { void* p = cur_ps(ctx); return t_inDraw ? t_ph : hash_of(p); }
uint32_t cur_vh(ID3D11DeviceContext* ctx) { void* v = cur_vs(ctx); return t_inDraw ? t_vh : hash_of(v); }
void draw_cache_begin() { t_inDraw = drawCache.load(std::memory_order_relaxed); ++t_drawSeq; }
void draw_cache_dirty() { ++t_drawSeq; }
void draw_cache_end() { t_inDraw = false; }
// EAGLEFIX (B9, JJ: eagle vision "seems to kind of stretch or warp when you look around and the glows that should be attached to
// objects become offset from those objects as you move your head around and they are not at the correct world space depth").
// Shader code (DUMPSHADERS + disassembly, re/shaders): the eagle chain is E30AA988 (grey scene, R118) -> A3FB21A8 (glow mask
// downsampled into a 380x408 picture, fresh every frame - no history) -> 5 passes of vs 5080631F + ps 47447975 that ZOOM the glow
// picture about the SCREEN CENTRE (EagleSenseVSParams.m_ZoomFactor: radial smear) -> 10E1969A (final grade) which BENDS the picture
// about the screen centre (uv += (uv - 0.5) * pow(r * c0.z, c1.z) * c1.w). Both are tied to each eye's own screen centre, so they move
// with the head and differ per eye (glows beside the person, at the wrong depth; edges stretching).
//  - ZOOMOFF: the zoom passes get the game's own plain copy vertex shader 7F832C50 (same input / output layout).
//  - WARPOFF: the final grade gets our compiled copy of 10E1969A without the bend (the game's colours and edge tint kept).
// `aa fx eagle zoom on|off`, `aa fx eagle warp on|off` (on = the screen effect is REMOVED). Settings saved.
std::atomic<bool> zoomOff{true}, warpOff{true}; std::atomic<unsigned> zoomSwaps{}, warpSwaps{};
std::atomic<void*> vsZoom{}, vsPlain{}, psGrade{};   // the game's shaders, by hash at creation (compared only)
ID3D11PixelShader* psGradeFlat{}; bool gradeTried{};
const char* kGradeHlsl = R"(
cbuffer EagleSensePSParamscb : register(b6) { float4 c0; float4 c1; float4 c2; };
Texture2D t0 : register(t0); Texture2D t1 : register(t1); SamplerState s0 : register(s0); SamplerState s1 : register(s1);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float2 q = float2(uv.x, uv.y * c0.x + c0.y) - 0.5;
    float r = exp(log(sqrt(dot(q, q)) * c0.z) * c1.z);
    float3 tint = c2.xyz - r - c1.y;
    float3 g = t1.Sample(s1, uv).xyz;
    float3 s = t0.Sample(s0, uv).xyz;
    return float4(s * c1.x + tint + g, 1);
})";
void note_eagle(void* s, uint32_t h) {
    if (h == 0x5080631Fu) vsZoom = s; else if (h == 0x7F832C50u) vsPlain = s; else if (h == 0x10E1969Au) psGrade = s;
}
ID3D11PixelShader* grade_flat(ID3D11DeviceContext* ctx) {
    if (gradeTried) return psGradeFlat; gradeTried = true;
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll"); if (!dc) { BVR_LOG("[ac4 eagle] d3dcompiler_47 missing - WARPOFF unavailable"); return nullptr; }
    using Compile_t = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    auto compile = reinterpret_cast<Compile_t>(GetProcAddress(dc, "D3DCompile")); if (!compile) return nullptr;
    ID3DBlob* code = nullptr; ID3DBlob* err = nullptr;
    if (FAILED(compile(kGradeHlsl, strlen(kGradeHlsl), "ac4_eagle_grade", nullptr, nullptr, "main", "ps_4_0", 0, 0, &code, &err)) || !code) {
        BVR_LOG("[ac4 eagle] grade shader compile FAILED: %s", err ? static_cast<const char*>(err->GetBufferPointer()) : "?"); if (err) err->Release(); return nullptr; }
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev);
    if (dev) { dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &psGradeFlat); dev->Release(); }
    code->Release(); if (err) err->Release();
    BVR_LOG("[ac4 eagle] eagle vision grade without the screen bend %s", psGradeFlat ? "ready" : "FAILED");
    return psGradeFlat;
}
void eagle_fix(ID3D11DeviceContext* ctx, unsigned n) {
    if (n > 6) return;
    const bool z = zoomOff.load(std::memory_order_relaxed), w = warpOff.load(std::memory_order_relaxed); if (!z && !w) return;
    if (z && vsZoom.load(std::memory_order_relaxed) && vsPlain.load(std::memory_order_relaxed)) {
        ID3D11VertexShader* vs = nullptr; ctx->VSGetShader(&vs, nullptr, nullptr);
        if (vs && vs == vsZoom.load()) { ctx->VSSetShader(static_cast<ID3D11VertexShader*>(vsPlain.load()), nullptr, 0); ++zoomSwaps; }
        if (vs) vs->Release();
    }
    if (w && psGrade.load(std::memory_order_relaxed)) {
        ID3D11PixelShader* ps = nullptr; ctx->PSGetShader(&ps, nullptr, nullptr);
        if (ps && ps == psGrade.load()) { if (ID3D11PixelShader* f = grade_flat(ctx)) { ctx->PSSetShader(f, nullptr, 0); ++warpSwaps; } }
        if (ps) ps->Release();
    }
}
std::atomic<bool> census{false}; SRWLOCK censusLock = SRWLOCK_INIT;
struct Pair { uint32_t vs, ps; bool operator==(const Pair& o) const { return vs == o.vs && ps == o.ps; } };
struct PairHash { size_t operator()(const Pair& p) const { return p.vs * 31u ^ p.ps; } };
struct LR { unsigned n[2]{}; unsigned long long inst[2]{}; };
std::unordered_map<Pair, LR, PairHash> counts;
void census_draw(ID3D11DeviceContext* ctx, unsigned count) {
    const int eye = ::bvr::aa::native::render_eye(); if (!eye) return;
    ID3D11VertexShader* vs = nullptr; ID3D11PixelShader* ps = nullptr; ctx->VSGetShader(&vs, nullptr, nullptr); ctx->PSGetShader(&ps, nullptr, nullptr);
    const Pair k{hash_of(vs), hash_of(ps)}; if (vs) vs->Release(); if (ps) ps->Release();
    AcquireSRWLockExclusive(&censusLock); auto& c0 = counts[k]; ++c0.n[eye < 0 ? 0 : 1]; c0.inst[eye < 0 ? 0 : 1] += count; ReleaseSRWLockExclusive(&censusLock);   // B6: + vertices / indices drawn (a batch with one bird fewer)
}
// B6: instanced draws (birds / crowds are likely batched): calls AND instances, pair key with the top bit set on the vs hash.
void menu_draw(ID3D11DeviceContext* ctx);
void census_inst(ID3D11DeviceContext* ctx, unsigned instances) { menu_draw(ctx);   /* MENUSHIFT: instanced draws (background particles) must get the game's viewport back */
    if (!census.load(std::memory_order_relaxed)) return;
    const int eye = ::bvr::aa::native::render_eye(); if (!eye) return;
    ID3D11VertexShader* vs = nullptr; ID3D11PixelShader* ps = nullptr; ctx->VSGetShader(&vs, nullptr, nullptr); ctx->PSGetShader(&ps, nullptr, nullptr);
    const Pair k{hash_of(vs) ^ 0x1u, hash_of(ps) ^ 0x1u};   // instanced (AC4 issues none: B6) if (vs) vs->Release(); if (ps) ps->Release();
    AcquireSRWLockExclusive(&censusLock); auto& c = counts[k]; ++c.n[eye < 0 ? 0 : 1]; c.inst[eye < 0 ? 0 : 1] += instances; ReleaseSRWLockExclusive(&censusLock);
}
using CreateVS_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**);
using CreatePS_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
CreateVS_t createVSO{}; CreatePS_t createPSO{};
// DUMPSHADERS (B9, eagle vision): ini DumpShaders=1 writes every shader the game creates to captures\shaders\<vs|ps>_<hash>.dxbc
// (bytecode as given to D3D11; disassemble offline). Off by default.
bool dumpShaders{}; std::atomic<unsigned> dumped{};
void dump_shader(const char* kind, const void* c, SIZE_T n) {
    if (!dumpShaders || !c || !n) return;
    wchar_t dir[MAX_PATH]; swprintf_s(dir, L"%s\\captures\\shaders", log::data_dir()); CreateDirectoryW(dir, nullptr);
    wchar_t f[MAX_PATH]; swprintf_s(f, L"%s\\%S_%08X.dxbc", dir, kind, fnv(c, n));
    if (GetFileAttributesW(f) != INVALID_FILE_ATTRIBUTES) return;
    HANDLE h = CreateFileW(f, GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr); if (h == INVALID_HANDLE_VALUE) return;
    DWORD w = 0; WriteFile(h, c, DWORD(n), &w, nullptr); CloseHandle(h); ++dumped;
}
// MATCAP (2026-11-24, JJ: "When looking in the window, the reflections of the clouds move around when I move my head"; EYEDIR did
// nothing). STATIC: 8 pixel shaders with NGMatCapIntensity (ps 0F3403D9, 0F5252E2, 47F01907, 9FADECF7, E5A225A1, F43F4105, FE09B4DA ...)
// fake a reflection with uv = (n . W2V row0, n . W2V row1) * 0.5 + 0.5 (g_WorldToView, $Globals): the camera's VIEW, which in VR
// includes the head turn. Fix (AKN SUITGLOSS3 idea): those draws get a copy of their cb0 whose g_WorldToView rows 0-2 are rebuilt
// for the HEAD-FREE game camera: each row r -> (r.right_e) right_g + (r.fwd_e) fwd_g + (r.up_e) up_g (eye axes -> game axes).
// Shader found at creation by RDEF names; `aa fx matcap on|off` (ini MatCapGame, default on).
struct CbFix { unsigned w2v; };
std::unordered_map<void*, CbFix> matcapPs; SRWLOCK mcLock = SRWLOCK_INIT; std::atomic<bool> matcapGame{true}; std::atomic<unsigned> mcDraws{}, mcShaders{}, mcNoShadow{};
int rdef_var_offset(const void* code, SIZE_T n, const char* prefix) {
    const auto* b = static_cast<const unsigned char*>(code); if (n < 32 || memcmp(b, "DXBC", 4)) return -1;
    unsigned chunks; memcpy(&chunks, b + 28, 4); if (chunks > 32) return -1;
    for (unsigned i = 0; i < chunks; ++i) {
        unsigned off; memcpy(&off, b + 32 + 4 * i, 4); if (off + 8 > n || memcmp(b + off, "RDEF", 4)) continue;
        const unsigned char* r = b + off + 8; unsigned rlen; memcpy(&rlen, b + off + 4, 4); if (off + 8 + rlen > n) return -1;
        unsigned cbCount, cbOff; memcpy(&cbCount, r, 4); memcpy(&cbOff, r + 4, 4);
        for (unsigned c = 0; c < cbCount && cbOff + 24 * (c + 1) <= rlen; ++c) {
            const unsigned char* cb = r + cbOff + 24 * c; unsigned nameOff, varCount, varOff; memcpy(&nameOff, cb, 4); memcpy(&varCount, cb + 4, 4); memcpy(&varOff, cb + 8, 4);
            if (nameOff >= rlen || strcmp(reinterpret_cast<const char*>(r + nameOff), "$Globals")) continue;
            for (unsigned v = 0; v < varCount && varOff + 24 * (v + 1) <= rlen; ++v) {
                const unsigned char* vr = r + varOff + 24 * v; unsigned vn, vs, vsize, vflags; memcpy(&vn, vr, 4); memcpy(&vs, vr + 4, 4); memcpy(&vsize, vr + 8, 4); memcpy(&vflags, vr + 12, 4);
                if (vn < rlen && !strncmp(reinterpret_cast<const char*>(r + vn), prefix, strlen(prefix))) return (vflags & 2) ? int(vs) : -2;   // D3D_SVF_USED
            }
        }
    }
    return -1;
}
// GPU-side copy, no CPU read-back per draw (WC read-backs cost ACB 7 ms a pair): the row layout (each W2V row as a combination of
// the eye camera's right / forward / up) is learned ONCE from a cb shadow read at the first MatCap draw (rounded to -1/0/+1), then
// every MatCap draw: CopyResource(game cb0 -> our copy of the same size) + CopySubresourceRegion of 3 rebuilt rows at the W2V offset.
std::unordered_map<unsigned, ID3D11Buffer*> mcCopies; ID3D11Buffer* mcRows{}; int mcConv[3][3]{}; bool mcLearned{}; std::atomic<unsigned> mcLearnFail{};
bool matcap_draw(ID3D11DeviceContext* ctx, unsigned count) {
    if (!matcapGame.load(std::memory_order_relaxed)) return false;
    ID3D11PixelShader* ps = nullptr; ctx->PSGetShader(&ps, nullptr, nullptr); if (!ps) return false;
    AcquireSRWLockShared(&mcLock); auto it = matcapPs.find(ps); const int w2v = it == matcapPs.end() ? -1 : int(it->second.w2v); ReleaseSRWLockShared(&mcLock); ps->Release();
    if (w2v < 0) return false;
    float ae[9], ag[9], ep[3]; if (!::bvr::aa::native::camera_axes(ae, ag, ep)) return false;
    ID3D11Buffer* b = nullptr; ctx->PSGetConstantBuffers(0, 1, &b); if (!b) return false;
    D3D11_BUFFER_DESC bd{}; b->GetDesc(&bd);
    if (bd.ByteWidth < unsigned(w2v) + 48) { b->Release(); return false; }
    if (!mcLearned) {   // once: read this draw's rows, express them in the eye axes
        static float f[1024]; const unsigned got = bd.ByteWidth <= sizeof f ? bvr::frame_inspector::cb_shadow(b, f, sizeof f) : 0;
        if (got < unsigned(w2v) + 48) { bvr::frame_inspector::set_cb_shadow(true); b->Release(); ++mcNoShadow; return false; }
        const float* m = f + w2v / 4; bool ok = true;
        for (int r = 0; r < 3; ++r) for (int a = 0; a < 3; ++a) { const float d = m[r * 4] * ae[a * 3] + m[r * 4 + 1] * ae[a * 3 + 1] + m[r * 4 + 2] * ae[a * 3 + 2];
            mcConv[r][a] = d > .9f ? 1 : d < -.9f ? -1 : 0; if (std::fabs(d) > .1f && std::fabs(d) < .9f) ok = false; }
        if (!ok) { if (mcLearnFail.fetch_add(1) < 3) BVR_LOG("[ac4 matcap] W2V rows are not the eye axes (scaled or another camera) - left as the game"); b->Release(); return false; }
        mcLearned = true; bvr::frame_inspector::set_cb_shadow(false);
        BVR_LOG("[ac4 matcap] W2V rows = eye axes (right,fwd,up): [%d %d %d] [%d %d %d] [%d %d %d]; cb shadow off", mcConv[0][0], mcConv[0][1], mcConv[0][2], mcConv[1][0], mcConv[1][1], mcConv[1][2], mcConv[2][0], mcConv[2][1], mcConv[2][2]);
    }
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (!dev) { b->Release(); return false; }
    ID3D11Buffer*& cp = mcCopies[bd.ByteWidth];
    if (!cp) { D3D11_BUFFER_DESC nd{}; nd.ByteWidth = bd.ByteWidth; nd.Usage = D3D11_USAGE_DEFAULT; nd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; dev->CreateBuffer(&nd, nullptr, &cp); }
    if (!mcRows) { D3D11_BUFFER_DESC nd{}; nd.ByteWidth = 48; nd.Usage = D3D11_USAGE_DEFAULT; nd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; dev->CreateBuffer(&nd, nullptr, &mcRows); }
    dev->Release(); if (!cp || !mcRows) { b->Release(); return false; }
    float rows[12];
    for (int r = 0; r < 3; ++r) { float* o = rows + r * 4; for (int k = 0; k < 3; ++k) o[k] = mcConv[r][0] * ag[k] + mcConv[r][1] * ag[3 + k] + mcConv[r][2] * ag[6 + k];
        o[3] = -(o[0] * ep[0] + o[1] * ep[1] + o[2] * ep[2]); }   // translation for the eye's own position (rotation only replaced)
    bool indexed = false; unsigned start = 0; int basev = 0; bvr::frame_inspector::draw_args(&indexed, &start, &basev);
    { bvr::frame_inspector::ScopedSuppress sup;
      ctx->UpdateSubresource(mcRows, 0, nullptr, rows, 0, 0); ctx->CopyResource(cp, b);
      D3D11_BOX box{0, 0, 0, 48, 1, 1}; ctx->CopySubresourceRegion(cp, 0, unsigned(w2v), 0, 0, mcRows, 0, &box);
      ctx->PSSetConstantBuffers(0, 1, &cp);
      if (indexed) ctx->DrawIndexed(count, start, basev); else ctx->Draw(count, start);
      ctx->PSSetConstantBuffers(0, 1, &b); }
    b->Release(); ++mcDraws; return true;
}
// HSDSDUMP (2026-11-27, moon rays: the light volume is placed by a domain shader our hooks never saw - hash 00000000): hull, domain and
// geometry shaders are hashed like VS / PS and ALWAYS saved to captures\shaders (there are few), logged once each.
using CreateHS_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11HullShader**);
using CreateDS_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11DomainShader**);
using CreateGS_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11GeometryShader**);
CreateHS_t createHSO{}; CreateDS_t createDSO{}; CreateGS_t createGSO{}; std::atomic<unsigned> stageShaders{};
void note_stage(const char* kind, void* sh, const void* c, SIZE_T n) {
    note_hash(sh, c, n); const bool was = dumpShaders; dumpShaders = true; dump_shader(kind, c, n); dumpShaders = was;
    if (stageShaders.fetch_add(1) < 40) BVR_LOG("[ac4 fx] HSDSDUMP: %s %08X created (%u bytes) -> captures\shaders", kind, fnv(c, n), unsigned(n));
}
HRESULT STDMETHODCALLTYPE createHS(ID3D11Device* d, const void* c, SIZE_T n, ID3D11ClassLinkage* l, ID3D11HullShader** out) {
    const HRESULT h = createHSO(d, c, n, l, out); if (SUCCEEDED(h) && out && *out && c) note_stage("hs", *out, c, n); return h; }
HRESULT STDMETHODCALLTYPE createDS(ID3D11Device* d, const void* c, SIZE_T n, ID3D11ClassLinkage* l, ID3D11DomainShader** out) {
    const HRESULT h = createDSO(d, c, n, l, out); if (SUCCEEDED(h) && out && *out && c) note_stage("ds", *out, c, n); return h; }
HRESULT STDMETHODCALLTYPE createGS(ID3D11Device* d, const void* c, SIZE_T n, ID3D11ClassLinkage* l, ID3D11GeometryShader** out) {
    const HRESULT h = createGSO(d, c, n, l, out); if (SUCCEEDED(h) && out && *out && c) note_stage("gs", *out, c, n); return h; }
HRESULT STDMETHODCALLTYPE createVS(ID3D11Device* d, const void* c, SIZE_T n, ID3D11ClassLinkage* l, ID3D11VertexShader** out) {
    const HRESULT h = createVSO(d, c, n, l, out);
    if (SUCCEEDED(h) && out && *out && c) { note_hash(*out, c, n); dump_shader("vs", c, n); const int k = scan(c, n); if (k >= 0) mark(*out, k); }
    return h;
}
HRESULT STDMETHODCALLTYPE createPS(ID3D11Device* d, const void* c, SIZE_T n, ID3D11ClassLinkage* l, ID3D11PixelShader** out) {
    const HRESULT h = createPSO(d, c, n, l, out);
    if (SUCCEEDED(h) && out && *out && c) { note_hash(*out, c, n); dump_shader("ps", c, n); const int k = scan(c, n); if (k >= 0) mark(*out, k); }
    if (SUCCEEDED(h) && out && *out && c && rdef_var_offset(c, n, "NGMatCapIntensity") >= 0) { const int w = rdef_var_offset(c, n, "g_WorldToView");
        if (w >= 0) { AcquireSRWLockExclusive(&mcLock); matcapPs[*out] = CbFix{unsigned(w)}; ReleaseSRWLockExclusive(&mcLock); ++mcShaders; } }
    return h;
}
// SKIPPS (B8, eagle vision passes): draws whose pixel shader hash is in this list are skipped (`aa fx skip <hex>` / `aa fx skip off`).
std::atomic<uint32_t> skipPs[8]{}; std::atomic<int> skipPsN{0}; std::atomic<unsigned> skipPsDraws{};
// NODOF (2026-11-25, JJ: "Depth of field during cutscene cinematics should be disabled"): both the bokeh and the hexagonal (cinematic)
// depth of field end in the same plain copy of the blurred picture over the scene (ps B365D147, re: disassembly = one sample). It is
// skipped everywhere EXCEPT on loading screens (JJ wants the hologram's bokeh there). `aa fx nodof on|off`, ini NoDof.
std::atomic<bool> noDof{true}; std::atomic<unsigned> noDofDraws{};
bool drop_ps(ID3D11DeviceContext* ctx) {
    // NODOF v2: the cutscenes use the HEXAGONAL depth of field (census during cutscene play: hex chain + 58CC0E6F, no bokeh chain);
    // 58CC0E6F (4 inputs) = its composite, also drawn in play (skipped live for a minute with nothing seen wrong). Same switch.
    if (noDof.load(std::memory_order_relaxed) && cur_ph(ctx) == 0x58CC0E6Fu) { if (noDofDraws.fetch_add(1) == 0) BVR_LOG("[ac4 fx] NODOF: depth of field removed"); return true; }
    if (noDof.load(std::memory_order_relaxed) && !::bvr::aa::native::loading() && cur_ph(ctx) == 0xB365D147u) { if (noDofDraws.fetch_add(1) == 0) BVR_LOG("[ac4 fx] NODOF: depth of field removed (outside loading screens)"); return true; }
    const int n = skipPsN.load(std::memory_order_relaxed); if (!n) return false;
    const uint32_t h = cur_ph(ctx);
    for (int i = 0; i < n; ++i) if (skipPs[i].load(std::memory_order_relaxed) == h && h) { ++skipPsDraws; return true; }
    return false;
}
// PASSTRACE (B9, eagle vision): `aa fx trace <frames> [all]` logs, for the next <frames> eye frames, every full-screen draw (<= 6
// vertices; `all` = every draw) and every draw whose pixel shader is in the trace list (`aa fx traceps <hex>`): eye, vs / ps hash,
// render targets and the pixel shader's textures. Textures get short ids (R<n>) with size / format on first sight; `aa fx eyehist`
// takes those ids. Copies and clears of traced textures are logged too.
std::atomic<int> traceLeft{0}; std::atomic<bool> traceAll{false}; int traceEye{}; unsigned traceLines{};
uint32_t tracePs[16]{}; std::atomic<int> tracePsN{0};
SRWLOCK resLock = SRWLOCK_INIT; std::unordered_map<ID3D11Resource*, int> resIds; std::vector<ID3D11Resource*> resById;
int rid(ID3D11Resource* r) {
    if (!r) return -1;
    AcquireSRWLockExclusive(&resLock); auto it = resIds.find(r); int id;
    if (it != resIds.end()) id = it->second;
    else { id = int(resById.size()); resIds[r] = id; resById.push_back(r);
        D3D11_RESOURCE_DIMENSION dim{}; r->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) { D3D11_TEXTURE2D_DESC d{}; static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
            BVR_LOG("[ac4 trace] R%d = %p tex2d %ux%u fmt %u mips %u bind %X", id, r, d.Width, d.Height, unsigned(d.Format), d.MipLevels, d.BindFlags); }
        else BVR_LOG("[ac4 trace] R%d = %p dim %d", id, r, int(dim)); }
    ReleaseSRWLockExclusive(&resLock); return id;
}
ID3D11Resource* res_of_id(int id) { AcquireSRWLockShared(&resLock); ID3D11Resource* r = id >= 0 && id < int(resById.size()) ? resById[id] : nullptr; ReleaseSRWLockShared(&resLock); return r; }
bool trace_frame() {   // counts eye frames; false when the trace is not running
    if (traceLeft.load(std::memory_order_relaxed) <= 0) return false;
    const int eye = ::bvr::aa::native::render_eye();
    if (eye != traceEye) { traceEye = eye; const int left = traceLeft.fetch_sub(1) - 1; if (left <= 0) { BVR_LOG("[ac4 trace] end (%u lines)", traceLines); return false; }
        BVR_LOG("[ac4 trace] ---- eye frame %d (%d left)", eye, left); }
    if (traceLines > 6000) { traceLeft = 0; BVR_LOG("[ac4 trace] line cap - end"); return false; }
    return true;
}
void trace_draw(ID3D11DeviceContext* ctx, unsigned n) {
    if (!trace_frame()) return;
    ID3D11PixelShader* ps = nullptr; ID3D11VertexShader* vs = nullptr; ctx->PSGetShader(&ps, nullptr, nullptr); ctx->VSGetShader(&vs, nullptr, nullptr);
    const uint32_t ph = hash_of(ps), vh = hash_of(vs); if (ps) ps->Release(); if (vs) vs->Release();
    bool want = traceAll.load() || n <= 6; for (int i = 0; i < tracePsN.load() && !want; ++i) want = tracePs[i] == ph;
    if (!want) return;
    char line[600]; int k = sprintf_s(line, "[ac4 trace] draw n %u vs %08X ps %08X rt", n, vh, ph);
    ID3D11RenderTargetView* rt[4]{}; ID3D11DepthStencilView* ds = nullptr; ctx->OMGetRenderTargets(4, rt, &ds);
    for (auto* v : rt) if (v) { ID3D11Resource* r = nullptr; v->GetResource(&r); k += sprintf_s(line + k, sizeof line - k, " R%d", rid(r)); if (r) r->Release(); v->Release(); }
    if (ds) { ID3D11Resource* r = nullptr; ds->GetResource(&r); k += sprintf_s(line + k, sizeof line - k, " ds R%d", rid(r)); if (r) r->Release(); ds->Release(); }
    k += sprintf_s(line + k, sizeof line - k, " | t");
    ID3D11ShaderResourceView* sv[16]{}; ctx->PSGetShaderResources(0, 16, sv);
    for (int i = 0; i < 16; ++i) if (sv[i]) { ID3D11Resource* r = nullptr; sv[i]->GetResource(&r); if (k < int(sizeof line) - 16) k += sprintf_s(line + k, sizeof line - k, " %d:R%d", i, rid(r)); if (r) r->Release(); sv[i]->Release(); }
    D3D11_VIEWPORT vp{}; UINT nv = 1; ctx->RSGetViewports(&nv, &vp); if (nv && k < int(sizeof line) - 24) k += sprintf_s(line + k, sizeof line - k, " | vp %.0fx%.0f", vp.Width, vp.Height);
    BVR_LOG("%s", line); ++traceLines;
}
// EYEHIST (B9, eagle vision glows "offset from those objects ... not at the correct world space depth"): under the world hold the
// engine frames alternate eyes, so any picture an effect keeps from the previous frame holds the OTHER eye. `aa fx eyehist <R ids>`
// gives each chosen texture a twin: on right-eye frames every bind (pixel shader textures, render targets), copy and clear of the
// texture goes to the twin instead, so each eye keeps its own history. `aa fx eyehist off`.
struct Twin { ID3D11Resource* orig{}; ID3D11Texture2D* twin{}; struct SV { ID3D11ShaderResourceView* o; ID3D11ShaderResourceView* t; }; std::vector<SV> svs;
    struct RV { ID3D11RenderTargetView* o; ID3D11RenderTargetView* t; }; std::vector<RV> rvs; };
Twin twins[4]; std::atomic<int> twinN{0}; std::atomic<unsigned> twinSwaps{}, twinCopies{}, twinClears{};
int pendingIds[4]{}; std::atomic<int> pendingN{-1};
void twin_build(ID3D11DeviceContext* ctx) {   // render thread: realise a pending list
    const int pn = pendingN.exchange(-1); if (pn < 0) return;
    for (int i = 0; i < twinN.load(); ++i) { auto& t = twins[i]; for (auto& v : t.svs) v.t->Release(); for (auto& v : t.rvs) v.t->Release(); if (t.twin) t.twin->Release(); t = Twin{}; }
    twinN = 0; ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (!dev) return; int n = 0;
    for (int i = 0; i < pn; ++i) { ID3D11Resource* r = res_of_id(pendingIds[i]); D3D11_RESOURCE_DIMENSION dim{}; if (!r) continue; r->GetType(&dim); if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) continue;
        D3D11_TEXTURE2D_DESC d{}; static_cast<ID3D11Texture2D*>(r)->GetDesc(&d); ID3D11Texture2D* tw = nullptr;
        if (FAILED(dev->CreateTexture2D(&d, nullptr, &tw)) || !tw) { BVR_LOG("[ac4 eyehist] R%d twin FAILED", pendingIds[i]); continue; }
        ctx->CopyResource(tw, r); twins[n].orig = r; twins[n].twin = tw; ++n;
        BVR_LOG("[ac4 eyehist] R%d %ux%u fmt %u: right eye uses its own copy", pendingIds[i], d.Width, d.Height, unsigned(d.Format)); }
    dev->Release(); twinN = n;
}
ID3D11ShaderResourceView* twin_sv(Twin& t, ID3D11ShaderResourceView* o, bool toTwin) {
    for (auto& v : t.svs) { if (toTwin && v.o == o) return v.t; if (!toTwin && v.t == o) return v.o; }
    if (!toTwin) return nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC d{}; o->GetDesc(&d); ID3D11Device* dev = nullptr; o->GetDevice(&dev); ID3D11ShaderResourceView* v = nullptr;
    if (dev) { dev->CreateShaderResourceView(t.twin, &d, &v); dev->Release(); } if (!v) return nullptr;
    t.svs.push_back({o, v}); return v;
}
ID3D11RenderTargetView* twin_rv(Twin& t, ID3D11RenderTargetView* o, bool toTwin) {
    for (auto& v : t.rvs) { if (toTwin && v.o == o) return v.t; if (!toTwin && v.t == o) return v.o; }
    if (!toTwin) return nullptr;
    D3D11_RENDER_TARGET_VIEW_DESC d{}; o->GetDesc(&d); ID3D11Device* dev = nullptr; o->GetDevice(&dev); ID3D11RenderTargetView* v = nullptr;
    if (dev) { dev->CreateRenderTargetView(t.twin, &d, &v); dev->Release(); } if (!v) return nullptr;
    t.rvs.push_back({o, v}); return v;
}
void twin_bind(ID3D11DeviceContext* ctx) {
    if (pendingN.load(std::memory_order_relaxed) >= 0) twin_build(ctx);
    const int n = twinN.load(std::memory_order_relaxed); if (!n) return;
    const int eye = ::bvr::aa::native::render_eye(); const bool right = eye > 0;
    ID3D11ShaderResourceView* sv[16]{}; ctx->PSGetShaderResources(0, 16, sv);
    for (int s = 0; s < 16; ++s) if (sv[s]) {
        ID3D11Resource* r = nullptr; sv[s]->GetResource(&r);
        for (int i = 0; i < n; ++i) { Twin& t = twins[i]; ID3D11ShaderResourceView* rep = nullptr;
            if (right && r == t.orig) rep = twin_sv(t, sv[s], true); else if (!right && r == t.twin) rep = twin_sv(t, sv[s], false);
            if (rep) { ctx->PSSetShaderResources(s, 1, &rep); ++twinSwaps; break; } }
        if (r) r->Release(); sv[s]->Release(); }
    ID3D11RenderTargetView* rt[4]{}; ID3D11DepthStencilView* ds = nullptr; ctx->OMGetRenderTargets(4, rt, &ds); bool ch = false;
    for (auto& v : rt) if (v) { ID3D11Resource* r = nullptr; v->GetResource(&r);
        for (int i = 0; i < n; ++i) { Twin& t = twins[i]; ID3D11RenderTargetView* rep = nullptr;
            if (right && r == t.orig) rep = twin_rv(t, v, true); else if (!right && r == t.twin) rep = twin_rv(t, v, false);
            if (rep) { v->Release(); rep->AddRef(); v = rep; ch = true; ++twinSwaps; break; } }
        if (r) r->Release(); }
    if (ch) ctx->OMSetRenderTargets(4, rt, ds);
    for (auto* v : rt) if (v) v->Release();
    if (ds) ds->Release();
}
void copy_redirect(ID3D11DeviceContext*, ID3D11Resource** dst, ID3D11Resource** src) {
    if (traceLeft.load(std::memory_order_relaxed) > 0 && traceEye != 0 && *dst && *src) {
        AcquireSRWLockShared(&resLock); const bool known = resIds.count(*dst) || resIds.count(*src); ReleaseSRWLockShared(&resLock);
        if (known) { BVR_LOG("[ac4 trace] copy R%d <- R%d", rid(*dst), rid(*src)); ++traceLines; } }
    const int n = twinN.load(std::memory_order_relaxed); if (!n || ::bvr::aa::native::render_eye() <= 0) return;
    for (int i = 0; i < n; ++i) { if (*dst == twins[i].orig) { *dst = twins[i].twin; ++twinCopies; } if (*src == twins[i].orig) { *src = twins[i].twin; ++twinCopies; } }
}
void clear_redirect(ID3D11DeviceContext*, ID3D11RenderTargetView** rtv) {
    if (!*rtv) return;
    const bool tr = traceLeft.load(std::memory_order_relaxed) > 0 && traceEye != 0; const int n = twinN.load(std::memory_order_relaxed);
    const bool right = ::bvr::aa::native::render_eye() > 0;
    if (!tr && (!n || !right)) return;
    ID3D11Resource* r = nullptr; (*rtv)->GetResource(&r);
    if (tr) { AcquireSRWLockShared(&resLock); const bool known = resIds.count(r) > 0; ReleaseSRWLockShared(&resLock); if (known) { BVR_LOG("[ac4 trace] clear R%d", rid(r)); ++traceLines; } }
    if (n && right) for (int i = 0; i < n; ++i) if (r == twins[i].orig) { if (auto* rep = twin_rv(twins[i], *rtv, true)) { *rtv = rep; ++twinClears; } break; }
    if (r) r->Release();
}
// UITRACE (B10, world markers): `aa fx uitrace <draws>` logs the next <draws> UI draws onto the HUD sheet: shaders, count, viewport,
// scissor, vertex buffer 0, and the first floats of vertex-shader constant buffers 0-3 (last upload, frame_inspector cb shadow).
std::atomic<int> uiTraceLeft{0};
bool rd_safe(const void* p, void* o, size_t n) { __try { memcpy(o, p, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
// First four vertex positions (float3 at the start of each vertex) of the current draw, read from the game's mapped dynamic buffer.
int ui_vertices(ID3D11DeviceContext* ctx, float out[4][3]) {
    bool indexed = false; unsigned start = 0; int basev = 0; bvr::frame_inspector::draw_args(&indexed, &start, &basev);
    ID3D11Buffer* vb = nullptr; UINT stride = 0, off = 0; ctx->IAGetVertexBuffers(0, 1, &vb, &stride, &off); if (!vb) return 0;
    unsigned vbBytes = 0; const char* vp = static_cast<const char*>(bvr::frame_inspector::last_map_ptr(vb, &vbBytes)); vb->Release(); if (!vp || !stride) return 0;
    unsigned idx[4] = {0, 1, 2, 3};
    if (indexed) { ID3D11Buffer* ib = nullptr; DXGI_FORMAT f{}; UINT io = 0; ctx->IAGetIndexBuffer(&ib, &f, &io); if (!ib) return 0;
        unsigned ibBytes = 0; const char* ip = static_cast<const char*>(bvr::frame_inspector::last_map_ptr(ib, &ibBytes)); ib->Release(); if (!ip) return -1;
        const unsigned w = f == DXGI_FORMAT_R32_UINT ? 4 : 2;
        for (int i = 0; i < 4; ++i) { unsigned v = 0; if (io + (start + i) * w + w > ibBytes || !rd_safe(ip + io + (start + i) * w, &v, w)) return -2; idx[i] = v + basev; } }
    else for (int i = 0; i < 4; ++i) idx[i] = start + i;
    for (int i = 0; i < 4; ++i) { const size_t a = off + size_t(idx[i]) * stride; if (a + 12 > vbBytes || !rd_safe(vp + a, out[i], 12)) return -3; }
    return 4;
}
void ui_trace(ID3D11DeviceContext* ctx, unsigned n) {
    if (uiTraceLeft.load(std::memory_order_relaxed) <= 0 || !bvr::ac4::hud::ui_bound()) return;
    if (uiTraceLeft.fetch_sub(1) <= 0) return;
    ID3D11PixelShader* ps = nullptr; ID3D11VertexShader* vs = nullptr; ctx->PSGetShader(&ps, nullptr, nullptr); ctx->VSGetShader(&vs, nullptr, nullptr);
    const uint32_t ph = hash_of(ps), vh = hash_of(vs); if (ps) ps->Release(); if (vs) vs->Release();
    D3D11_VIEWPORT vp{}; UINT nv = 1; ctx->RSGetViewports(&nv, &vp); D3D11_RECT sc{}; UINT ns = 1; ctx->RSGetScissorRects(&ns, &sc);
    ID3D11Buffer* vb = nullptr; UINT stride = 0, off = 0; ctx->IAGetVertexBuffers(0, 1, &vb, &stride, &off); D3D11_BUFFER_DESC vd{}; if (vb) vb->GetDesc(&vd);
    UINT startV = 0; (void)startV;
    BVR_LOG("[ac4 uitrace] draw n %u eye %d vs %08X ps %08X vp %.0f,%.0f %.0fx%.0f sc %ld,%ld-%ld,%ld vb %p %u B usage %u stride %u off %u", n, ::bvr::aa::native::render_eye(), vh, ph,
        vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height, ns ? sc.left : -1, sc.top, sc.right, sc.bottom, (void*)vb, vd.ByteWidth, unsigned(vd.Usage), stride, off);
    if (vb) vb->Release();
    { float c0[184]{}; ID3D11Buffer* b0 = nullptr; ctx->VSGetConstantBuffers(0, 1, &b0); const unsigned got = b0 ? bvr::frame_inspector::cb_shadow(b0, c0, sizeof c0) : 0; if (b0) b0->Release();
      float v[4][3]{}; const int nv4 = ui_vertices(ctx, v);
      const float* m = c0 + 164; char line[400]; int k = sprintf_s(line, "[ac4 uitrace]   wvp(%u) %.4f %.4f %.4f %.4f / %.4f %.4f %.4f %.4f / %.4f %.4f %.4f %.4f | verts %d:", got, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[12], m[13], m[14], m[15], nv4);
      for (int i = 0; i < nv4; ++i) { const float x = v[i][0], y = v[i][1], z = v[i][2];
          const float cx = m[0] * x + m[1] * y + m[2] * z + m[3], cy = m[4] * x + m[5] * y + m[6] * z + m[7], cw = m[12] * x + m[13] * y + m[14] * z + m[15];
          k += sprintf_s(line + k, sizeof line - k, " (%.1f %.1f %.2f -> %.3f %.3f)", x, y, z, cw ? cx / cw : 0.f, cw ? cy / cw : 0.f); }
      BVR_LOG("%s", line); }
    ID3D11Buffer* cb[4]{}; ctx->VSGetConstantBuffers(0, 4, cb);
    for (int i = 0; i < 4; ++i) if (cb[i]) { D3D11_BUFFER_DESC d{}; cb[i]->GetDesc(&d); float f[24]{}; const unsigned got = bvr::frame_inspector::cb_shadow(cb[i], f, sizeof f);
        BVR_LOG("[ac4 uitrace]   vs cb%d %u B shadow %u: %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f", i, d.ByteWidth, got,
            f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13], f[14], f[15], f[16], f[17], f[18], f[19], f[20], f[21], f[22], f[23]);
        cb[i]->Release(); }
}
// MARKEREYES (B10, JJ: "HUD markers that should be attached to world space objects like people are floating around and not attached").
// AC4's UI draws every piece separately from one dynamic vertex buffer, positions in 1280x720 stage pixels through g_WorldViewProj
// (cb0 rows 41-44); the sheet = the stage stretched over the eye picture. World markers are projected through the HUD layer (UIREF:
// head-free game camera) by 0x6B6670 = anchors. A UI draw whose centre lies just above a visible anchor is a marker piece: it is taken
// off the HUD panel and drawn into the eye picture instead, with a viewport that maps stage NDC p to b + (p - a) * s (a = anchor on the
// stage, b = the anchor in THIS eye's picture, s = eye / stage lens scale: the game's angular size kept). Each eye frame does its own.
// `aa fx markers on|off`, `aa fx markers reach <x> <up> <down>`; counters in the status.
std::atomic<bool> markerEyes{true}; std::atomic<unsigned> mkMatched{}, mkDrawn{}, mkBehind{}, mkNoRtv{}, mkPieces{};
float mkReachX = .08f, mkUp = .30f, mkDown = .06f;
// MARKERCARD (2026-11-27, JJ: markers must not rotate with the head, nor turn on their vertical axis unless the game camera turns):
// the piece keeps the game's own draw, shaders and textures; only g_WorldViewProj (VS cb0 rows 41-44, stage pixels -> stage clip,
// w = 1) is replaced in a copy of cb0 by rows that take the same stage NDC onto an upright card at the marker's world point facing
// the game camera's heading, through THIS eye's view x projection (native::marker_card, VR_WORLD_MARKERS_GUIDE §5b shortcut for a
// full-4x4 HUD shader). `aa fx markercard on|off` (ini MarkerCard, default on); off = the old per-eye viewport move.
std::atomic<bool> markerCard{true}; std::atomic<unsigned> mkCard{}, mkCardFail{}, mkNoAnchor{};
ID3D11Buffer* mkCb = nullptr; UINT mkCbSize = 0;
bool marker_card_draw(ID3D11DeviceContext* ctx, unsigned n, const float* anchor, ID3D11RenderTargetView* eyeRtv, const D3D11_VIEWPORT& o) {
    float k[3][4]; if (!::bvr::aa::native::marker_card(anchor, anchor[3], anchor[4], k)) { ++mkCardFail; return false; }
    ID3D11Buffer* b0 = nullptr; ctx->VSGetConstantBuffers(0, 1, &b0); if (!b0) { ++mkCardFail; return false; }
    D3D11_BUFFER_DESC bd{}; b0->GetDesc(&bd);
    static std::vector<float> c; c.assign(bd.ByteWidth / 4 + 4, 0.f);
    const unsigned got = bvr::frame_inspector::cb_shadow(b0, c.data(), bd.ByteWidth);
    if (got < 720) { b0->Release(); ++mkCardFail; return false; }
    if (!mkCb || mkCbSize != bd.ByteWidth) {
        if (mkCb) { mkCb->Release(); mkCb = nullptr; }
        ID3D11Device* dev = nullptr; ctx->GetDevice(&dev);
        D3D11_BUFFER_DESC d{}; d.ByteWidth = bd.ByteWidth; d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER; d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (!dev || FAILED(dev->CreateBuffer(&d, nullptr, &mkCb))) mkCb = nullptr; if (dev) dev->Release();
        mkCbSize = mkCb ? bd.ByteWidth : 0; if (!mkCb) { b0->Release(); ++mkCardFail; return false; } }
    // original rows: m0 = stage clip x, m1 = y, m3 = w (= 1 for the 2D HUD). New clip_j = K0_j m3 + Kx_j m0 + Ky_j m1; z = w / 2.
    float* m = c.data() + 164; float o4[4][4];
    for (int j = 0; j < 4; ++j) for (int i = 0; i < 4; ++i) o4[j][i] = k[0][j] * m[12 + i] + k[1][j] * m[0 + i] + k[2][j] * m[4 + i];
    for (int i = 0; i < 4; ++i) o4[2][i] = .5f * o4[3][i];
    memcpy(m, o4, sizeof o4);
    D3D11_MAPPED_SUBRESOURCE ms{}; if (FAILED(ctx->Map(mkCb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) { b0->Release(); ++mkCardFail; return false; }
    memcpy(ms.pData, c.data(), bd.ByteWidth); ctx->Unmap(mkCb, 0);
    ctx->VSSetConstantBuffers(0, 1, &mkCb); ctx->OMSetRenderTargets(1, &eyeRtv, nullptr); ctx->RSSetViewports(1, &o);
    bool indexed = false; unsigned start = 0; int basev = 0; bvr::frame_inspector::draw_args(&indexed, &start, &basev);
    if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);
    ctx->VSSetConstantBuffers(0, 1, &b0); b0->Release();
    return true;
}
// GODRAYS (2026-11-27, JJ: the moon's light shafts "broken in stereo ... slides around with head movement"; JJ keeps them). PSPROBE v2
// 00:21 at the moon: the volume pass (ps 0EB1C05F + hidden HS/DS; one 832-byte cb0 shared by VS/HS/DS/PS) gets the SAME camera in both
// eye frames: g_mViewProj c0-c3 (w column = one head forward) and g_mViewProjInv c4-c7, g_vEyePosition c40. Per eye frame, at the draws of
// the shaft chain (3EA1BE6B, 0EB1C05F, 67902B3D, 0892E371), a copy of that cb0 with THIS eye's view x projection, its inverse and the
// eye position (c40 only if it was within 2 m) is bound to all stages and the draw is issued with it. `aa fx godrays on|off` (ini GodRaysEye).
std::atomic<bool> godRaysEye{false};   /* 2026-11-27 self-check: ON put the rays at one screen spot in both eyes (shift 0 vs the sky 556 px) - off by default */ std::atomic<unsigned> grDraws{}, grSkipped{};
ID3D11Buffer* grCb = nullptr; UINT grCbSize = 0;
bool godrays_draw(ID3D11DeviceContext* ctx, unsigned n) {
    if (!godRaysEye.load(std::memory_order_relaxed) || ::bvr::aa::native::render_eye() == 0) return false;
    const uint32_t ph = cur_ph(ctx);
    if (ph != 0x0EB1C05Fu && ph != 0x3EA1BE6Bu && ph != 0x67902B3Du && ph != 0x0892E371u && ph != 0x0EB1C05Fu) return false;
    ID3D11Buffer* b0 = nullptr; ctx->PSGetConstantBuffers(0, 1, &b0); if (!b0) return false;
    D3D11_BUFFER_DESC bd{}; b0->GetDesc(&bd); if (bd.ByteWidth < 656) { b0->Release(); return false; }
    static std::vector<float> c; c.assign(bd.ByteWidth / 4 + 4, 0.f);
    if (bvr::frame_inspector::cb_shadow(b0, c.data(), bd.ByteWidth) < 656) { b0->Release(); ++grSkipped; return false; }
    // fingerprint: c0-c3 a perspective VP whose w column is a unit direction
    const float wl = std::sqrt(c[3] * c[3] + c[7] * c[7] + c[11] * c[11]); if (std::fabs(wl - 1.f) > .02f) { b0->Release(); ++grSkipped; return false; }
    float vp[16], inv[16], pos[3]; if (!::bvr::aa::native::eye_view_proj(vp, inv, pos)) { b0->Release(); ++grSkipped; return false; }
    memcpy(c.data(), vp, 64); memcpy(c.data() + 16, inv, 64);
    float* ep = c.data() + 160; const float dx = ep[0] - pos[0], dy = ep[1] - pos[1], dz = ep[2] - pos[2];
    if (dx * dx + dy * dy + dz * dz < 4.f) { ep[0] = pos[0]; ep[1] = pos[1]; ep[2] = pos[2]; }
    if (!grCb || grCbSize != bd.ByteWidth) {
        if (grCb) { grCb->Release(); grCb = nullptr; }
        ID3D11Device* dev = nullptr; ctx->GetDevice(&dev);
        D3D11_BUFFER_DESC d{}; d.ByteWidth = bd.ByteWidth; d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER; d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (!dev || FAILED(dev->CreateBuffer(&d, nullptr, &grCb))) grCb = nullptr; if (dev) dev->Release();
        grCbSize = grCb ? bd.ByteWidth : 0; if (!grCb) { b0->Release(); ++grSkipped; return false; } }
    D3D11_MAPPED_SUBRESOURCE ms{}; if (FAILED(ctx->Map(grCb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) { b0->Release(); ++grSkipped; return false; }
    memcpy(ms.pData, c.data(), bd.ByteWidth); ctx->Unmap(grCb, 0);
    ID3D11Buffer* old[4]{}; ctx->VSGetConstantBuffers(0, 1, &old[0]); ctx->HSGetConstantBuffers(0, 1, &old[1]); ctx->DSGetConstantBuffers(0, 1, &old[2]); ctx->GSGetConstantBuffers(0, 1, &old[3]);
    auto swap = [&](ID3D11Buffer* o, auto set) { if (o == b0) set(&grCb); };
    swap(old[0], [&](ID3D11Buffer** p) { ctx->VSSetConstantBuffers(0, 1, p); }); swap(old[1], [&](ID3D11Buffer** p) { ctx->HSSetConstantBuffers(0, 1, p); });
    swap(old[2], [&](ID3D11Buffer** p) { ctx->DSSetConstantBuffers(0, 1, p); }); swap(old[3], [&](ID3D11Buffer** p) { ctx->GSSetConstantBuffers(0, 1, p); });
    ctx->PSSetConstantBuffers(0, 1, &grCb);
    bool indexed = false; unsigned start = 0; int basev = 0; bvr::frame_inspector::draw_args(&indexed, &start, &basev);
    if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);
    ctx->PSSetConstantBuffers(0, 1, &b0);
    if (old[0] == b0) ctx->VSSetConstantBuffers(0, 1, &b0); if (old[1] == b0) ctx->HSSetConstantBuffers(0, 1, &b0);
    if (old[2] == b0) ctx->DSSetConstantBuffers(0, 1, &b0); if (old[3] == b0) ctx->GSSetConstantBuffers(0, 1, &b0);
    for (auto* o : old) if (o) o->Release(); b0->Release();
    if (grDraws.fetch_add(1) < 2) BVR_LOG("[ac4 godrays] ps %08X eye %d: drawn with this eye's camera", ph, ::bvr::aa::native::render_eye());
    return true;
}
bool marker_draw(ID3D11DeviceContext* ctx, unsigned n) {
    if (!markerEyes.load(std::memory_order_relaxed) || !bvr::ac4::hud::ui_bound() || ::bvr::aa::native::render_eye() == 0 || ::bvr::aa::native::menu_now()) return false;
    float an[64][5]; const int na = ::bvr::aa::native::marker_anchors(an, 64);   /* 2026-11-25: was 16 - crowds lost markers to the flat HUD */ if (na <= 0) { ++mkNoAnchor; return false; }   /* MKSTALE: UI pieces while no fresh anchor */
    float c0[184]{}; ID3D11Buffer* b0 = nullptr; ctx->VSGetConstantBuffers(0, 1, &b0); const unsigned got = b0 ? bvr::frame_inspector::cb_shadow(b0, c0, sizeof c0) : 0; if (b0) b0->Release();
    if (got < 720) return false;
    float v[4][3]{}; if (ui_vertices(ctx, v) != 4) return false;
    ++mkPieces;
    const float* m = c0 + 164; float lo[2] = {9, 9}, hi[2] = {-9, -9};
    for (int i = 0; i < 4; ++i) { const float cw = m[12] * v[i][0] + m[13] * v[i][1] + m[14] * v[i][2] + m[15]; if (std::fabs(cw) < 1e-6f) return false;
        const float x = (m[0] * v[i][0] + m[1] * v[i][1] + m[2] * v[i][2] + m[3]) / cw, y = (m[4] * v[i][0] + m[5] * v[i][1] + m[6] * v[i][2] + m[7]) / cw;
        lo[0] = std::fmin(lo[0], x); lo[1] = std::fmin(lo[1], y); hi[0] = std::fmax(hi[0], x); hi[1] = std::fmax(hi[1], y); }
    const float cx = (lo[0] + hi[0]) * .5f, cy = (lo[1] + hi[1]) * .5f;
    if (hi[0] - lo[0] > .3f || hi[1] - lo[1] > .4f) return false;   // big pieces (panels, the minimap) are never marker parts
    // The HUD's fixed corners (minimap + its icons, health, button prompts, weapon) stay on the panel even if an anchor lies there.
    if ((cx < -.5f && cy < -.15f) || (cx < -.4f && cy > .7f) || (cx > .6f && cy > .5f) || (cx > .6f && cy < -.6f)) return false;
    int best = -1; float bestD = 9;
    for (int i = 0; i < na; ++i) { const float dx = std::fabs(cx - an[i][3]), dy = cy - an[i][4];
        if (dx < mkReachX && dy < mkUp && dy > -mkDown && dx + std::fabs(dy) < bestD) { bestD = dx + std::fabs(dy); best = i; } }
    if (best < 0) return false;
    ++mkMatched;
    float b[2], sx = 1, sy = 1; if (!::bvr::aa::native::eye_ndc(an[best], b, &sx, &sy)) { ++mkBehind; return true; }
    ID3D11RenderTargetView* eyeRtv = bvr::ac4::hud::final_rtv(ctx); if (!eyeRtv) { ++mkNoRtv; return false; }
    ID3D11RenderTargetView* rt = nullptr; ID3D11DepthStencilView* ds = nullptr; ctx->OMGetRenderTargets(1, &rt, &ds);
    D3D11_VIEWPORT o{}; UINT nv = 1; ctx->RSGetViewports(&nv, &o);
    const float W = o.Width, H = o.Height, ax = an[best][3], ay = an[best][4];
    if (markerCard.load(std::memory_order_relaxed) && marker_card_draw(ctx, n, an[best], eyeRtv, o)) { ctx->OMSetRenderTargets(1, &rt, ds); if (rt) rt->Release(); if (ds) ds->Release(); ++mkDrawn; ++mkCard; return true; }
    D3D11_VIEWPORT q = o; q.Width = sx * W; q.Height = sy * H;
    q.TopLeftX = o.TopLeftX + (b[0] - ax * sx + 1 - sx) * .5f * W; q.TopLeftY = o.TopLeftY + (1 - sy - b[1] + ay * sy) * .5f * H;
    ctx->OMSetRenderTargets(1, &eyeRtv, nullptr); ctx->RSSetViewports(1, &q);
    bool indexed = false; unsigned start = 0; int basev = 0; bvr::frame_inspector::draw_args(&indexed, &start, &basev);
    if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);
    ctx->OMSetRenderTargets(1, &rt, ds); ctx->RSSetViewports(1, &o);
    if (rt) rt->Release(); if (ds) ds->Release();
    ++mkDrawn; return true;
}
// MENUPARTICLES (2026-11-25, JJ after the particle test run_particles.py: "turn off one and two for the menu screen only"): in menus the
// hologram's ps 04A8B6DA (1) and A9E2847B + 35BCAA61 (2) are not drawn. `aa fx menuparticles on|off` (on = hidden), ini MenuParticlesOff.
std::atomic<bool> menuParticlesOff{true}; std::atomic<unsigned> menuParticlesSkipped{};
std::atomic<bool> loadParticlesOff{true};
bool menu_particle(ID3D11DeviceContext* ctx) {
    // LOADPARTICLES (2026-11-25, JJ: "get rid of the dirt layer ... in the loading screen ... when looking at the sun"; LOADHUNT2 ruled out
    // the bokeh DOF + godrays): the same hologram particles hidden during loads too. `aa fx loadparticles on|off`, ini LoadParticlesOff.
    const bool inMenu = menuParticlesOff.load(std::memory_order_relaxed) && ::bvr::aa::native::menu_now();
    const bool inLoad = loadParticlesOff.load(std::memory_order_relaxed) && ::bvr::aa::native::loading();
    if (!inMenu && !inLoad) return false;
    const uint32_t h = cur_ph(ctx);
    if (h != 0x04A8B6DAu && h != 0xA9E2847Bu && h != 0x35BCAA61u) return false;
    menuParticlesSkipped.fetch_add(1, std::memory_order_relaxed); return true;
}
bool drop(ID3D11DeviceContext* ctx) {
    if (drop_ps(ctx)) return true;
    if (menu_particle(ctx)) return true;
    if (!any.load(std::memory_order_relaxed)) return false;
    int k = kind_of(cur_ps(ctx));
    if (k < 0) k = kind_of(cur_vs(ctx));
    if (k < 0 || !removeKind[k].load(std::memory_order_relaxed)) return false;
    if (k == kDirt && !lensDirtAll.load(std::memory_order_relaxed) && !::bvr::aa::native::loading()) return false;   // AUDIT 6: lens dirt only on loading screens (`aa fx lensdirtall on` = everywhere)
    ++skipped[k]; return true;
}
// CBPROBE (2026-11-24, SHADOWSIM: EYERAYS left Edward's shadow where it was): `aa fx cbprobe <vs hex> [draws]` logs, at the next
// draws with that vertex shader, the VS constant buffer 0 exactly as the GPU got it (cb shadow, after our patch): size, pixel shader,
// eye, c16 (eye position), c23-c25 (eye axes), c41-c44 (world-view-projection).
std::atomic<uint32_t> cbProbeVs{0}; std::atomic<int> cbProbeLeft{0};
// PSPROBE (2026-11-26, REVPROJ found nothing): `aa fx psprobe <ps hex> [draws]` logs the PIXEL shader's cb0 rows c16-c24 (g_VPosToUV,
// g_ReverseProjectionParams(2), g_ViewToWorld) as the GPU got them, with the eye and the cb size / usage.
std::atomic<uint32_t> psProbePs{0}; std::atomic<int> psProbeLeft{0}; std::atomic<int> psProbeR0{-1}, psProbeR1{-1};
// PSPROBE v2 (2026-11-27, moon god rays: the volume's geometry comes from hidden GS/HS/DS stages): `aa fx psprobe <ps> <n> <r0> <r1>`
// logs rows r0..r1 of cb0 of EVERY bound stage (VS, HS, DS, GS, PS) at that pixel shader's draws.
void stage_rows(const char* tag, ID3D11Buffer* b, int r0, int r1) {
    if (!b) { BVR_LOG("[ac4 psprobe]   %s cb0 none", tag); return; }
    D3D11_BUFFER_DESC bd{}; b->GetDesc(&bd); static float f[4096]; const unsigned n = bvr::frame_inspector::cb_shadow(b, f, sizeof f);
    char line[1400]; int k = sprintf_s(line, "[ac4 psprobe]   %s cb0 %u B shadow %u:", tag, bd.ByteWidth, n);
    for (int c = r0; c <= r1 && k > 0 && k < 1300; ++c) k += unsigned(c * 16 + 16) <= n ? sprintf_s(line + k, sizeof line - k, " c%d %.4f %.4f %.4f %.4f", c, f[c * 4], f[c * 4 + 1], f[c * 4 + 2], f[c * 4 + 3]) : 0;
    BVR_LOG("%s", line);
}
// PSPROBE v3: the GPU's own copy of a constant buffer (staging read-back) - proves the shadow copy is current.
void gpu_rows(ID3D11DeviceContext* ctx, ID3D11Buffer* b, int r0, int r1, const char* tag) {
    if (!b) return; D3D11_BUFFER_DESC bd{}; b->GetDesc(&bd); ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (!dev) return;
    D3D11_BUFFER_DESC sd{}; sd.ByteWidth = bd.ByteWidth; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Buffer* st = nullptr; if (FAILED(dev->CreateBuffer(&sd, nullptr, &st)) || !st) { dev->Release(); return; } dev->Release();
    { bvr::frame_inspector::ScopedSuppress sup; ctx->CopyResource(st, b); }
    D3D11_MAPPED_SUBRESOURCE m{}; if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) { const float* f = static_cast<const float*>(m.pData);
        char line[1400]; int k = sprintf_s(line, "[ac4 psprobe]   %s GPU copy:", tag);
        for (int c = r0; c <= r1 && unsigned(c * 16 + 16) <= bd.ByteWidth && k > 0 && k < 1300; ++c) k += sprintf_s(line + k, sizeof line - k, " c%d %.4f %.4f %.4f %.4f", c, f[c * 4], f[c * 4 + 1], f[c * 4 + 2], f[c * 4 + 3]);
        ctx->Unmap(st, 0); BVR_LOG("%s", line); }
    st->Release();
}
void ps_probe(ID3D11DeviceContext* ctx) {
    if (psProbeLeft.load(std::memory_order_relaxed) <= 0) return;
    bvr::frame_inspector::set_cb_shadow(true);   /* self-arming: the shadow must be on BEFORE the frame's uploads; values from the next frame on are valid */
    const uint32_t ph = cur_ph(ctx); if (ph != psProbePs.load()) return;
    if (psProbeR0.load() >= 0) {
        const int r0 = psProbeR0.load(), r1 = std::max(r0, psProbeR1.load());
        ID3D11Buffer* b[5]{}; ctx->VSGetConstantBuffers(0, 1, &b[0]); ctx->HSGetConstantBuffers(0, 1, &b[1]); ctx->DSGetConstantBuffers(0, 1, &b[2]); ctx->GSGetConstantBuffers(0, 1, &b[3]); ctx->PSGetConstantBuffers(0, 1, &b[4]);
        ID3D11GeometryShader* gs = nullptr; ctx->GSGetShader(&gs, nullptr, nullptr); ID3D11DomainShader* dsh = nullptr; ctx->DSGetShader(&dsh, nullptr, nullptr);
        BVR_LOG("[ac4 psprobe] ps %08X vs %08X eye %d | gs %p (%08X) ds %p (%08X) | camera now (eye frame): see [ac4 eyepos]", ph, cur_vh(ctx), ::bvr::aa::native::render_eye(), (void*)gs, hash_of(gs), (void*)dsh, hash_of(dsh));
        if (gs) gs->Release(); if (dsh) dsh->Release();
        const char* tags[5] = {"VS", "HS", "DS", "GS", "PS"};
        gpu_rows(ctx, b[4], r0, r1, "PS cb0");
        for (int i = 0; i < 5; ++i) { stage_rows(tags[i], b[i], r0, r1); if (b[i]) b[i]->Release(); }
        { ID3D11Buffer* d4[4]{}; ctx->DSGetConstantBuffers(0, 4, d4); const char* dt[4] = {"DS cb0", "DS cb1", "DS cb2", "DS cb3"};   // HSDSDUMP: every DS slot
          for (int i = 1; i < 4; ++i) if (d4[i]) stage_rows(dt[i], d4[i], 0, 15); for (auto* x : d4) if (x) x->Release(); }
        float pos[3]{}, eye[9]{}, game[9]{}; if (::bvr::aa::native::camera_axes(eye, game, pos)) BVR_LOG("[ac4 psprobe]   eye pos %.3f %.3f %.3f | eye fwd %.4f %.4f %.4f | game fwd %.4f %.4f %.4f", pos[0], pos[1], pos[2], eye[3], eye[4], eye[5], game[3], game[4], game[5]);
        --psProbeLeft; return;
    }
    ID3D11Buffer* b = nullptr; ctx->PSGetConstantBuffers(0, 1, &b); if (!b) { BVR_LOG("[ac4 psprobe] ps %08X: no cb0", ph); --psProbeLeft; return; }
    D3D11_BUFFER_DESC bd{}; b->GetDesc(&bd); ID3D11Buffer* vb = nullptr; ctx->VSGetConstantBuffers(0, 1, &vb);
    static float f[1024]; const unsigned n = bvr::frame_inspector::cb_shadow(b, f, sizeof f); b->Release(); const bool same = vb == b; if (vb) vb->Release();
    char line[900]; int k = sprintf_s(line, "[ac4 psprobe] ps %08X vs %08X eye %d | cb0 %u bytes usage %d shadow %u%s |", ph, cur_vh(ctx), ::bvr::aa::native::render_eye(), bd.ByteWidth, int(bd.Usage), n, same ? " (= VS cb0)" : "");
    for (int c = 16; c <= 24 && k > 0 && k < 800; ++c) k += (unsigned(c * 16 + 16) <= n) ? sprintf_s(line + k, sizeof line - k, " c%d %.4f %.4f %.4f %.4f", c, f[c * 4], f[c * 4 + 1], f[c * 4 + 2], f[c * 4 + 3]) : sprintf_s(line + k, sizeof line - k, " c%d -", c);
    BVR_LOG("%s", line); --psProbeLeft;
}
void cb_probe(ID3D11DeviceContext* ctx) {
    ps_probe(ctx);
    if (cbProbeLeft.load(std::memory_order_relaxed) <= 0) return;
    const uint32_t h = cur_vh(ctx);
    if (h != cbProbeVs.load()) return;
    const uint32_t ph = cur_ph(ctx);
    ID3D11Buffer* b = nullptr; ctx->VSGetConstantBuffers(0, 1, &b); if (!b) { BVR_LOG("[ac4 cbprobe] vs %08X: no cb0", h); --cbProbeLeft; return; }
    D3D11_BUFFER_DESC bd{}; b->GetDesc(&bd);
    static float f[1024]; const unsigned n = bvr::frame_inspector::cb_shadow(b, f, sizeof f); b->Release();
    auto row = [&](int c) { char t[96]; if (unsigned(c * 16 + 16) <= n) sprintf_s(t, "c%d %.4f %.4f %.4f %.4f", c, f[c * 4], f[c * 4 + 1], f[c * 4 + 2], f[c * 4 + 3]); else sprintf_s(t, "c%d -", c); return std::string(t); };
    { ID3D11Buffer* pb = nullptr; ctx->PSGetConstantBuffers(0, 1, &pb); static float g[1024]; const unsigned pn = pb ? bvr::frame_inspector::cb_shadow(pb, g, sizeof g) : 0; if (pb) pb->Release();
      if (pn >= 656) BVR_LOG("[ac4 cbprobe] ps %08X eye %d: PS g_EyePosition (c40) %.4f %.4f %.4f | VS eye (c16) %.4f %.4f %.4f", ph, ::bvr::aa::native::render_eye(), g[160], g[161], g[162], n >= 272 ? f[64] : 0.f, n >= 272 ? f[65] : 0.f, n >= 272 ? f[66] : 0.f); }
    BVR_LOG("[ac4 cbprobe] vs %08X ps %08X eye %d | cb0 %u bytes usage %d, shadow %u bytes | %s | %s | %s | %s | %s %s %s %s | aim %s | pos %s", h, ph, ::bvr::aa::native::render_eye(),
        bd.ByteWidth, int(bd.Usage), n, row(16).c_str(), row(23).c_str(), row(24).c_str(), row(25).c_str(), row(41).c_str(), row(42).c_str(), row(43).c_str(), row(44).c_str(), row(39).c_str(), row(40).c_str());
    --cbProbeLeft;
}
// MENUSHIFT v2 (2026-11-25, trace re/trace_pause.txt): the pause / map menu is drawn INSIDE the 3D scene target with its own
// g_WorldViewProj, the same for both eyes (vs 2FF7CEC1 distance-field text, 9805599B panels / icons, DC785EEE; ps with g_ConstColor).
// Each such draw gets the viewport TRANSLATED by this eye's offset (native::menu_ui_shift); the next other draw gets the game's back.
std::atomic<bool> menuDrawShift{false}; std::atomic<unsigned> menuDrawsShifted{};   /* restored before instanced draws too (03:30); JJ 03:27 background break = viewport leaked into instanced draws */
void menu_draw(ID3D11DeviceContext* ctx) {
    static D3D11_VIEWPORT orig{}, shifted{}; static bool active = false;
    const bool on = menuDrawShift.load(std::memory_order_relaxed) && ::bvr::aa::native::menu_now() && ::bvr::aa::native::render_eye() != 0;
    if (!on && !active) return;
    bool isMenu = false;
    if (on) { const uint32_t h = cur_vh(ctx);
              isMenu = h == 0x2FF7CEC1u || h == 0x9805599Bu || h == 0xDC785EEEu; }
    D3D11_VIEWPORT cur{}; UINT nv = 1; ctx->RSGetViewports(&nv, &cur); if (!nv) return;
    const D3D11_VIEWPORT base = active && !memcmp(&cur, &shifted, sizeof cur) ? orig : cur;
    if (isMenu) {
        float dx = 0, dy = 0;
        if (!::bvr::aa::native::menu_ui_shift(unsigned(base.Width + .5f), unsigned(base.Height + .5f), dx, dy)) { if (active) { ctx->RSSetViewports(1, &orig); active = false; } return; }
        shifted = base; shifted.TopLeftX += dx; shifted.TopLeftY += dy; orig = base;
        if (memcmp(&cur, &shifted, sizeof cur)) ctx->RSSetViewports(1, &shifted);
        active = true; ++menuDrawsShifted;
    } else if (active) { ctx->RSSetViewports(1, &base); active = false; }
}
// MENUCLIP (2026-11-26, after two failed viewport shifts; looked up again: memory menu-viewport-shift-leaks, VR_HUD_GUIDE §4).
// Root cause of the "leak": v2 picked menu draws by VERTEX shader, and vs 2FF7CEC1 / 9805599B / DC785EEE also draw background pieces;
// MENUHIDE proved the PIXEL shaders 5A4943EE (text) / 6103591D (panels) / C8795E41 (icons) / 6C3B52D8 (headings) are menu-only.
// So: pick by pixel shader, and move the piece per eye in CLIP space through a copy of its VS cb0 (g_WorldViewProj at offset 656:
// o0.x = v.c41, o0.w = v.c44 -> c41 += ndc_dx * c44, c42 += ndc_dy * c44). We issue the draw ourselves and put the game's buffer,
// and scissor, back right after - no pipeline state survives the draw. The rows are read from the cb shadow, armed only while a menu
// is up. Offset = native::menu_ui_shift (point at the panel's HUD distance; `aa ac4 menushift room` = fixed in the room).
std::atomic<bool> menuClip{false}; std::atomic<unsigned> mclDraws{}, mclNoShadow{}, mclOther{};
ID3D11Buffer* mclCopy{}; unsigned mclCopySize{}; ID3D11Buffer* mclRows{}; bool mclShadowOn{}; ULONGLONG mclLastMenu{};
bool menu_clip(ID3D11DeviceContext* ctx, unsigned count) {
    if (!menuClip.load(std::memory_order_relaxed)) return false;
    const ULONGLONG now = GetTickCount64();
    if (!::bvr::aa::native::menu_now() || ::bvr::aa::native::render_eye() == 0) {
        if (mclShadowOn && now - mclLastMenu > 1000) { mclShadowOn = false; if (mcLearned) bvr::frame_inspector::set_cb_shadow(false); }
        return false;
    }
    mclLastMenu = now;
    if (!mclShadowOn) { mclShadowOn = true; bvr::frame_inspector::set_cb_shadow(true); }
    const uint32_t ph = cur_ph(ctx);
    if (ph != 0x5A4943EEu && ph != 0x6103591Du && ph != 0xC8795E41u && ph != 0x6C3B52D8u) return false;
    const uint32_t vh = cur_vh(ctx);
    if (vh != 0x2FF7CEC1u && vh != 0x9805599Bu && vh != 0xDC785EEEu) { if (mclOther.fetch_add(1) < 3) BVR_LOG("[ac4 menuclip] menu ps %08X with unknown vs %08X - left as the game", ph, vh); return false; }
    D3D11_VIEWPORT vp{}; UINT nv = 1; ctx->RSGetViewports(&nv, &vp); if (!nv || vp.Width < 2 || vp.Height < 2) return false;
    float dx = 0, dy = 0; if (!::bvr::aa::native::menu_ui_shift(unsigned(vp.Width + .5f), unsigned(vp.Height + .5f), dx, dy)) return false;
    ID3D11Buffer* b = nullptr; ctx->VSGetConstantBuffers(0, 1, &b); if (!b) return false;
    D3D11_BUFFER_DESC bd{}; b->GetDesc(&bd); if (bd.ByteWidth < 720 || bd.ByteWidth > 4096) { b->Release(); return false; }
    static float f[1024]; if (bvr::frame_inspector::cb_shadow(b, f, sizeof f) < 720) { b->Release(); ++mclNoShadow; return false; }
    const float nx = 2.f * dx / vp.Width, ny = -2.f * dy / vp.Height;
    const float sc0 = ::bvr::aa::native::menu_ui_scale();   // MENUSIZE: shrink about the picture centre, then move to the anchor
    float rows[8]; for (int k = 0; k < 4; ++k) { rows[k] = sc0 * f[164 + k] + nx * f[176 + k]; rows[4 + k] = sc0 * f[168 + k] + ny * f[176 + k]; }
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (!dev) { b->Release(); return false; }
    if (mclCopy && mclCopySize != bd.ByteWidth) { mclCopy->Release(); mclCopy = nullptr; }
    if (!mclCopy) { D3D11_BUFFER_DESC nd{}; nd.ByteWidth = bd.ByteWidth; nd.Usage = D3D11_USAGE_DEFAULT; nd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; dev->CreateBuffer(&nd, nullptr, &mclCopy); mclCopySize = bd.ByteWidth; }
    if (!mclRows) { D3D11_BUFFER_DESC nd{}; nd.ByteWidth = 32; nd.Usage = D3D11_USAGE_DEFAULT; nd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; dev->CreateBuffer(&nd, nullptr, &mclRows); }
    dev->Release(); if (!mclCopy || !mclRows) { b->Release(); return false; }
    ID3D11RasterizerState* rs = nullptr; ctx->RSGetState(&rs); D3D11_RASTERIZER_DESC rd{}; if (rs) { rs->GetDesc(&rd); rs->Release(); }
    D3D11_RECT sc[1]{}; UINT ns = 1; if (rd.ScissorEnable) ctx->RSGetScissorRects(&ns, sc); else ns = 0;
    bool indexed = false; unsigned start = 0; int basev = 0; bvr::frame_inspector::draw_args(&indexed, &start, &basev);
    { bvr::frame_inspector::ScopedSuppress sup;
      ctx->UpdateSubresource(mclRows, 0, nullptr, rows, 0, 0); ctx->CopyResource(mclCopy, b);
      D3D11_BOX box{0, 0, 0, 32, 1, 1}; ctx->CopySubresourceRegion(mclCopy, 0, 656, 0, 0, mclRows, 0, &box);
      ctx->VSSetConstantBuffers(0, 1, &mclCopy);
      if (ns) { const float cx = vp.TopLeftX + vp.Width * .5f, cy = vp.TopLeftY + vp.Height * .5f;
                auto mx = [&](LONG v) { return LONG(std::lround(cx + (v - cx) * sc0 + dx)); }; auto my = [&](LONG v) { return LONG(std::lround(cy + (v - cy) * sc0 + dy)); };
                D3D11_RECT s2{mx(sc[0].left), my(sc[0].top), mx(sc[0].right), my(sc[0].bottom)}; ctx->RSSetScissorRects(1, &s2); }
      if (indexed) ctx->DrawIndexed(count, start, basev); else ctx->Draw(count, start);
      ctx->VSSetConstantBuffers(0, 1, &b);
      if (ns) ctx->RSSetScissorRects(1, sc); }
    b->Release();
    if (mclDraws.fetch_add(1) < 4) BVR_LOG("[ac4 menuclip] scale %.3f eye %d ps %08X vs %08X: shift %.1f, %.1f px (ndc %.4f, %.4f) w-row %.4f %.4f %.4f %.4f%s", sc0, ::bvr::aa::native::render_eye(), ph, vh, dx, dy, nx, ny, f[176], f[177], f[178], f[179], ns ? " +scissor" : "");
    return true;
}
// MENUSHEET v3: menu-shader draws outside the UI scope (cursor, "simulation paused" line) go onto the menu panel too.
// v3 BROKE the menus (JJ 2026-11-25: pause / map "going into a 2D window ... I can't see any HUD elements"): menu shaders outside the UI
// scope also draw the hologram backdrop, which then covered the panel. Off by default; `aa fx menuloose on|off` for a narrower retry.
std::atomic<bool> menuLoose{false};   // v2 BROKE pause + map (JJ 2026-11-25 02:48) - off; trace only
// MENUTEXT (2026-11-25 census, LIVE HEADSET): text draws vs 2FF7CEC1 + ps 5A4943EE per frame: gameplay ~2, pause ~44, map ~84.
std::atomic<unsigned> menuTextDraws{}, menuPanelDraws{};   // MAPSHAPE census: panel draws per L frame gameplay ~52, pause ~62, map ~187
void count_menu_text(ID3D11DeviceContext* ctx) {
    const uint32_t ph = cur_ph(ctx);
    if (ph == 0xB44DE891u) { menuPanelDraws.fetch_add(1, std::memory_order_relaxed); return; }   // MAPSHAPE v2: map terrain tiles (~17/frame in the map, none in the pause)
    if (ph != 0x5A4943EEu) return;
    const uint32_t vh = cur_vh(ctx);
    if (ph == 0x5A4943EEu && vh == 0x2FF7CEC1u) menuTextDraws.fetch_add(1, std::memory_order_relaxed);

}
// MAPEDGES (2026-11-25, JJ: "put all the text HUD elements on the map to the top and bottom. Only the parts that stay there permanently,
// not all the icons"): with the taller map box (MAPSHAPE) the map tiles fill the panel but the fixed bars stay at the 16:9 band edges
// (trace re/map_uitrace.txt: top bar y 0.66..0.79, bottom prompts y -0.53..-0.60 in the box's NDC). Pieces of the menu text / panel
// shaders whose centre lies in those strips move out by the band difference (1 - A / (16/9)) through the viewport. `aa fx mapedges on|off`.
std::atomic<bool> mapEdges{true}; std::atomic<unsigned> mapEdgeMoves{}; std::atomic<bool> mapVig{true}; std::atomic<unsigned> mapVigDraws{}; std::atomic<float> mapVigScale{1.2f}, mapVigShift{0.f}, mapEdgeTop{0.f}, mapEdgeBottom{-.33f};   // JJ 2026-11-25: vignette 2/3/4 all right -> 1.2; bottom bar lower   // MAPVIG live tuning
// MAPFOG (2026-11-25, JJ: "the top and the bottom of the vignette can be moved to the top and bottom of our now square window"): the map
// terrain ps B44DE891 fades its edges with FOGTexture (t3) sampled at the SCREEN position: uv = v0.xy * g_VPosToUV.xy + g_VPosToUV.zw
// (cb0 offset 304, re/shaders/ps_B44DE891.dxbc.txt), set by the game for its 16:9 screen. For those draws the y mapping is squeezed by
// mapFog about the picture centre: the fade reaches the taller panel's top and bottom. `aa fx mapfog <k>` (1 = as the game, default .75).
std::atomic<float> mapFog{1.f}; std::atomic<unsigned> mapFogDraws{}; ID3D11Buffer* mfCopy{}; unsigned mfCopySize{}; ID3D11Buffer* mfRow{};   // mapFog default off: no visible effect (2026-11-25 test)
bool map_fog(ID3D11DeviceContext* ctx, unsigned n) {
    const float k = mapFog.load(std::memory_order_relaxed);
    if (k == 1.f || !bvr::ac4::hud::ui_bound() || !::bvr::aa::native::map_now()) return false;
    const uint32_t ph = cur_ph(ctx);
    if (ph != 0xB44DE891u) return false;
    ID3D11Buffer* b = nullptr; ctx->PSGetConstantBuffers(0, 1, &b); if (!b) { static std::atomic<unsigned> nb{}; if (nb.fetch_add(1) < 2) BVR_LOG("[ac4 fx] MAPFOG: the map shader has no constant buffer bound"); return false; }
    D3D11_BUFFER_DESC bd{}; b->GetDesc(&bd); if (bd.ByteWidth < 320 || bd.ByteWidth > 8192) { b->Release(); return false; }
    static float f[2048]; const unsigned got = bvr::frame_inspector::cb_shadow(b, f, sizeof f);
    if (got < 320) { static std::atomic<unsigned> miss{}; if (miss.fetch_add(1) < 3) BVR_LOG("[ac4 fx] MAPFOG: no copy of the map shader's constants (%u bytes, buffer %u) - left as the game", got, bd.ByteWidth); b->Release(); return false; }
    D3D11_VIEWPORT o{}; UINT nv = 1; ctx->RSGetViewports(&nv, &o); if (!nv || o.Height < 2) { b->Release(); return false; }
    float row[4] = {f[76], f[77], f[78], f[79]};
    const float cy = o.TopLeftY + o.Height * .5f, c = cy * row[1] + row[3];   // uv at the picture centre stays
    row[1] *= k; row[3] = c - cy * row[1];
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (!dev) { b->Release(); return false; }
    if (mfCopy && mfCopySize != bd.ByteWidth) { mfCopy->Release(); mfCopy = nullptr; }
    if (!mfCopy) { D3D11_BUFFER_DESC nd{}; nd.ByteWidth = bd.ByteWidth; nd.Usage = D3D11_USAGE_DEFAULT; nd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; dev->CreateBuffer(&nd, nullptr, &mfCopy); mfCopySize = bd.ByteWidth; }
    if (!mfRow) { D3D11_BUFFER_DESC nd{}; nd.ByteWidth = 16; nd.Usage = D3D11_USAGE_DEFAULT; nd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; dev->CreateBuffer(&nd, nullptr, &mfRow); }
    dev->Release(); if (!mfCopy || !mfRow) { b->Release(); return false; }
    bool indexed = false; unsigned start = 0; int basev = 0; bvr::frame_inspector::draw_args(&indexed, &start, &basev);
    { bvr::frame_inspector::ScopedSuppress sup;
      ctx->UpdateSubresource(mfRow, 0, nullptr, row, 0, 0); ctx->CopyResource(mfCopy, b);
      D3D11_BOX box{0, 0, 0, 16, 1, 1}; ctx->CopySubresourceRegion(mfCopy, 0, 304, 0, 0, mfRow, 0, &box);
      ctx->PSSetConstantBuffers(0, 1, &mfCopy);
      bvr::ac4::hud::pre_draw(ctx);
      if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);
      bvr::ac4::hud::post_draw(ctx);
      ctx->PSSetConstantBuffers(0, 1, &b); }
    b->Release();
    if (mapFogDraws.fetch_add(1) < 2) BVR_LOG("[ac4 fx] MAPFOG: VPosToUV %.5f %.5f %.4f %.4f -> y x%.2f", f[76], f[77], f[78], f[79], k);
    return true;
}
bool map_edges(ID3D11DeviceContext* ctx, unsigned n) {
    if (!mapEdges.load(std::memory_order_relaxed) || !bvr::ac4::hud::ui_bound() || !::bvr::aa::native::map_now()) return false;
    const float A = ::bvr::aa::native::map_aspect(); if (!(A > .5f && A < 1.77f)) return false;
    const uint32_t ph = cur_ph(ctx);
    if (ph != 0x5A4943EEu && ph != 0x6103591Du) return false;
    float c0[184]{}; ID3D11Buffer* b0 = nullptr; ctx->VSGetConstantBuffers(0, 1, &b0); const unsigned got = b0 ? bvr::frame_inspector::cb_shadow(b0, c0, sizeof c0) : 0; if (b0) b0->Release();
    if (got < 720) return false;
    float v[4][3]{}; if (ui_vertices(ctx, v) != 4) return false;
    const float* m = c0 + 164; float lo = 9, hi = -9, xl = 9, xh = -9;
    for (int i = 0; i < 4; ++i) { const float cw = m[12] * v[i][0] + m[13] * v[i][1] + m[14] * v[i][2] + m[15]; if (std::fabs(cw) < 1e-6f) return false;
        const float y = (m[4] * v[i][0] + m[5] * v[i][1] + m[6] * v[i][2] + m[7]) / cw, x = (m[0] * v[i][0] + m[1] * v[i][1] + m[2] * v[i][2] + m[3]) / cw;
        lo = std::fmin(lo, y); hi = std::fmax(hi, y); xl = std::fmin(xl, x); xh = std::fmax(xh, x); }
    const float band0 = A / (16.f / 9.f);
    // MAPVIG (2026-11-25, JJ: the map's vignette "still 16:9"; MAPFOG k 1.0 / .75 / .5 / 1.33 gave pixel-identical sheets = the screen fog is
    // not it): the darkening is full-width panel pieces (ps 6103591D, trace: x -1..1) laid out for the 16:9 band. They are stretched
    // vertically by 1 / band about the centre so their edges meet the taller panel's. `aa fx mapvig on|off`.
    if (xh - xl > 1.8f && ph == 0x6103591Du && mapVig.load(std::memory_order_relaxed)) {
        D3D11_VIEWPORT o{}; UINT nv = 1; ctx->RSGetViewports(&nv, &o); if (!nv || o.Height < 2) return false;
        D3D11_VIEWPORT q = o; q.Height = o.Height / band0 * mapVigScale.load(); q.TopLeftY = o.TopLeftY - (q.Height - o.Height) * .5f + mapVigShift.load() * .5f * o.Height;
        ID3D11RasterizerState* rs = nullptr; ctx->RSGetState(&rs); D3D11_RASTERIZER_DESC rd{}; if (rs) { rs->GetDesc(&rd); rs->Release(); }
        D3D11_RECT sc[1]{}; UINT ns = 1; if (rd.ScissorEnable) ctx->RSGetScissorRects(&ns, sc); else ns = 0;
        bool indexed = false; unsigned start = 0; int basev = 0; bvr::frame_inspector::draw_args(&indexed, &start, &basev);
        { bvr::frame_inspector::ScopedSuppress sup;
          ctx->RSSetViewports(1, &q);
          if (ns) { D3D11_RECT s2 = sc[0]; s2.top = LONG(q.TopLeftY); s2.bottom = LONG(q.TopLeftY + q.Height); ctx->RSSetScissorRects(1, &s2); }
          bvr::ac4::hud::pre_draw(ctx);
          if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);
          bvr::ac4::hud::post_draw(ctx);
          ctx->RSSetViewports(1, &o); if (ns) ctx->RSSetScissorRects(1, sc); }
        if (mapVigDraws.fetch_add(1) < 3) BVR_LOG("[ac4 fx] MAPVIG: full-width panel y %.2f..%.2f stretched x%.2f", lo, hi, 1.f / band0);
        return true;
    }
    if (hi - lo > .3f || xh - xl > 1.2f) return false;   // bars' pieces are small; the zoom slider / big panels stay
    const float cy = (lo + hi) * .5f, band = band0, d = 1.f - band;
    float dy = 0; if (cy > band - .25f && cy < band + .06f) dy = mapEdgeTop.load() != 0.f ? mapEdgeTop.load() : d; else if (cy < -(band - .25f) && cy > -(band + .06f)) dy = mapEdgeBottom.load() != 0.f ? mapEdgeBottom.load() : -d;
    if (dy == 0) return false;
    D3D11_VIEWPORT o{}; UINT nv = 1; ctx->RSGetViewports(&nv, &o); if (!nv || o.Height < 2) return false;
    D3D11_VIEWPORT q = o; q.TopLeftY -= dy * .5f * o.Height;
    ID3D11RasterizerState* rs = nullptr; ctx->RSGetState(&rs); D3D11_RASTERIZER_DESC rd{}; if (rs) { rs->GetDesc(&rd); rs->Release(); }
    D3D11_RECT sc[1]{}; UINT ns = 1; if (rd.ScissorEnable) ctx->RSGetScissorRects(&ns, sc); else ns = 0;
    bool indexed = false; unsigned start = 0; int basev = 0; bvr::frame_inspector::draw_args(&indexed, &start, &basev);
    { bvr::frame_inspector::ScopedSuppress sup;
      ctx->RSSetViewports(1, &q);
      if (ns) { const LONG sh = LONG(std::lround(dy * .5f * o.Height)); D3D11_RECT s2 = sc[0]; s2.top -= sh; s2.bottom -= sh; ctx->RSSetScissorRects(1, &s2); }
      bvr::ac4::hud::pre_draw(ctx);
      if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);
      bvr::ac4::hud::post_draw(ctx);
      ctx->RSSetViewports(1, &o); if (ns) ctx->RSSetScissorRects(1, sc); }
    if (mapEdgeMoves.fetch_add(1) < 3) BVR_LOG("[ac4 fx] MAPEDGES: bar piece at y %.2f moved %+.2f", cy, dy);
    return true;
}
// MENULOOSE v2 (2026-11-25, JJ: "on the pause screen, the bottom text saying resume simulation is still stuck to the headset movements"):
// v1 moved EVERY menu-shader piece outside the UI step onto the panel and caught the full-screen hologram backdrop. v2 moves only SMALL
// pieces (screen box from the first quad through the UI matrix at VS cb0 c41, as MAPEDGES): width <= looseW and height <= looseH (NDC).
// `aa fx menuloose on|off`, `aa fx loosebox <w> <h>` live, `aa fx loosetrace <n>` logs the next n candidates (box, verts, decision).
std::atomic<float> looseW{1.2f}, looseH{.3f}; std::atomic<int> looseTrace{0};
bool menu_loose(ID3D11DeviceContext* ctx, unsigned n) {
    if (!menuLoose.load(std::memory_order_relaxed) || !::bvr::aa::native::menu_now() || bvr::ac4::hud::ui_bound()) return false;
    const uint32_t ph = cur_ph(ctx);
    if (ph != 0x5A4943EEu && ph != 0x6103591Du && ph != 0xC8795E41u && ph != 0x6C3B52D8u && ph != 0x47447975u) return false;
    const uint32_t vh = cur_vh(ctx);
    if (vh != 0x2FF7CEC1u && vh != 0x9805599Bu && vh != 0xDC785EEEu) return false;
    float c0[184]{}; ID3D11Buffer* b0 = nullptr; ctx->VSGetConstantBuffers(0, 1, &b0); const unsigned got = b0 ? bvr::frame_inspector::cb_shadow(b0, c0, sizeof c0) : 0; if (b0) b0->Release();
    float v[4][3]{}; const int nv = got >= 720 ? ui_vertices(ctx, v) : 0;
    float lo = 9, hi = -9, xl = 9, xh = -9; bool boxOk = nv == 4;
    if (boxOk) { const float* m = c0 + 164;
        for (int i = 0; i < 4 && boxOk; ++i) { const float cw = m[12] * v[i][0] + m[13] * v[i][1] + m[14] * v[i][2] + m[15]; if (std::fabs(cw) < 1e-6f) { boxOk = false; break; }
            const float y = (m[4] * v[i][0] + m[5] * v[i][1] + m[6] * v[i][2] + m[7]) / cw, x = (m[0] * v[i][0] + m[1] * v[i][1] + m[2] * v[i][2] + m[3]) / cw;
            lo = std::fmin(lo, y); hi = std::fmax(hi, y); xl = std::fmin(xl, x); xh = std::fmax(xh, x); } }
    const bool fits = boxOk && (xh - xl) <= looseW.load(std::memory_order_relaxed) && (hi - lo) <= looseH.load(std::memory_order_relaxed);
    if (looseTrace.load(std::memory_order_relaxed) > 0 && looseTrace.fetch_sub(1) > 0)
        BVR_LOG("[ac4 loose] eye %d vs %08X ps %08X n %u cb %u quad %d box x %.2f..%.2f y %.2f..%.2f -> %s", ::bvr::aa::native::render_eye(), vh, ph, n, got, nv,
                xl, xh, lo, hi, fits ? "panel" : "left in the eyes");
    if (!fits) return false;
    return bvr::ac4::hud::menu_piece_to_sheet(ctx, n);
}
// NOCURSOR (2026-11-25, JJ: "the mouse icon ... on the right can be removed"): in menus the only menu-shader piece outside the UI step
// besides the full-width 6103591D panels is vs 2FF7CEC1 + ps 47447975, one 6-vertex quad per eye frame (MENULOOSE trace 02:52) = the
// cursor, drawn into the eyes. Skipped while a menu is up (ps 47447975 alone also runs post passes: never skip it by PS only).
// `aa fx nocursor on|off`, ini NoCursor.
std::atomic<bool> noCursor{true}; std::atomic<unsigned> noCursorSkips{};
bool cursor_skip(ID3D11DeviceContext* ctx, unsigned n) {
    if (!noCursor.load(std::memory_order_relaxed) || n != 6 || !::bvr::aa::native::menu_now() || bvr::ac4::hud::ui_bound()) return false;
    const uint32_t ph = cur_ph(ctx);
    if (ph != 0x47447975u) return false;
    const uint32_t vh = cur_vh(ctx);
    if (vh != 0x2FF7CEC1u) return false;
    if (noCursorSkips.fetch_add(1) == 0) BVR_LOG("[ac4 fx] NOCURSOR: menu cursor hidden"); return true;
}
// LIGHTFIX (2026-11-26, JJ: lantern light on NPCs "different in each eye", steady, resolves up close; LANTERN2 captures: identical
// with one camera + one lens, still left/right with one position + each eye's own lens = the LENS). The game's 52 shadow-mask shaders
// (30 local-light tShadowMap, 20 sun tShadowMapArray, 2 others; Global_Constants cb0, re/shaders_asm) rebuild each pixel's view
// position as |z| * ndc * InvProjection + row 3 - no term for an off-centre lens - but first apply NVIDIA 3D Vision's fix-up:
// clip.x += sep * (w - conv), sep / conv = tStereoFixUp (t10) texel (0.0625, 0.5) .zw. That IS an off-axis shift: on exact-lens eye
// frames, bind our own 8x1 fix-up texture holding (0, 0, s * P20, 0) so the engine corrects its own shadow lookups (horizontal; the
// vertical P21 is the same in both eyes). `aa fx lightfix 0|1|2` = off | +P20 | -P20 (ini LightFix).
constexpr uint32_t kFixupPs[] = {0x004769F8u, 0x0391995Eu, 0x09A2ACABu, 0x13729765u, 0x1A3628CBu, 0x1AFAE1A7u, 0x1E7D876Bu, 0x22926715u, 0x234F5951u,
    0x2A80AF93u, 0x32B0B192u, 0x3D44054Au, 0x417BE4F0u, 0x431E0AB2u, 0x45EF1CA4u, 0x559EF6ADu, 0x567C8F99u, 0x5D068A52u, 0x65B3B36Eu, 0x663336BCu,
    0x681B8A1Eu, 0x69517EDDu, 0x6B016E1Du, 0x6EE4CED9u, 0x6FDCC07Bu, 0x755B365Cu, 0x76547E91u, 0x783DF36Du, 0x7E3F5133u, 0x827C6D78u, 0x84E35CAAu,
    0x86A85CEEu, 0x8C4CD217u, 0x8DAEFC9Eu, 0x8ECACF9Cu, 0xAACA9970u, 0xB5D324D2u, 0xBB2E688Du, 0xBD88CB66u, 0xBD8976FFu, 0xC27A5B15u, 0xC8A9954Fu,
    0xCB140721u, 0xD79D56FFu, 0xDDFE3C9Cu, 0xEA7EB2F8u, 0xEC0D0A2Eu, 0xEEF105CEu, 0xF18F67F4u, 0xF47B6110u, 0xF852E3FAu, 0xF8E5F4C0u};
std::atomic<int> lightFix{0};   /* default off until the sign is judged in the headset */ std::atomic<unsigned> lfBinds{}, lfForeign{}, lfDraws{};
ID3D11Texture2D* lfTex = nullptr; ID3D11ShaderResourceView* lfSrv = nullptr; float lfLast = 1e9f; bool lfFailed = false; ID3D11Resource* lfGame = nullptr;
void light_fixup(ID3D11DeviceContext* ctx) {
    const int m = lightFix.load(std::memory_order_relaxed); if (!m || lfFailed) return;
    float sh[2]; if (!::bvr::aa::native::lens_shift(sh)) return;
    const uint32_t ph = cur_ph(ctx); if (!ph || !std::binary_search(std::begin(kFixupPs), std::end(kFixupPs), ph)) return;
    ++lfDraws;
    ID3D11ShaderResourceView* cur = nullptr; ctx->PSGetShaderResources(10, 1, &cur);
    if (cur) {   // leave anything that is not a tiny one-row fix-up texture alone (log it)
        ID3D11Resource* r = nullptr; cur->GetResource(&r); bool ok = r == lfTex;
        if (!ok && r) { D3D11_RESOURCE_DIMENSION dim{}; r->GetType(&dim);
            if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) { D3D11_TEXTURE2D_DESC d{}; static_cast<ID3D11Texture2D*>(r)->GetDesc(&d); ok = d.Height == 1 && d.Width <= 64;
                if (ok && r != lfGame) { lfGame = r; BVR_LOG("[ac4 lightfix] game fix-up texture %ux%u format %u at t10", d.Width, d.Height, unsigned(d.Format)); } } }
        if (r) r->Release(); cur->Release();
        if (!ok) { if (lfForeign.fetch_add(1) < 3) BVR_LOG("[ac4 lightfix] ps %08X: t10 holds something else - left", ph); return; }
    }
    if (!lfTex) {
        ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (!dev) { lfFailed = true; return; }
        D3D11_TEXTURE2D_DESC d{}; d.Width = 8; d.Height = 1; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&d, nullptr, &lfTex)) || FAILED(dev->CreateShaderResourceView(lfTex, nullptr, &lfSrv))) { lfFailed = true; BVR_LOG("[ac4 lightfix] could not create the fix-up texture - off"); }
        dev->Release(); if (lfFailed) return;
    }
    const float sep = (m == 2 ? -1.f : 1.f) * sh[0];
    if (sep != lfLast) { float t[8][4]; for (auto& p : t) { p[0] = 0; p[1] = 0; p[2] = sep; p[3] = 0; } ctx->UpdateSubresource(lfTex, 0, nullptr, t, sizeof t, sizeof t); lfLast = sep; }
    ctx->PSSetShaderResources(10, 1, &lfSrv);
    if (lfBinds.fetch_add(1) < 4) BVR_LOG("[ac4 lightfix] eye %d ps %08X: fix-up separation %.4f (mode %d)", ::bvr::aa::native::render_eye(), ph, sep, m);
}
bool draw_skip_inner(ID3D11DeviceContext* ctx, unsigned n) { ::bvr::acb::perf::d3d_call(); menu_draw(ctx); count_menu_text(ctx); if (census.load(std::memory_order_relaxed)) census_draw(ctx, n); if (drop(ctx)) return true; eagle_fix(ctx, n); draw_cache_dirty(); twin_bind(ctx); light_fixup(ctx); cb_probe(ctx); trace_draw(ctx, n); ui_trace(ctx, n); if (map_fog(ctx, n)) return true; if (map_edges(ctx, n)) return true; if (cursor_skip(ctx, n)) return true; if (menu_loose(ctx, n)) return true; if (menu_clip(ctx, n)) return true; if (matcap_draw(ctx, n)) return true; if (marker_draw(ctx, n)) return true; if (godrays_draw(ctx, n)) return true; bvr::ac4::hud::pre_draw(ctx); return false; }
bool draw_skip(ID3D11DeviceContext* ctx, unsigned n) { draw_cache_begin(); const bool r = draw_skip_inner(ctx, n); draw_cache_end(); return r; }
bool draw_indexed_skip_inner(ID3D11DeviceContext* ctx, unsigned n) { ::bvr::acb::perf::d3d_call(); menu_draw(ctx); count_menu_text(ctx); if (census.load(std::memory_order_relaxed)) census_draw(ctx, n); if (drop(ctx)) return true; eagle_fix(ctx, n); draw_cache_dirty(); twin_bind(ctx); light_fixup(ctx); cb_probe(ctx); trace_draw(ctx, n); ui_trace(ctx, n); if (map_fog(ctx, n)) return true; if (map_edges(ctx, n)) return true; if (cursor_skip(ctx, n)) return true; if (menu_loose(ctx, n)) return true; if (menu_clip(ctx, n)) return true; if (matcap_draw(ctx, n)) return true; if (marker_draw(ctx, n)) return true; if (godrays_draw(ctx, n)) return true; bvr::ac4::hud::pre_draw(ctx); return false; }
bool draw_indexed_skip(ID3D11DeviceContext* ctx, unsigned n) { draw_cache_begin(); const bool r = draw_indexed_skip_inner(ctx, n); draw_cache_end(); return r; }
} // namespace

unsigned take_menu_text_draws() { return menuTextDraws.exchange(0, std::memory_order_relaxed); }
unsigned take_menu_panel_draws() { return menuPanelDraws.exchange(0, std::memory_order_relaxed); }
bool install() {
    swprintf_s(settings, L"%s\\ac4vr.ini", log::data_dir());
    for (int k = 0; k < kKinds; ++k) removeKind[k] = GetPrivateProfileIntW(L"AC4VR", kKey[k], 1, settings) != 0;
    markerEyes = GetPrivateProfileIntW(L"AC4VR", L"MarkerEyes", 1, settings) != 0; menuParticlesOff = GetPrivateProfileIntW(L"AC4VR", L"MenuParticlesOff", 1, settings) != 0; loadParticlesOff = GetPrivateProfileIntW(L"AC4VR", L"LoadParticlesOff", 1, settings) != 0; noCursor = GetPrivateProfileIntW(L"AC4VR", L"NoCursor", 1, settings) != 0; markerCard = GetPrivateProfileIntW(L"AC4VR", L"MarkerCard", 1, settings) != 0; godRaysEye = GetPrivateProfileIntW(L"AC4VR", L"GodRaysEye", 0, settings) != 0; lightFix = std::clamp(int(GetPrivateProfileIntW(L"AC4VR", L"LightFix", 0, settings)), 0, 2); noDof = GetPrivateProfileIntW(L"AC4VR", L"NoDof", 1, settings) != 0; bvr::frame_inspector::map_ptr_want(true);   /* MAPSCOPE: armed only inside the UI step */
    zoomOff = GetPrivateProfileIntW(L"AC4VR", L"EagleZoomOff", 1, settings) != 0; warpOff = GetPrivateProfileIntW(L"AC4VR", L"EagleWarpOff", 1, settings) != 0;
    dumpShaders = GetPrivateProfileIntW(L"AC4VR", L"DumpShaders", 0, settings) != 0;
    {   // NOBOKEH (2026-11-24, JJ: loading hologram "dirt on the lens" = bokeh depth-of-field circles; LOADREC): passes hidden from the
        // start, by pixel-shader hash; ini RemovePasses (comma list, default the bokeh composite B365D147; "" = none). `aa fx skip off` clears live.
        wchar_t t[256]{}; GetPrivateProfileStringW(L"AC4VR", L"RemovePasses", L"B365D147", t, 256, settings);
        int n = 0; for (const wchar_t* q = t; *q && n < 8;) { while (*q == L' ' || *q == L',') ++q; if (!*q) break; skipPs[n++] = uint32_t(wcstoul(q, nullptr, 16)); while (*q && *q != L' ' && *q != L',') ++q; }
        skipPsN = n; BVR_LOG("[ac4 fx] RemovePasses: %d pass(es) hidden (%ls)", n, t);
    }
    menuClip = GetPrivateProfileIntW(L"AC4VR", L"MenuClip", 0, settings) != 0;   // MENUCLIP (default off until JJ's headset check)
    matcapGame = GetPrivateProfileIntW(L"AC4VR", L"MatCapGame", 1, settings) != 0;   // MATCAP (cb shadow armed only until the row layout is learned) if (dumpShaders) BVR_LOG("[ac4 fx] DUMPSHADERS on: captures\\shaders");
    // The device vtable is shared by every device of this D3D11 runtime: hook it on a throw-away device (no geo-11 here).
    ID3D11Device* dev = nullptr; D3D_FEATURE_LEVEL fl{};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, nullptr)) || !dev) { BVR_LOG("[ac4 fx] probe device FAILED"); return false; }
    void** v = *reinterpret_cast<void***>(dev);
    const bool ok = MH_CreateHook(v[12], reinterpret_cast<void*>(&createVS), reinterpret_cast<void**>(&createVSO)) == MH_OK &&
                    MH_CreateHook(v[15], reinterpret_cast<void*>(&createPS), reinterpret_cast<void**>(&createPSO)) == MH_OK;
    const bool okStages = MH_CreateHook(v[13], reinterpret_cast<void*>(&createGS), reinterpret_cast<void**>(&createGSO)) == MH_OK &&
                          MH_CreateHook(v[16], reinterpret_cast<void*>(&createHS), reinterpret_cast<void**>(&createHSO)) == MH_OK &&
                          MH_CreateHook(v[17], reinterpret_cast<void*>(&createDS), reinterpret_cast<void**>(&createDSO)) == MH_OK;
    if (ok) { MH_QueueEnableHook(v[12]); MH_QueueEnableHook(v[15]); if (okStages) { MH_QueueEnableHook(v[13]); MH_QueueEnableHook(v[16]); MH_QueueEnableHook(v[17]); } MH_ApplyQueued(); }
    BVR_LOG("[ac4 fx] HSDSDUMP: hull / domain / geometry shader hooks %s", okStages ? "on" : "FAILED");
    dev->Release();
    bvr::frame_inspector::set_draw_skip(&draw_skip);
    bvr::frame_inspector::set_draw_indexed_hook(&draw_indexed_skip);
    bvr::frame_inspector::set_draw_instanced_tap(&census_inst);
    bvr::frame_inspector::set_copy_redirect(&copy_redirect);
    bvr::frame_inspector::set_clear_rtv_redirect(&clear_redirect);
    BVR_LOG("[ac4 fx] shader marking %s; lens flare %s, lens raindrops %s", ok ? "on" : "FAILED", removeKind[kFlare] ? "removed" : "kept", removeKind[kDrops] ? "removed" : "kept");
    return ok;
}
void census_report();
bool command(const char* a) {
    if (!_strnicmp(a, "eagle ", 6)) { const char* x = a + 6; const bool z = !_strnicmp(x, "zoom ", 5), w = !_strnicmp(x, "warp ", 5);
        if (z || w) { const bool on = !_stricmp(x + 5, "on"); (z ? zoomOff : warpOff) = on; WritePrivateProfileStringW(L"AC4VR", z ? L"EagleZoomOff" : L"EagleWarpOff", on ? L"1" : L"0", settings);
            BVR_LOG("[ac4 eagle] %s %s", z ? "glow zoom about the screen centre" : "screen bend", on ? "REMOVED" : "as the game"); return true; } }
    if (!_strnicmp(a, "mapfog ", 7)) { const float k = float(atof(a + 7)); if (!(k > .2f && k <= 2.f)) return false; mapFog = k; BVR_LOG("[ac4 fx] MAPFOG y x%.2f (draws %u)", k, mapFogDraws.load()); return true; }
    if (!_strnicmp(a, "mapedgesadj ", 12)) { float t = 0, b2 = 0; if (sscanf_s(a + 12, "%f %f", &t, &b2) != 2) return false; mapEdgeTop = t; mapEdgeBottom = b2;
        BVR_LOG("[ac4 fx] MAPEDGES top %+.3f bottom %+.3f (0 = the band difference)", t, b2); return true; }
    if (!_strnicmp(a, "mapvigadj ", 10)) { float k = 1, sh = 0; if (sscanf_s(a + 10, "%f %f", &k, &sh) < 1 || !(k > .5f && k < 2.f)) return false; mapVigScale = k; mapVigShift = sh;
        BVR_LOG("[ac4 fx] MAPVIG scale x%.3f shift %+.3f (screen halves, + = down)", k, sh); return true; }
    if (!_stricmp(a, "mapvig on") || !_stricmp(a, "mapvig off")) { mapVig = !_stricmp(a, "mapvig on"); BVR_LOG("[ac4 fx] MAPVIG %s (draws %u)", mapVig.load() ? "on" : "off", mapVigDraws.load()); return true; }
    if (!_stricmp(a, "mapedges on") || !_stricmp(a, "mapedges off")) { mapEdges = !_stricmp(a, "mapedges on"); BVR_LOG("[ac4 fx] MAPEDGES %s (moved %u)", mapEdges.load() ? "on" : "off", mapEdgeMoves.load()); return true; }
    if (!_stricmp(a, "loadparticles on") || !_stricmp(a, "loadparticles off")) { loadParticlesOff = !_stricmp(a, "loadparticles on"); WritePrivateProfileStringW(L"AC4VR", L"LoadParticlesOff", loadParticlesOff ? L"1" : L"0", settings);
        BVR_LOG("[ac4 fx] LOADPARTICLES %s (skipped %u)", loadParticlesOff.load() ? "hidden in loads" : "as the game", menuParticlesSkipped.load()); return true; }
    if (!_stricmp(a, "menuparticles on") || !_stricmp(a, "menuparticles off")) { menuParticlesOff = !_stricmp(a, "menuparticles on"); WritePrivateProfileStringW(L"AC4VR", L"MenuParticlesOff", menuParticlesOff ? L"1" : L"0", settings);
        BVR_LOG("[ac4 fx] MENUPARTICLES %s (skipped %u)", menuParticlesOff.load() ? "hidden in menus" : "as the game", menuParticlesSkipped.load()); return true; }
    if (!_stricmp(a, "nodof on") || !_stricmp(a, "nodof off")) { noDof = !_stricmp(a, "nodof on"); WritePrivateProfileStringW(L"AC4VR", L"NoDof", noDof ? L"1" : L"0", settings); BVR_LOG("[ac4 fx] NODOF %s (removed %u)", noDof.load() ? "on" : "off", noDofDraws.load()); return true; }
    if (!_stricmp(a, "drawcache on") || !_stricmp(a, "drawcache off")) { drawCache = !_stricmp(a, "drawcache on"); BVR_LOG("[ac4 fx] DRAWCACHE %s", drawCache.load() ? "on: shaders fetched once per draw" : "off: per helper (old)"); return true; }
    if (!_stricmp(a, "mapscope on") || !_stricmp(a, "mapscope off")) { bvr::frame_inspector::set_map_ptr_scoped(!_stricmp(a, "mapscope on")); BVR_LOG("[ac4 fx] MAPSCOPE %s", !_stricmp(a, "mapscope on") ? "on: mapped pointers tracked only in the UI step" : "off: tracked always (old)"); return true; }
    if (!_stricmp(a, "lensdirtall on") || !_stricmp(a, "lensdirtall off")) { lensDirtAll = !_stricmp(a, "lensdirtall on"); BVR_LOG("[ac4 fx] lens dirt removed %s", lensDirtAll.load() ? "everywhere" : "on loading screens only"); return true; }
    if (!_strnicmp(a, "lightfix", 8)) { if (a[8] == ' ') { lightFix = std::clamp(atoi(a + 9), 0, 2); wchar_t w[4]; swprintf_s(w, L"%d", lightFix.load()); WritePrivateProfileStringW(L"AC4VR", L"LightFix", w, settings); }
        BVR_LOG("[ac4 lightfix] mode %d (%s) | lighting draws seen %u, fix-up binds %u, t10 foreign %u", lightFix.load(), lightFix.load() == 0 ? "off" : lightFix.load() == 1 ? "+P20" : "-P20", lfDraws.load(), lfBinds.load(), lfForeign.load()); return true; }
    if (!_stricmp(a, "nocursor on") || !_stricmp(a, "nocursor off")) { noCursor = !_stricmp(a, "nocursor on"); WritePrivateProfileStringW(L"AC4VR", L"NoCursor", noCursor ? L"1" : L"0", settings); BVR_LOG("[ac4 fx] NOCURSOR %s (hidden %u)", noCursor.load() ? "on" : "off", noCursorSkips.load()); return true; }
    if (!_strnicmp(a, "loosebox ", 9)) { float w = 0, h = 0; if (sscanf_s(a + 9, "%f %f", &w, &h) == 2) { looseW = w; looseH = h; } BVR_LOG("[ac4 fx] MENULOOSE box w <= %.2f h <= %.2f", looseW.load(), looseH.load()); return true; }
    if (!_strnicmp(a, "loosetrace ", 11)) { looseTrace = atoi(a + 11); BVR_LOG("[ac4 fx] MENULOOSE trace next %d candidates", looseTrace.load()); return true; }
    if (!_stricmp(a, "menuloose on") || !_stricmp(a, "menuloose off")) { menuLoose = !_stricmp(a, "menuloose on"); BVR_LOG("[ac4 fx] MENULOOSE %s", menuLoose.load() ? "on" : "off"); return true; }
    if (!_stricmp(a, "menuclip on") || !_stricmp(a, "menuclip off")) { menuClip = !_stricmp(a, "menuclip on"); WritePrivateProfileStringW(L"AC4VR", L"MenuClip", menuClip ? L"1" : L"0", settings);
        BVR_LOG("[ac4 menuclip] %s (draws %u, no shadow %u)", menuClip.load() ? "on: menu pieces moved per eye in clip space" : "off: as the game", mclDraws.load(), mclNoShadow.load()); return true; }
    if (!_stricmp(a, "menudraw on") || !_stricmp(a, "menudraw off")) { menuDrawShift = !_stricmp(a, "menudraw on"); BVR_LOG("[ac4 menushift] scene menu draws %s", menuDrawShift.load() ? "shifted per eye" : "as the game"); return true; }
    if (!_stricmp(a, "markers on") || !_stricmp(a, "markers off")) { markerEyes = !_stricmp(a, "markers on"); WritePrivateProfileStringW(L"AC4VR", L"MarkerEyes", markerEyes ? L"1" : L"0", settings);
        BVR_LOG("[ac4 markers] %s", markerEyes.load() ? "world markers drawn into each eye at their objects" : "world markers on the HUD panel (as the game)"); return true; }
    if (!_strnicmp(a, "markers reach ", 14)) { sscanf_s(a + 14, "%f %f %f", &mkReachX, &mkUp, &mkDown); BVR_LOG("[ac4 markers] reach x %.3f up %.3f down %.3f", mkReachX, mkUp, mkDown); return true; }
    if (!_stricmp(a, "godrays on") || !_stricmp(a, "godrays off")) { godRaysEye = !_stricmp(a, "godrays on"); WritePrivateProfileStringW(L"AC4VR", L"GodRaysEye", godRaysEye ? L"1" : L"0", settings);
        BVR_LOG("[ac4 godrays] %s (drawn %u, skipped %u)", godRaysEye.load() ? "on: light shafts from each eye's own camera" : "off: as the game (one camera)", grDraws.load(), grSkipped.load()); return true; }
    if (!_stricmp(a, "markercard on") || !_stricmp(a, "markercard off")) { markerCard = !_stricmp(a, "markercard on"); WritePrivateProfileStringW(L"AC4VR", L"MarkerCard", markerCard ? L"1" : L"0", settings);
        BVR_LOG("[ac4 markers] MARKERCARD %s (card draws %u, fallbacks %u, UI pieces with no fresh anchor %u)", markerCard.load() ? "on: upright card facing the game camera's heading" : "off: per-eye viewport move", mkCard.load(), mkCardFail.load(), mkNoAnchor.load()); return true; }
    if (!_strnicmp(a, "psprobe ", 8)) { bvr::frame_inspector::set_cb_shadow(true); unsigned v = 0; int k = 6; int r0 = -1, r1 = -1; sscanf_s(a + 8, "%x %d %d %d", &v, &k, &r0, &r1); psProbePs = v; psProbeLeft = k; psProbeR0 = r0; psProbeR1 = r1; BVR_LOG("[ac4 psprobe] next %d draws of ps %08X (rows %d-%d)", k, v, r0, r1); return true; }
    if (!_strnicmp(a, "cbprobe ", 8)) { bvr::frame_inspector::set_cb_shadow(true); unsigned v = 0; int k = 6; sscanf_s(a + 8, "%x %d", &v, &k); cbProbeVs = v; cbProbeLeft = k;
        BVR_LOG("[ac4 cbprobe] next %d draws with vs %08X (cb shadow armed)", k, v); return true; }
    if (!_stricmp(a, "matcap on") || !_stricmp(a, "matcap off")) { matcapGame = !_stricmp(a, "matcap on");
        WritePrivateProfileStringW(L"AC4VR", L"MatCapGame", matcapGame ? L"1" : L"0", settings);
        BVR_LOG("[ac4 matcap] %s (shaders %u, draws %u, no cb copy %u)", matcapGame ? "on: MatCap reflections from the head-free game camera" : "off: as the game", mcShaders.load(), mcDraws.load(), mcNoShadow.load()); return true; }
    if (!_strnicmp(a, "uitrace ", 8)) { bvr::frame_inspector::set_cb_shadow(true); bvr::frame_inspector::set_map_ptr_tracking(true); uiTraceLeft = atoi(a + 8); BVR_LOG("[ac4 uitrace] next %d UI draws (cb shadow armed)", uiTraceLeft.load()); return true; }
    if (!_strnicmp(a, "trace ", 6)) { const int f = atoi(a + 6); traceAll = strstr(a + 6, "all") != nullptr; traceLines = 0; traceEye = 0; traceLeft = f > 0 ? f + 1 : 0;
        BVR_LOG("[ac4 trace] on for %d eye frames (%s; %d listed pixel shaders)", f, traceAll.load() ? "every draw" : "full-screen draws", tracePsN.load()); return true; }
    if (!_strnicmp(a, "traceps ", 8)) { if (!_stricmp(a + 8, "off")) tracePsN = 0; else { const int n = tracePsN.load(); if (n < 16) { tracePs[n] = uint32_t(strtoul(a + 8, nullptr, 16)); tracePsN = n + 1; } }
        BVR_LOG("[ac4 trace] trace list %d pixel shaders", tracePsN.load()); return true; }
    if (!_stricmp(a, "eyehist off")) { pendingN = 0; BVR_LOG("[ac4 eyehist] off (swaps %u copies %u clears %u)", twinSwaps.load(), twinCopies.load(), twinClears.load()); return true; }
    if (!_strnicmp(a, "eyehist ", 8)) { int n = 0; for (const char* p = a + 8; *p && n < 4;) { while (*p == ' ' || *p == ',' || *p == 'R' || *p == 'r') ++p; if (!*p) break; pendingIds[n++] = atoi(p); while (*p && *p != ' ' && *p != ',') ++p; }
        pendingN = n; twinSwaps = 0; twinCopies = 0; twinClears = 0; BVR_LOG("[ac4 eyehist] %d textures queued (%s)", n, a + 8); return true; }
    if (!_stricmp(a, "skip off")) { skipPsN = 0; BVR_LOG("[ac4 fx] SKIPPS off (skipped %u)", skipPsDraws.load()); return true; }
    if (!_strnicmp(a, "skipset ", 8)) { int n = 0; for (const char* p = a + 8; *p && n < 8;) { while (*p == ' ' || *p == ',') ++p; if (!*p) break; skipPs[n++] = uint32_t(strtoul(p, nullptr, 16)); while (*p && *p != ' ' && *p != ',') ++p; }
        skipPsN = n; BVR_LOG("[ac4 fx] SKIPSET %d shaders (%s)", n, a + 8); return true; }   // fast hunts: one command per group
    if (!_strnicmp(a, "skip ", 5)) { const int n = skipPsN.load(); if (n < 8) { skipPs[n] = uint32_t(strtoul(a + 5, nullptr, 16)); skipPsN = n + 1; }
        BVR_LOG("[ac4 fx] SKIPPS + %s (%d shaders)", a + 5, skipPsN.load()); return true; }
    if (!_stricmp(a, "census dump")) {   // every pair (B6: compare hold on / off per pair offline)
        AcquireSRWLockShared(&censusLock); unsigned n = 0;
        for (auto& e : counts) if (e.second.n[0] + e.second.n[1] >= 20) { ++n; BVR_LOG("[ac4 cdump] %08X %08X %u %u %llu %llu", e.first.vs, e.first.ps, e.second.n[0], e.second.n[1], e.second.inst[0], e.second.inst[1]); }
        ReleaseSRWLockShared(&censusLock); BVR_LOG("[ac4 cdump] end %u pairs", n); return true; }
    if (!_stricmp(a, "census report")) { BVR_LOG("[ac4 census] report:"); census_report(); return true; }
    if (!_stricmp(a, "census on")) { AcquireSRWLockExclusive(&censusLock); counts.clear(); ReleaseSRWLockExclusive(&censusLock); census = true; BVR_LOG("[ac4 census] on: draws per shader pair, left vs right eye frames"); return true; }
    if (!_stricmp(a, "census off")) { census = false; BVR_LOG("[ac4 census] off"); return true; }
    for (int k = 0; k < kKinds; ++k) {
        const char* key = k == kFlare ? "flare " : k == kDrops ? "drops " : "lensdirt ";
        if (!_strnicmp(a, key, strlen(key))) {
            const bool on = !_stricmp(a + strlen(key), "on"); removeKind[k] = on;
            WritePrivateProfileStringW(L"AC4VR", kKey[k], on ? L"1" : L"0", settings);
            BVR_LOG("[ac4 fx] %s %s", kLabel[k], on ? "removed" : "shown (as the game)"); return true;
        }
    }
    return false;
}
void census_report() {
    if (!census.load()) return;
    std::vector<std::pair<Pair, LR>> v; unsigned totL = 0, totR = 0;
    AcquireSRWLockShared(&censusLock);
    for (auto& e : counts) { v.push_back(e); totL += e.second.n[0]; totR += e.second.n[1]; }
    ReleaseSRWLockShared(&censusLock);
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return (int64_t(a.second.n[0]) - a.second.n[1]) > (int64_t(b.second.n[0]) - b.second.n[1]); });
    BVR_LOG("[ac4 census] %zu shader pairs, draws L %u R %u; pairs drawn far more on LEFT frames:", v.size(), totL, totR);
    int shown = 0; for (auto& e : v) { if (shown >= 12) break; if (e.second.n[0] < 20 || e.second.n[1] * 2 > e.second.n[0]) continue; ++shown;
        BVR_LOG("[ac4 census]   vs %08X ps %08X  L %u  R %u", e.first.vs, e.first.ps, e.second.n[0], e.second.n[1]); }
    shown = 0; for (auto it = v.rbegin(); it != v.rend() && shown < 6; ++it) { if (it->second.n[1] < 20 || it->second.n[0] * 2 > it->second.n[1]) continue; ++shown;
        BVR_LOG("[ac4 census]   (right-heavy) vs %08X ps %08X  L %u  R %u", it->first.vs, it->first.ps, it->second.n[0], it->second.n[1]); }
}
void status() {
    if (twinN.load()) BVR_LOG("[ac4 eyehist] %d twins: binds swapped %u, copies %u, clears %u", twinN.load(), twinSwaps.load(), twinCopies.load(), twinClears.load());
    if (dumpShaders) BVR_LOG("[ac4 fx] shaders dumped %u", dumped.load());
    BVR_LOG("[ac4 markers] %u: UI pieces checked %u, marker pieces %u, drawn in the eye %u, behind %u, no target %u", unsigned(markerEyes.load()), mkPieces.load(), mkMatched.load(), mkDrawn.load(), mkBehind.load(), mkNoRtv.load());
    BVR_LOG("[ac4 eagle] zoom removed %u (swaps %u, shaders %u/%u) | bend removed %u (swaps %u, shader %u)", unsigned(zoomOff.load()), zoomSwaps.load(), unsigned(vsZoom.load() != nullptr), unsigned(vsPlain.load() != nullptr), unsigned(warpOff.load()), warpSwaps.load(), unsigned(psGrade.load() != nullptr));
    BVR_LOG("[ac4 matcap] %u: shaders %u, draws %u, no cb copy %u", unsigned(matcapGame.load()), mcShaders.load(), mcDraws.load(), mcNoShadow.load());
    BVR_LOG("[ac4 menushift] scene menu draws shifted %u (on %u)", menuDrawsShifted.load(), unsigned(menuDrawShift.load()));
    BVR_LOG("[ac4 menuclip] %u: menu draws moved %u, no shadow %u, unknown vs %u", unsigned(menuClip.load()), mclDraws.load(), mclNoShadow.load(), mclOther.load());
    census_report(); BVR_LOG("[ac4 fx] lens flare: %u shaders, %u draws skipped (remove %u) | lens raindrops: %u shaders, %u draws skipped (remove %u)",
    marked[kFlare].load(), skipped[kFlare].load(), unsigned(removeKind[kFlare].load()), marked[kDrops].load(), skipped[kDrops].load(), unsigned(removeKind[kDrops].load())); }
bool removed(int kind) { return kind >= 0 && kind < kKinds && removeKind[kind].load(); }
void set_removed(int kind, bool on) { if (kind < 0 || kind >= kKinds) return; removeKind[kind] = on; WritePrivateProfileStringW(L"AC4VR", kKey[kind], on ? L"1" : L"0", settings); }
}
