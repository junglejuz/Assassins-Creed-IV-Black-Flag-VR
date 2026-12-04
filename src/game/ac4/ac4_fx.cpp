// AC4VR FXOFF (2026-11-21, JJ: "there's also lens flares which should be removed" / "and rain drops on the lens"): screen
// effects drawn as if a camera lens existed never fuse in stereo (VR_ESSENTIALS 7). The game's shaders carry their constant
// block names in the bytecode's reflection data: shaders using "LensFlareConstscb" (lens flare) and
// "RainDropSystemConstantscb" (raindrops) are marked when the game creates them, and their draws are skipped.
// Each kind is a live switch: `aa fx flare on|off`, `aa fx drops on|off` (on = the effect is REMOVED). Settings saved.
#include "game/ac4/ac4_fx.h"
#include "game/ac4/ac4_occ.h"
#include "game/ac4/acb_perf.h"
#include "game/ac4/ac4_hud.h"
#include "core/gfx/frame_inspector.h"
#include "core/util/log.h"
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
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
// ARGSLOCK (2026-11-30, BLUEMK-7 sim census: the flat COPY of the blue dot): frame_inspector::draw_args reports the LAST draw issued -
// after a handler re-issues the game's draw itself (marker card draw of one MKSPLIT group), the next read (the flat re-issue of the other
// group) got OUR draw's start = the 3D dot redrawn flat. The game draw's arguments are read once when its hook is entered and held for
// the whole handling (nested hook calls save / restore).
thread_local bool t_argsLock = false; thread_local bool t_argsIdx = false; thread_local unsigned t_argsStart = 0; thread_local int t_argsBase = 0;
void fx_draw_args(bool* indexed, unsigned* start, int* basev) {
    if (t_argsLock) { *indexed = t_argsIdx; *start = t_argsStart; *basev = t_argsBase; return; }
    bvr::frame_inspector::draw_args(indexed, start, basev); }
struct ArgsLock { bool pl, pi; unsigned ps; int pb;
    ArgsLock() : pl(t_argsLock), pi(t_argsIdx), ps(t_argsStart), pb(t_argsBase) { t_argsLock = false; bool a = false; unsigned b = 0; int c = 0; bvr::frame_inspector::draw_args(&a, &b, &c); t_argsIdx = a; t_argsStart = b; t_argsBase = c; t_argsLock = true; }
    ~ArgsLock() { t_argsLock = pl; t_argsIdx = pi; t_argsStart = ps; t_argsBase = pb; } };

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
// MOONNOISE (2026-11-27, MOONSRC follow-up, sim): the light-shaft MASK ps 09D41225 multiplies the sky mask by a noise texture read
// at the SCREEN position (sample t2 at the pass uv); the radial blur turns that noise into the streak pattern, so with each eye's own
// source (MOONSRC) the fans start at the moon but their streaks still differ per eye. Our compiled copy reads the noise relative to
// the source (uv - g_SourcePosition + 0.5): the same streaks around the moon in both eyes. Everything else as the game (screen-edge
// fade, 4-tap sky test, radial falloff). `aa fx moonnoise on|off` (ini MoonNoise, default on).
std::atomic<bool> moonNoise{true}; std::atomic<unsigned> moonNoiseSwaps{}; std::atomic<void*> psMoonMask{};
ID3D11PixelShader* psMoonMaskFix{}; bool moonMaskTried{};
const char* kMoonMaskHlsl = R"(
cbuffer G : register(b0) { float4 c[133]; };
Texture2D tDepth : register(t1); SamplerState sDepth : register(s1);
Texture2D tNoise : register(t2); SamplerState sNoise : register(s2);
float lin(float2 uv) { return c[20].w / (tDepth.SampleLevel(sDepth, uv, 0).x + c[20].z); }
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float e = (1 - uv.y) * ((1 - uv.x) * uv.x * uv.y);
    float k = -e * 16 + 1; float edge = 1 - min(k * k, 1);
    float n = tNoise.SampleGrad(sNoise, frac(uv - c[129].xy + 0.5), ddx(uv), ddy(uv)).x;   // wrap ourselves (sampler mode unknown)
    float4 d = float4(lin(uv), lin(uv + float2(c[128].x, 0)), lin(uv + float2(0, c[128].y)), lin(uv + c[128].xy));
    float4 sky = (-d >= c[132].xxxx) ? 1.0 : 0.0;
    float a = min(edge, dot(saturate(d * -0.0078125), 0.25));
    float m = dot(sky, 0.25) * edge * n;
    float2 q = (c[129].xy - uv) * c[128].zw;
    float r = 1 - saturate(sqrt(dot(q, q)) * c[131].y);
    m *= r * r;
    return float4(r * m, r * m, r * m, a);
})";
ID3D11PixelShader* moon_mask_fix(ID3D11DeviceContext* ctx) {
    if (moonMaskTried) return psMoonMaskFix; moonMaskTried = true;
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll"); if (!dc) { BVR_LOG("[ac4 moonnoise] d3dcompiler_47 missing"); return nullptr; }
    using Compile_t = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    auto compile = reinterpret_cast<Compile_t>(GetProcAddress(dc, "D3DCompile")); if (!compile) return nullptr;
    ID3DBlob* code = nullptr; ID3DBlob* err = nullptr;
    if (FAILED(compile(kMoonMaskHlsl, strlen(kMoonMaskHlsl), "ac4_moon_mask", nullptr, nullptr, "main", "ps_4_0", 0, 0, &code, &err)) || !code) {
        BVR_LOG("[ac4 moonnoise] mask shader compile FAILED: %s", err ? static_cast<const char*>(err->GetBufferPointer()) : "?"); if (err) err->Release(); return nullptr; }
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev);
    if (dev) { dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &psMoonMaskFix); dev->Release(); }
    code->Release(); if (err) err->Release();
    BVR_LOG("[ac4 moonnoise] light-shaft mask with moon-anchored noise %s", psMoonMaskFix ? "ready" : "FAILED");
    return psMoonMaskFix;
}
void moon_noise(ID3D11DeviceContext* ctx) {
    if (!moonNoise.load(std::memory_order_relaxed) || !psMoonMask.load(std::memory_order_relaxed)) return;
    ID3D11PixelShader* ps = nullptr; ctx->PSGetShader(&ps, nullptr, nullptr);
    if (ps && ps == psMoonMask.load()) { if (ID3D11PixelShader* f = moon_mask_fix(ctx)) { ctx->PSSetShader(f, nullptr, 0); ++moonNoiseSwaps; } }
    if (ps) ps->Release();
}
// GLOWSMOOTH (2026-11-29, JJ after OBJMV: the red tag outline is "a lot more stable now. But it's kind of shimmering, presumably because
// it's low resolution"). Trace re/ac4vr_2026-11-29_tagtrace.log: the bloom is built at 380x408 (a quarter of the 1522x1632 DLSS input)
// and composite + grade ps 82FBD0A6 (scene t0 + bloom t4 "CombineTexture", then the colour-balance curves t5-t7) stretches it 4x with ONE
// bilinear tap = 4x4-pixel diamonds that crawl over the moving character. Mode 1 (default): our copy of 82FBD0A6 reading the bloom with a
// smooth cubic B-spline (4 bilinear taps); mode 2 = bloom left out (test: is the shimmer in the glow or in the thin rim itself); 0 = game.
// `aa fx glow 0|1|2` (ini GlowSmooth).
std::atomic<int> glowSmooth{1}; std::atomic<unsigned> glowSwaps{}; std::atomic<void*> psBloomComp{};
ID3D11PixelShader* psGlowV[3]{}; bool glowTried{};
const char* kGlowHlsl = R"(
cbuffer G : register(b0) { float4 c[186]; };
Texture2D t0 : register(t0); Texture2D t4 : register(t4); Texture2D t5 : register(t5); Texture2D t6 : register(t6); Texture2D t7 : register(t7);
SamplerState s0 : register(s0); SamplerState s4 : register(s4); SamplerState s5 : register(s5); SamplerState s6 : register(s6); SamplerState s7 : register(s7);
float4 bloom(float2 uv) {
#if MODE == 2
    return 0;
#else
    float2 sz; t4.GetDimensions(sz.x, sz.y);
    float2 p = uv * sz - 0.5, b = floor(p), f = p - b, f2 = f * f, f3 = f2 * f;
    float2 w0 = (1 - 3 * f + 3 * f2 - f3) / 6, w1 = (4 - 6 * f2 + 3 * f3) / 6, w2 = (1 + 3 * f + 3 * f2 - 3 * f3) / 6, w3 = f3 / 6;
    float2 g0 = w0 + w1, g1 = w2 + w3;
    float2 x0 = (b - 0.5 + w1 / g0) / sz, x1 = (b + 1.5 + w3 / g1) / sz;
    return g0.y * (g0.x * t4.SampleLevel(s4, float2(x0.x, x0.y), 0) + g1.x * t4.SampleLevel(s4, float2(x1.x, x0.y), 0))
         + g1.y * (g0.x * t4.SampleLevel(s4, float2(x0.x, x1.y), 0) + g1.x * t4.SampleLevel(s4, float2(x1.x, x1.y), 0));
#endif
}
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float3 v = saturate(t0.Sample(s0, uv).xyz + bloom(uv).xyz);
    v = v * c[128].xyz + c[129].xyz;
    float4 q = float4(t5.SampleLevel(s5, float2(v.x, 0.5), 0).x, t6.SampleLevel(s6, float2(v.y, 0.5), 0).x, t7.SampleLevel(s7, float2(v.z, 0.5), 0).x, 1);
    float3 r = saturate(float3(dot(q, c[183]), dot(q, c[184]), dot(q, c[185])));
    if (asuint(c[132].x) != 0) {
        float l = dot(r, float3(0.2125, 0.7154, 0.0721));
        float3 d = (l - r) * c[133].x + r;
        float3 lo = 2 * d * c[134].xyz * r;
        float3 hi = 1 - 2 * (1 - r) * (1 - d * c[134].xyz);
        float3 o = r < 0.5 ? lo : hi;
        r = r + c[134].w * (o - r);
    }
    return float4(r, 0);
})";
ID3D11PixelShader* glow_ps(ID3D11DeviceContext* ctx, int mode) {
    if (!glowTried) { glowTried = true;
        HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll"); if (!dc) { BVR_LOG("[ac4 glow] d3dcompiler_47 missing"); return nullptr; }
        using Compile_t = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
        auto compile = reinterpret_cast<Compile_t>(GetProcAddress(dc, "D3DCompile")); if (!compile) return nullptr;
        ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (!dev) return nullptr;
        for (int m = 1; m <= 2; ++m) { struct { const char* n; const char* d; } mac[2] = {{"MODE", m == 1 ? "1" : "2"}, {nullptr, nullptr}};
            ID3DBlob* code = nullptr; ID3DBlob* err = nullptr;
            if (FAILED(compile(kGlowHlsl, strlen(kGlowHlsl), "ac4_glow", mac, nullptr, "main", "ps_4_0", 0, 0, &code, &err)) || !code) BVR_LOG("[ac4 glow] mode %d compile FAILED: %s", m, err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
            else dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &psGlowV[m]);
            if (code) code->Release(); if (err) err->Release(); }
        dev->Release(); BVR_LOG("[ac4 glow] bloom composite copies: smooth %s, no bloom %s", psGlowV[1] ? "ready" : "FAILED", psGlowV[2] ? "ready" : "FAILED"); }
    return mode >= 1 && mode <= 2 ? psGlowV[mode] : nullptr;
}
void glow_smooth(ID3D11DeviceContext* ctx) {
    const int m = glowSmooth.load(std::memory_order_relaxed); if (!m || !psBloomComp.load(std::memory_order_relaxed)) return;
    ID3D11PixelShader* ps = nullptr; ctx->PSGetShader(&ps, nullptr, nullptr);
    if (ps && ps == psBloomComp.load()) { if (ID3D11PixelShader* f = glow_ps(ctx, m)) { ctx->PSSetShader(f, nullptr, 0); ++glowSwaps; } }
    if (ps) ps->Release();
}
void note_eagle(void* s, uint32_t h) {
    if (h == 0x82FBD0A6u) psBloomComp = s;   // GLOWSMOOTH
    if (h == 0x09D41225u) psMoonMask = s;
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
    moon_noise(ctx); glow_smooth(ctx);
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
    bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
    { bvr::frame_inspector::ScopedSuppress sup;
      ctx->UpdateSubresource(mcRows, 0, nullptr, rows, 0, 0); ctx->CopyResource(cp, b);
      D3D11_BOX box{0, 0, 0, 48, 1, 1}; ctx->CopySubresourceRegion(cp, 0, unsigned(w2v), 0, 0, mcRows, 0, &box);
      ctx->PSSetConstantBuffers(0, 1, &cp);
      if (indexed) ctx->DrawIndexed(count, start, basev); else ctx->Draw(count, start);
      ctx->PSSetConstantBuffers(0, 1, &b); }
    b->Release(); ++mcDraws; return true;
}
// TAGPOST step 1 (2026-11-30, STATIC: every character G-buffer shader does `o0.rgb = albedo * g_EagleVisionColor.w + c123` and
// `o2.rgb = albedo * g_EagleVisionColor.rgb` (lighting accumulation, added by the deferred lighting F9816528) - the red tag is a
// per-draw constant). Shaders found at creation by RDEF name (offset of g_EagleVisionColor, 720 in every dumped one).
// EVPROBE `aa fx evprobe <eye frames>`: logs every draw of such a shader whose value is not (0,0,0,1) (cb shadow; fps cost while on).
// TAGTINT `aa fx tagtint 0|1|2|3`: GPU-side copy of the draw's cb0 with the value replaced (no read-back): 1 = (0,0,0,1) no tag at
// all, 2 = rgb 0 (emissive red gone, albedo darkening kept), 3 = w 1 (darkening gone, emissive kept). Not saved (test switch).
std::unordered_map<void*, unsigned> evPs; SRWLOCK evLock = SRWLOCK_INIT; std::atomic<unsigned> evShaders{}, evDraws{}, evPatched{}, evTinted{}, evMatcapSkip{};
std::atomic<int> evProbeLeft{0}, evProbeEye{9}, tagTint{0}; std::atomic<unsigned> evProbeLines{};
std::unordered_map<unsigned, ID3D11Buffer*> evCopies; ID3D11Buffer* evConst{};
int ev_offset(void* ps) { if (!ps) return -1; AcquireSRWLockShared(&evLock); auto it = evPs.find(ps); const int o = it == evPs.end() ? -1 : int(it->second); ReleaseSRWLockShared(&evLock); return o; }
void ev_probe(ID3D11DeviceContext* ctx, unsigned n, int off) {
    if (evProbeLeft.load(std::memory_order_relaxed) <= 0) return;
    bvr::frame_inspector::set_cb_shadow(true);
    const int eye = ::bvr::aa::native::render_eye();
    if (eye != evProbeEye.load()) { evProbeEye = eye; const int left = evProbeLeft.fetch_sub(1) - 1;
        BVR_LOG("[ac4 evprobe] ---- eye frame %d (%d left) | EV draws so far %u, tinted %u", eye, left, evDraws.load(), evTinted.load()); if (left <= 0) return; }
    ID3D11Buffer* b = nullptr; ctx->PSGetConstantBuffers(0, 1, &b); if (!b) return;
    static float f[1024]; const unsigned got = bvr::frame_inspector::cb_shadow(b, f, sizeof f); b->Release();
    if (got < unsigned(off) + 16) return;
    const float* c = f + off / 4; const bool tinted = c[0] != 0.f || c[1] != 0.f || c[2] != 0.f || c[3] != 1.f;
    if (!tinted) return; ++evTinted;
    if (evProbeLines.fetch_add(1) > 400) return;
    ID3D11RenderTargetView* rt[8]{}; ID3D11DepthStencilView* ds = nullptr; ctx->OMGetRenderTargets(8, rt, &ds);
    int nrt = 0; unsigned w = 0, h = 0; for (auto* v : rt) if (v) { if (!nrt) { ID3D11Resource* r = nullptr; v->GetResource(&r); ID3D11Texture2D* t = nullptr; if (r) { r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t); r->Release(); }
        if (t) { D3D11_TEXTURE2D_DESC d{}; t->GetDesc(&d); w = d.Width; h = d.Height; t->Release(); } } ++nrt; v->Release(); }
    if (ds) ds->Release();
    ID3D11BlendState* bs = nullptr; float bf[4]{}; UINT sm = 0; ctx->OMGetBlendState(&bs, bf, &sm); D3D11_BLEND_DESC bd{}; if (bs) { bs->GetDesc(&bd); bs->Release(); } else for (auto& r : bd.RenderTarget) r.RenderTargetWriteMask = 0xF;
    auto m = [&](int i) { return unsigned(bd.RenderTarget[bd.IndependentBlendEnable ? i : 0].RenderTargetWriteMask); };
    const float* c123 = got >= 123 * 16 + 16 ? f + 123 * 4 : nullptr;
    BVR_LOG("[ac4 evprobe] eye %d ps %08X vs %08X n %u | EV %.3f %.3f %.3f %.3f | c123 %.3f %.3f %.3f | rts %d (%ux%u) masks %X %X %X %X blend0 %d",
        eye, cur_ph(ctx), cur_vh(ctx), n, c[0], c[1], c[2], c[3], c123 ? c123[0] : -1.f, c123 ? c123[1] : -1.f, c123 ? c123[2] : -1.f, nrt, w, h, m(0), m(1), m(2), m(3), int(bd.RenderTarget[0].BlendEnable));
}
bool tag_tint(ID3D11DeviceContext* ctx, unsigned count) {
    const int mode = tagTint.load(std::memory_order_relaxed);
    if (!mode && evProbeLeft.load(std::memory_order_relaxed) <= 0) return false;
    const int off = ev_offset(cur_ps(ctx)); if (off < 0) return false;
    ++evDraws; ev_probe(ctx, count, off);
    if (!mode) return false;
    { AcquireSRWLockShared(&mcLock); const bool mc = matcapGame.load() && matcapPs.count(cur_ps(ctx)) != 0; ReleaseSRWLockShared(&mcLock); if (mc) { ++evMatcapSkip; return false; } }   // MATCAP draws itself
    ID3D11Buffer* b = nullptr; ctx->PSGetConstantBuffers(0, 1, &b); if (!b) return false;
    D3D11_BUFFER_DESC bd{}; b->GetDesc(&bd); if (bd.ByteWidth < unsigned(off) + 16) { b->Release(); return false; }
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (!dev) { b->Release(); return false; }
    ID3D11Buffer*& cp = evCopies[bd.ByteWidth];
    if (!cp) { D3D11_BUFFER_DESC nd{}; nd.ByteWidth = bd.ByteWidth; nd.Usage = D3D11_USAGE_DEFAULT; nd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; dev->CreateBuffer(&nd, nullptr, &cp); }
    if (!evConst) { const float v[4]{0.f, 0.f, 0.f, 1.f}; D3D11_BUFFER_DESC nd{}; nd.ByteWidth = 16; nd.Usage = D3D11_USAGE_DEFAULT; nd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA sd{v, 0, 0}; dev->CreateBuffer(&nd, &sd, &evConst); }
    dev->Release(); if (!cp || !evConst) { b->Release(); return false; }
    bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
    { bvr::frame_inspector::ScopedSuppress sup;
      ctx->CopyResource(cp, b);
      const unsigned a = mode == 3 ? 12u : 0u, z = mode == 2 ? 12u : 16u;   // byte range of (0,0,0,1) copied over the value
      D3D11_BOX box{a, 0, 0, z, 1, 1}; ctx->CopySubresourceRegion(cp, 0, unsigned(off) + a, 0, 0, evConst, 0, &box);
      ctx->PSSetConstantBuffers(0, 1, &cp);
      if (indexed) ctx->DrawIndexed(count, start, basev); else ctx->Draw(count, start);
      ctx->PSSetConstantBuffers(0, 1, &b); }
    b->Release(); if (evPatched.fetch_add(1) == 0) BVR_LOG("[ac4 tagtint] first patched draw (mode %d, offset %d, cb %u B)", mode, off, bd.ByteWidth); return true;
}
// HSDSDUMP (2026-11-27, moon rays: the light volume is placed by a domain shader our hooks never saw - hash 00000000): hull, domain and
// geometry shaders are hashed like VS / PS and ALWAYS saved to captures\shaders (there are few), logged once each.
using CreateHS_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11HullShader**);
using CreateDS_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11DomainShader**);
using CreateGS_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11GeometryShader**);
CreateHS_t createHSO{}; CreateDS_t createDSO{}; CreateGS_t createGSO{}; std::atomic<unsigned> stageShaders{};
void note_stage(const char* kind, void* sh, const void* c, SIZE_T n) {
    note_hash(sh, c, n); const bool was = dumpShaders; dumpShaders = true; dump_shader(kind, c, n); dumpShaders = was;
    if (stageShaders.fetch_add(1) < 40) BVR_LOG("[ac4 fx] HSDSDUMP: %s %08X created (%u bytes) -> captures\\shaders", kind, fnv(c, n), unsigned(n));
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
// OBJMVSCALE (2026-11-29, sim debug): in held stereo the game's "previous frame" camera is the OTHER eye: its camera part alone is
// +-0.35..0.43 NDC, but the motion target stores (cur - prev) * 4 + 0.498 clamped = +-0.125 NDC -> every pixel saturated. At creation
// the 131 encoders (imm 4,4,0,0 then 0.498,0.498,0,0) get 0.5 instead of 4 (range +-1 NDC; 16-bit target = 0.02 px steps) and the 8
// decoders' +-0.125 after their -0.498 become +-1.0: every pass decodes the same value as before where it was not clipped.
std::atomic<bool> objMvScale{true}; std::atomic<unsigned> objMvEnc{}, objMvDec{};
void md5_block(uint32_t st[4], const uint8_t* p) {
    static const uint32_t S[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
                                   4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    static uint32_t K[64]; static const bool init = [] { for (int i = 0; i < 64; ++i) K[i] = uint32_t(uint64_t(std::fabs(std::sin(i + 1.0)) * 4294967296.0)); return true; }(); (void)init;
    uint32_t M[16]; memcpy(M, p, 64); uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
    for (int i = 0; i < 64; ++i) { uint32_t f; int g;
        if (i < 16) { f = (b & c) | (~b & d); g = i; } else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) % 16; } else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) % 16; } else { f = c ^ (b | ~d); g = (7 * i) % 16; }
        f = f + a + K[i] + M[g]; a = d; d = c; c = b; b = b + ((f << S[i]) | (f >> (32 - S[i]))); }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
}
void dxbc_checksum(std::vector<uint8_t>& blob) {   // DS3VR2 tilefix (validated on 5047 shaders)
    const uint8_t* data = blob.data() + 20; const uint32_t n = uint32_t(blob.size() - 20), bits = n * 8; uint32_t st[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    const uint32_t full = n & ~63u; for (uint32_t i = 0; i < full; i += 64) md5_block(st, data + i);
    const uint32_t rest = n - full; uint8_t blk[64] = {}; const uint32_t tail = (bits >> 2) | 1;
    if (rest >= 56) { memcpy(blk, data + full, rest); blk[rest] = 0x80; md5_block(st, blk); memset(blk, 0, 64); memcpy(blk, &bits, 4); memcpy(blk + 60, &tail, 4); md5_block(st, blk); }
    else { memcpy(blk, &bits, 4); memcpy(blk + 4, data + full, rest); blk[4 + rest] = 0x80; memcpy(blk + 60, &tail, 4); md5_block(st, blk); }
    memcpy(blob.data() + 4, st, 16);
}
bool motion_scale_patch(const void* code, SIZE_T len, std::vector<uint8_t>& out) {
    if (!objMvScale.load(std::memory_order_relaxed) || len < 32 || memcmp(code, "DXBC", 4)) return false;
    out.assign(static_cast<const uint8_t*>(code), static_cast<const uint8_t*>(code) + len);
    uint32_t nChunks; memcpy(&nChunks, out.data() + 28, 4); if (32 + 4ull * nChunks > len) return false;
    bool changed = false; unsigned enc = 0, dec = 0;
    for (uint32_t ci = 0; ci < nChunks; ++ci) { uint32_t off; memcpy(&off, out.data() + 32 + 4 * ci, 4);
        if (off + 8 > len || (memcmp(out.data() + off, "SHEX", 4) && memcmp(out.data() + off, "SHDR", 4))) continue;
        uint32_t size; memcpy(&size, out.data() + off + 4, 4); if (off + 8 + size > len) return false;
        uint32_t* t = reinterpret_cast<uint32_t*>(out.data() + off + 8); const size_t nt = size / 4;
        for (size_t i = 0; i + 9 <= nt; ++i)   // encoder: l(4,4,0,0), l(0.498,0.498,0,0)
            if (t[i] == 0x40800000u && t[i + 1] == 0x40800000u && !t[i + 2] && !t[i + 3] && t[i + 4] == 0x00004002u && t[i + 5] == 0x3EFEF9DBu && t[i + 6] == 0x3EFEF9DBu) { t[i] = t[i + 1] = 0x3F000000u; ++enc; changed = true; }
        for (size_t i = 0; i < nt; ++i) if (t[i] == 0xBEFEF9DBu)   // decoder: +-0.125 shortly after a -0.498
            for (size_t j = i + 1; j < std::min(nt, i + 16); ++j) { if (t[j] == 0x3E000000u) { t[j] = 0x3F800000u; ++dec; changed = true; } else if (t[j] == 0xBE000000u) { t[j] = 0xBF800000u; ++dec; changed = true; } }
    }
    if (!changed) return false;
    dxbc_checksum(out); objMvEnc += enc; objMvDec += dec; return true;
}
HRESULT STDMETHODCALLTYPE createPS(ID3D11Device* d, const void* c, SIZE_T n, ID3D11ClassLinkage* l, ID3D11PixelShader** out) {
    std::vector<uint8_t> patched; HRESULT h = E_FAIL; bool usedPatch = false;
    if (c && motion_scale_patch(c, n, patched)) { h = createPSO(d, patched.data(), patched.size(), l, out); usedPatch = SUCCEEDED(h);
        static std::atomic<unsigned> logged{}; if (logged.fetch_add(1) < 6 || FAILED(h)) BVR_LOG("[ac4 objmv] OBJMVSCALE: ps %08X motion encode/decode patched %s (hr %08lX; encoders %u decoders %u so far)", fnv(c, n), SUCCEEDED(h) ? "ok" : "FAILED", h, objMvEnc.load(), objMvDec.load()); }
    if (!usedPatch) h = createPSO(d, c, n, l, out);
    if (SUCCEEDED(h) && out && *out && c) { note_hash(*out, c, n); dump_shader("ps", c, n); const int k = scan(c, n); if (k >= 0) mark(*out, k); }
    if (SUCCEEDED(h) && out && *out && c && rdef_var_offset(c, n, "NGMatCapIntensity") >= 0) { const int w = rdef_var_offset(c, n, "g_WorldToView");
        if (w >= 0) { AcquireSRWLockExclusive(&mcLock); matcapPs[*out] = CbFix{unsigned(w)}; ReleaseSRWLockExclusive(&mcLock); ++mcShaders; } }
    if (SUCCEEDED(h) && out && *out && c) { const int e = rdef_var_offset(c, n, "g_EagleVisionColor");   // TAGPOST step 1
        if (e >= 0) { AcquireSRWLockExclusive(&evLock); evPs[*out] = unsigned(e); ReleaseSRWLockExclusive(&evLock); if (evShaders.fetch_add(1) < 2 || e != 720) BVR_LOG("[ac4 evprobe] eagle-colour shader %08X (offset %d)", fnv(c, n), e); } }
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
thread_local unsigned t_subOff = 0;   // MKSPLIT: index / vertex offset of the quad being handled inside a batched HUD draw
extern std::atomic<int> censusLeft; extern thread_local bool t_census; void census_pre(ID3D11DeviceContext* ctx, unsigned n, bool instanced);   // HUDCENSUS (defined below)
bool rd_safe(const void* p, void* o, size_t n) { __try { memcpy(o, p, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
// First four vertex positions (float3 at the start of each vertex) of the current draw, read from the game's mapped dynamic buffer.
int ui_vertices(ID3D11DeviceContext* ctx, float out[4][3]) {
    bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev); start += t_subOff;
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
// HUDCENSUS: the 4 vertices' raw bytes (first 32) of the quad at t_subOff + the stride; 0 on failure
int ui_vertices_raw(ID3D11DeviceContext* ctx, unsigned char out[4][32], unsigned* strideOut) {
    bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev); start += t_subOff;
    ID3D11Buffer* vb = nullptr; UINT stride = 0, off = 0; ctx->IAGetVertexBuffers(0, 1, &vb, &stride, &off); if (!vb) return 0;
    unsigned vbBytes = 0; const char* vp = static_cast<const char*>(bvr::frame_inspector::last_map_ptr(vb, &vbBytes)); vb->Release(); if (!vp || !stride) return 0;
    unsigned idx[4] = {start, start + 1, start + 2, start + 3};
    if (indexed) { ID3D11Buffer* ib = nullptr; DXGI_FORMAT f{}; UINT io = 0; ctx->IAGetIndexBuffer(&ib, &f, &io); if (!ib) return 0;
        unsigned ibBytes = 0; const char* ip = static_cast<const char*>(bvr::frame_inspector::last_map_ptr(ib, &ibBytes)); ib->Release(); if (!ip) return -1;
        const unsigned w = f == DXGI_FORMAT_R32_UINT ? 4 : 2;
        for (int i = 0; i < 4; ++i) { unsigned v = 0; if (io + (start + i) * w + w > ibBytes || !rd_safe(ip + io + (start + i) * w, &v, w)) return -2; idx[i] = v + basev; } }
    const unsigned n = stride < 32 ? stride : 32; *strideOut = stride;
    for (int i = 0; i < 4; ++i) { const size_t a = off + size_t(idx[i]) * stride; if (a + n > vbBytes || !rd_safe(vp + a, out[i], n)) return -3; }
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
float mkReachX = .08f, mkUp = .30f, mkDown = .06f; float mkExpectDy = .0435f;   /* the matcher boxes the FIRST quad (ring): census r3 dy 0.043-0.044 */ float mkBigW = .3f, mkBigH = .4f; std::atomic<bool> mkGroup{false}; std::atomic<int> mkHoldMs{400}; std::atomic<unsigned> mkGrouped{}, mkGroupTooBig{}; float mkGroupMaxW = .55f, mkGroupMaxArea = 60.f, mkGroupNear = .03f;   /* SKINPOP 2026-12-05: skinning strip 0.503 wide, icon 0.018 from its text */ std::atomic<bool> mkBadBox{true}; std::atomic<unsigned> mkBadBoxes{}; std::atomic<bool> mkPin{false}; float mkPinEdge = .79f, mkPinDy = .04f, mkPinAng = .6f, mkPinMinD = 2.f; std::atomic<int> mkPinLog{0}; std::atomic<int> mkPinLastMs{0}; struct PinLast { uint64_t key = 0; float a[5]{}; ULONGLONG ms = 0; }; PinLast mkPinLast[16]; std::atomic<unsigned> mkPinFromLast{};
uint64_t pin_key(uint32_t ph, void* tex, float w, float h) { return (uint64_t(ph) << 32) ^ uint64_t(uintptr_t(tex)) ^ (uint64_t(std::lround(w * 200)) << 56) ^ (uint64_t(std::lround(h * 200)) << 48); } std::atomic<unsigned> mkPinned{}, mkPinNone{};   // LOOTMK-5: area 5 -> 60 (JJ: strip fixed)
struct MkRec { ULONGLONG ms; uint32_t ps; void* tex; float cx, cy, w, h; int reason, anchor, eye; }; constexpr unsigned kMkRing = 8192; MkRec mkRing[kMkRing]; unsigned mkRingPos = 0;
// MKSTICK (2026-12-01 00:0x, JJ: "They still snap to each other when they overlap"): census r3 - the game draws the GREEN objective
// marker first and the BLUE partner dot second in every frame, each exactly above its own anchor. When the two anchors overlap on the
// stage, position cannot tell them apart; then (scores within mkStickMargin) the marker keeps the anchor whose WORLD point is nearest
// the one this marker (by its order among this eye frame's marker icons) used last. `aa fx mkstick <margin>` (0 = off, ini MarkerStick).
int mkIconOrd = 0; float mkStickMargin = .02f; struct MkStick { float w[3]; ULONGLONG ms = 0; }; MkStick mkStickMem[3][8]; std::atomic<unsigned> mkStickUsed{};
std::atomic<bool> mkBest{true};
struct MkBox { float x0, y0, x1, y1; int anchor; float a[5]; int idx = -1; bool icon = false; };
// MKLABEL (2026-11-30 23:59, JJ: "We have the sentence reach your gear. But the extra reach should not be there."): census re/census_jump.txt
// - the game draws a small text label ("reach", ps 5A4943EE n 30) right after the objective marker icon (ps 6103591D, 3 quads ~0.036x0.061),
// ~0.03 above its top. A text piece starting just above an icon moved in this eye frame is hidden (not drawn flat, not drawn in 3D).
// The loot amount sits BESIDE its coin icon (same row) and stays. `aa fx mklabel hide|show` (ini MarkerLabelHide, default SHOW since JJ: "Maybe that word reach should be there").
std::atomic<bool> mkLabelHide{false}; std::atomic<unsigned> mkLabelsHidden{}, mkLabelsFollowed{}; MkBox mkMoved[64]; int mkMovedN = 0; uint64_t mkFrameKey = 0; MkBox mkPrev[3][64]; int mkPrevN[3]{}; int mkFrameEye = 0; std::atomic<unsigned> mkGroupedPrev{}; ULONGLONG mkAutoDue = 0, mkAutoLast = 0, mkTextMovedMs = 0; std::atomic<bool> mkAuto{true};
void dump_hud_pieces_impl(const wchar_t* dir);
void dump_hud_pieces_impl(const wchar_t* dir) {   // MKRING: the last ~2.5 s of UI pieces into the capture folder
    wchar_t file[MAX_PATH]; swprintf_s(file, L"%s\\hud_pieces.txt", dir); FILE* f = nullptr; if (_wfopen_s(&f, file, L"wt") != 0 || !f) return;
    const ULONGLONG now = GetTickCount64(); const unsigned end = mkRingPos, beg = end > kMkRing ? end - kMkRing : 0;
    static const char* why[] = {"left(no-target)", "left(too-big)", "left(HUD-corner)", "left(excluded)", "MOVED", "MOVED(group)", "INSTANCED(left)", "INSTANCED(moved)", "MOVED(pin)"};
    fprintf(f, "# ms_ago eye ps tex cx cy w h result anchor | reach %.3f %.3f %.3f big %.3f %.3f group %d\n", mkReachX, mkUp, mkDown, mkBigW, mkBigH, int(mkGroup.load()));
    for (unsigned i = beg; i < end; ++i) { const MkRec& r = mkRing[i % kMkRing]; if (now - r.ms > 2500) continue;
        fprintf(f, "%5llu %d %08X %p %.3f %.3f %.3f %.3f %s %d\n", now - r.ms, r.eye, r.ps, r.tex, r.cx, r.cy, r.w, r.h, why[std::clamp(r.reason, 0, 8)], r.anchor); }
    fclose(f);
} std::atomic<uint32_t> mkExPs[4]{}; std::atomic<uintptr_t> mkExTex[4]{}; std::atomic<int> mkLog{0}; std::atomic<unsigned> mkExcluded{};
// MARKERCARD (2026-11-27, JJ: markers must not rotate with the head, nor turn on their vertical axis unless the game camera turns):
// the piece keeps the game's own draw, shaders and textures; only g_WorldViewProj (VS cb0 rows 41-44, stage pixels -> stage clip,
// w = 1) is replaced in a copy of cb0 by rows that take the same stage NDC onto an upright card at the marker's world point facing
// the game camera's heading, through THIS eye's view x projection (native::marker_card, VR_WORLD_MARKERS_GUIDE §5b shortcut for a
// full-4x4 HUD shader). `aa fx markercard on|off` (ini MarkerCard, default on); off = the old per-eye viewport move.
std::atomic<bool> markerCard{true}; std::atomic<unsigned> mkCard{}, mkCardFail{}, mkNoAnchor{};
ID3D11Buffer* mkCb = nullptr; UINT mkCbSize = 0;
struct InstCall { bool on = false, indexed = false; unsigned count = 0, instances = 0, start = 0, startInstance = 0; int base = 0; };
bool marker_card_draw(ID3D11DeviceContext* ctx, unsigned n, const float* anchor, ID3D11RenderTargetView* eyeRtv, const D3D11_VIEWPORT& o, const InstCall& ic = {}) {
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
    if (ic.on) { bvr::frame_inspector::ScopedSuppress sup; if (ic.indexed) ctx->DrawIndexedInstanced(ic.count, ic.instances, ic.start, ic.base, ic.startInstance); else ctx->DrawInstanced(ic.count, ic.instances, ic.start, ic.startInstance); }
    else { bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev); start += t_subOff;
        if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start); }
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
    bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
    if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);
    ctx->PSSetConstantBuffers(0, 1, &b0);
    if (old[0] == b0) ctx->VSSetConstantBuffers(0, 1, &b0); if (old[1] == b0) ctx->HSSetConstantBuffers(0, 1, &b0);
    if (old[2] == b0) ctx->DSSetConstantBuffers(0, 1, &b0); if (old[3] == b0) ctx->GSSetConstantBuffers(0, 1, &b0);
    for (auto* o : old) if (o) o->Release(); b0->Release();
    if (grDraws.fetch_add(1) < 2) BVR_LOG("[ac4 godrays] ps %08X eye %d: drawn with this eye's camera", ph, ::bvr::aa::native::render_eye());
    return true;
}
// TAGJIT (2026-11-29, JJ: a tagged enemy's red outline "wobbling on top of the character ... not stable"; A/B: stops ONLY with DLSS off).
// Trace (re/ac4vr_2026-11-29_tagtrace.log): the glow is built by ps A3FB21A8 at 380x408 (quarter size) from a full-size mask drawn with
// the jittered camera - the sub-pixel DLSS nudge flips quarter-size texels every frame. Mode 1 (default): that one pass is drawn with its
// viewport moved back by the nudge (scaled to its size), so it samples the same spots every frame; everything else keeps the nudge.
// Mode 3 = the opposite sign (A/B), mode 2 = the nudge held at 0 while the pass ran in the last 0.5 s (softer), 0 = off.
// `aa fx tagjit 0|1|2|3` (ini TagJitter).
std::atomic<int> objMvDilate{1}, objMvGate{0};   // OBJDILATE (declared early: install/command read it)
std::atomic<int> tagJit{1}; std::atomic<unsigned> tagDejits{}, tagSeen{}; std::atomic<unsigned long long> tagSeenMs{0};
// OBJMV (2026-11-29, JJ: the tagged enemy's red outline wobbles; DLSS off cures it, TAGJIT did not = DLSS fed camera-only motion).
// The game ALREADY writes per-object motion: G-buffer target 3 (R8G8_UNORM, eye size) = sat((cur_ndc - prev_ndc) * 4 + 0.498) from
// g_WorldViewProjPrevFrame (gbuffer ps 848D2EEC & co.); ps AAAEBD1C then overwrites pixels beyond 999 m with camera motion only.
// (1) OBJMVPREC: that target is created R16G16_UNORM instead (8 bits = 1.5 px steps, far too coarse for an idle animation), views fixed.
// (2) At AAAEBD1C we draw the game's pass, copy target 3, and draw our copy of the camera pass WITHOUT the 999 m discard into our own
//     R16G16_FLOAT texture: object = target3 - game camera part (both with the game's own prev matrix, so static pixels cancel).
// (3) dlss.cpp adds that object motion to our per-eye camera vectors. Mode 1 = each eye its own; mode 2 = the right (update) eye's
//     object motion for both, reprojected into the left eye by depth (the left frame is HELD: its own game vectors see no world tick).
// `aa fx objmv 0|1|2` (ini ObjMv), `aa fx objmv stats` / `dump`; ini ObjMvPrec (creation only, default 1).
std::atomic<int> objMv{1};   /* SHIPMV 2026-12-01: MVCHECK + JJ "New is 100% better" -> own object term only */ std::atomic<bool> objMvPrec{true}; std::atomic<unsigned> objMvPromoted{}, objMvDraws{}, objMvViewFix{};
SRWLOCK promoLock = SRWLOCK_INIT; std::vector<void*> promoted;
bool is_promoted(void* r) { AcquireSRWLockShared(&promoLock); const bool f = std::find(promoted.begin(), promoted.end(), r) != promoted.end(); ReleaseSRWLockShared(&promoLock); return f; }
using CreateTex2D_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);
using CreateSRV_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_SHADER_RESOURCE_VIEW_DESC*, ID3D11ShaderResourceView**);
using CreateRTV_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_RENDER_TARGET_VIEW_DESC*, ID3D11RenderTargetView**);
CreateTex2D_t createTexO{}; CreateSRV_t createSrvO{}; CreateRTV_t createRtvO{};
HRESULT STDMETHODCALLTYPE createTex(ID3D11Device* d, const D3D11_TEXTURE2D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** out) {
    if (desc && !init && out && objMvPrec.load(std::memory_order_relaxed) && desc->Format == DXGI_FORMAT_R8G8_UNORM && desc->BindFlags == (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET) &&
        desc->Width >= 256 && desc->Height >= 256 && desc->MipLevels == 1 && desc->ArraySize == 1 && desc->SampleDesc.Count == 1 && !desc->MiscFlags && !desc->CPUAccessFlags && desc->Usage == D3D11_USAGE_DEFAULT) {
        D3D11_TEXTURE2D_DESC q = *desc; q.Format = DXGI_FORMAT_R16G16_UNORM;
        const HRESULT h = createTexO(d, &q, init, out);
        if (SUCCEEDED(h) && *out) { AcquireSRWLockExclusive(&promoLock); if (promoted.size() > 64) promoted.erase(promoted.begin()); promoted.push_back(*out); ReleaseSRWLockExclusive(&promoLock);
            if (objMvPromoted.fetch_add(1) < 12) BVR_LOG("[ac4 objmv] OBJMVPREC: motion target %ux%u created 16-bit (R16G16_UNORM) %p", q.Width, q.Height, (void*)*out); return h; }
        BVR_LOG("[ac4 objmv] OBJMVPREC: 16-bit creation FAILED %08lX - game's 8-bit kept", h);
    }
    return createTexO(d, desc, init, out);
}
// OBJMASK (2026-11-29, OBJPROBE: the tagged enemy's motion pixels hold the target's CLEAR value although every G-buffer shader encodes
// motion): suspect blend states that switch writes to target 3 (motion) off for some draws. Such states are noted at creation and a twin
// with target 3 written (no blending) is made; `aa fx objmv mask on|off` swaps the twin in at draw time (ini ObjMvMask, default off until
// judged). The log names the pixel shaders drawn with such a state.
using CreateBlend_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_BLEND_DESC*, ID3D11BlendState**);
CreateBlend_t createBlendO{}; std::atomic<bool> objMvMask{false}; std::atomic<unsigned> maskStates{}, maskDraws{}, maskSwaps{};
SRWLOCK maskLock = SRWLOCK_INIT; std::unordered_map<ID3D11BlendState*, ID3D11BlendState*> maskTwin; std::atomic<int> maskN{0};
HRESULT STDMETHODCALLTYPE createBlend(ID3D11Device* d, const D3D11_BLEND_DESC* desc, ID3D11BlendState** out) {
    const HRESULT h = createBlendO(d, desc, out);
    if (SUCCEEDED(h) && desc && out && *out && desc->IndependentBlendEnable && !desc->RenderTarget[3].RenderTargetWriteMask && desc->RenderTarget[0].RenderTargetWriteMask) {
        D3D11_BLEND_DESC q = *desc; q.RenderTarget[3] = D3D11_RENDER_TARGET_BLEND_DESC{FALSE, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, 0x3};
        ID3D11BlendState* tw = nullptr;
        if (SUCCEEDED(createBlendO(d, &q, &tw)) && tw) { AcquireSRWLockExclusive(&maskLock); maskTwin[*out] = tw; maskN = int(maskTwin.size()); ReleaseSRWLockExclusive(&maskLock);
            if (maskStates.fetch_add(1) < 12) BVR_LOG("[ac4 objmv] OBJMASK: blend state %p writes targets 0-2 (masks %X %X %X) but NOT target 3 - twin %p made",
                (void*)*out, desc->RenderTarget[0].RenderTargetWriteMask, desc->RenderTarget[1].RenderTargetWriteMask, desc->RenderTarget[2].RenderTargetWriteMask, (void*)tw); }
    }
    return h;
}
void objmv_mask(ID3D11DeviceContext* ctx) {
    if (!maskN.load(std::memory_order_relaxed) || !objMv.load(std::memory_order_relaxed)) return;
    ID3D11BlendState* b = nullptr; float f[4]; UINT m = 0; ctx->OMGetBlendState(&b, f, &m); if (!b) return;
    ID3D11BlendState* tw = nullptr; AcquireSRWLockShared(&maskLock); auto it = maskTwin.find(b); if (it != maskTwin.end()) tw = it->second; ReleaseSRWLockShared(&maskLock);
    if (tw) { ID3D11RenderTargetView* rt[4]{}; ctx->OMGetRenderTargets(4, rt, nullptr); bool motion = false;
        if (rt[3]) { ID3D11Resource* r = nullptr; rt[3]->GetResource(&r); motion = r && is_promoted(r); if (r) r->Release(); }
        for (auto* v : rt) if (v) v->Release();
        if (motion) { const unsigned k = maskDraws.fetch_add(1);
            if (k < 24) { ID3D11PixelShader* ps = nullptr; ctx->PSGetShader(&ps, nullptr, nullptr); BVR_LOG("[ac4 objmv] OBJMASK: draw onto the motion target with target 3 masked (ps %08X)%s", hash_of(ps), objMvMask.load() ? " - twin swapped in" : ""); if (ps) ps->Release(); }
            if (objMvMask.load(std::memory_order_relaxed)) { ctx->OMSetBlendState(tw, f, m); ++maskSwaps; } } }
    b->Release();
}
HRESULT STDMETHODCALLTYPE createSrv(ID3D11Device* d, ID3D11Resource* r, const D3D11_SHADER_RESOURCE_VIEW_DESC* desc, ID3D11ShaderResourceView** out) {
    if (desc && desc->Format == DXGI_FORMAT_R8G8_UNORM && is_promoted(r)) { auto q = *desc; q.Format = DXGI_FORMAT_R16G16_UNORM; ++objMvViewFix; return createSrvO(d, r, &q, out); }
    return createSrvO(d, r, desc, out);
}
HRESULT STDMETHODCALLTYPE createRtv(ID3D11Device* d, ID3D11Resource* r, const D3D11_RENDER_TARGET_VIEW_DESC* desc, ID3D11RenderTargetView** out) {
    if (desc && desc->Format == DXGI_FORMAT_R8G8_UNORM && is_promoted(r)) { auto q = *desc; q.Format = DXGI_FORMAT_R16G16_UNORM; ++objMvViewFix; return createRtvO(d, r, &q, out); }
    return createRtvO(d, r, desc, out);
}
const char* kObjMvHlsl = R"(
cbuffer G : register(b0) { float4 c[21]; };
cbuffer M : register(b5) { float4 m[5]; };
Texture2D tDepth : register(t1); SamplerState sDepth : register(s1);
Texture2D<float2> tMv : register(t3);
float2 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float3 ray : TEXCOORD1, float3 org : TEXCOORD2, float4 cur : TEXCOORD3) : SV_Target {
    float z = c[20].w / (tDepth.SampleLevel(sDepth, uv, 0).x + c[20].z);
    float4 w = float4(ray * z + org, 1);
    float pw = dot(w, m[3]); if (abs(pw) < 1e-6) return float2(0, 0);
    float2 cam = cur.xy - float2(dot(w, m[0]), dot(w, m[1])) / pw;
    float2 g = tMv.Load(int3(pos.xy, 0));
#if DBG == 1
    return g;
#elif DBG == 2
    return cam;
#elif DBG == 3
    return float2(pw, z);
#else
    if (any(g <= 0.00002) || any(g >= 0.99998)) return float2(8, 8);
#if UNK == 1
    if (all(abs(g - 0.498) < 0.0004) && dot(cam, cam) > 0.0001) return float2(0, 0);       // no motion written: camera motion only
#elif UNK == 2
    if (all(abs(g - 0.498) < 0.0004) && dot(cam, cam) > 0.0001) return float2(3.9, 3.9);   // no motion written: send DLSS off screen = no history
#elif UNK == 3
    if (z < 0.5) return float2(0, 0);       // TAGPOST-11: depth implausibly near (tagged guard) -> camera motion only
#elif UNK == 4
    if (z < 0.5) return float2(3.9, 3.9);   // TAGPOST-11: depth implausibly near -> DLSS drops history there
#endif
    return (g - 0.498) * DECODE - cam;
#endif
})";
struct ObjEye { ID3D11Texture2D* copy{}; ID3D11ShaderResourceView* copySrv{}; ID3D11Texture2D* obj{}; ID3D11RenderTargetView* objRtv{}; ID3D11ShaderResourceView* objSrv{};
    ID3D11Texture2D* stage{}; unsigned w{}, h{}; DXGI_FORMAT fmt{}; ULONGLONG writtenMs{}; bool stagePending{}; ULONGLONG lastStatMs{}; };
ObjEye objEye[2]; /* OBJUNK: pixels whose motion target kept its clear value */ ID3D11PixelShader* psObjMvV[8]{}; std::atomic<int> objMvUnk{0}; ID3D11PixelShader* psObjMv{}; bool objMvTried{}; std::atomic<int> objMvDbg{0}; std::atomic<bool> objMvDump{false}; std::atomic<bool> objMvStatsNow{false};
template <class T> void rel(T*& p) { if (p) { p->Release(); p = nullptr; } }
void obj_release(ObjEye& e) { rel(e.copySrv); rel(e.copy); rel(e.objSrv); rel(e.objRtv); rel(e.obj); rel(e.stage); e.w = e.h = 0; e.stagePending = false; }
bool obj_ensure(ID3D11Device* dev, ObjEye& e, const D3D11_TEXTURE2D_DESC& rd) {
    if (e.obj && e.w == rd.Width && e.h == rd.Height && e.fmt == rd.Format) return true;
    obj_release(e);
    D3D11_TEXTURE2D_DESC c = rd; c.BindFlags = D3D11_BIND_SHADER_RESOURCE; c.MiscFlags = 0; c.CPUAccessFlags = 0; c.Usage = D3D11_USAGE_DEFAULT;
    D3D11_TEXTURE2D_DESC o = c; o.Format = DXGI_FORMAT_R16G16_FLOAT; o.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    D3D11_TEXTURE2D_DESC s = o; s.BindFlags = 0; s.Usage = D3D11_USAGE_STAGING; s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev->CreateTexture2D(&c, nullptr, &e.copy)) || FAILED(dev->CreateShaderResourceView(e.copy, nullptr, &e.copySrv)) ||
        FAILED(dev->CreateTexture2D(&o, nullptr, &e.obj)) || FAILED(dev->CreateRenderTargetView(e.obj, nullptr, &e.objRtv)) || FAILED(dev->CreateShaderResourceView(e.obj, nullptr, &e.objSrv)) ||
        FAILED(dev->CreateTexture2D(&s, nullptr, &e.stage))) { obj_release(e); BVR_LOG("[ac4 objmv] texture creation FAILED (%ux%u fmt %u)", rd.Width, rd.Height, unsigned(rd.Format)); return false; }
    e.w = rd.Width; e.h = rd.Height; e.fmt = rd.Format;
    BVR_LOG("[ac4 objmv] per-eye object motion textures %ux%u (game motion target fmt %u)", e.w, e.h, unsigned(rd.Format)); return true;
}
ID3D11PixelShader* objmv_ps(ID3D11Device* dev) {
    if (objMvTried) return psObjMv; objMvTried = true;
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll"); if (!dc) { BVR_LOG("[ac4 objmv] d3dcompiler_47 missing"); return nullptr; }
    using Compile_t = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    auto compile = reinterpret_cast<Compile_t>(GetProcAddress(dc, "D3DCompile")); if (!compile) return nullptr;
    for (int v = 0; v < 8; ++v) {   // DBG 0 = object motion; 1 = raw game target; 2 = game camera part; 3 = (prev w, view z); 4 / 5 = object motion with OBJUNK 1 / 2
        struct Macro { const char* n; const char* d; } defs[4] = {{"DBG", v == 1 ? "1" : v == 2 ? "2" : v == 3 ? "3" : "0"}, {"DECODE", objMvEnc.load() ? "2.0" : "0.25"}, {"UNK", v == 4 ? "1" : v == 5 ? "2" : v == 6 ? "3" : v == 7 ? "4" : "0"}, {nullptr, nullptr}};
        ID3DBlob* code = nullptr; ID3DBlob* err = nullptr;
        if (FAILED(compile(kObjMvHlsl, strlen(kObjMvHlsl), "ac4_objmv", defs, nullptr, "main", "ps_4_0", 0, 0, &code, &err)) || !code) {
            BVR_LOG("[ac4 objmv] shader %d compile FAILED: %s", v, err ? static_cast<const char*>(err->GetBufferPointer()) : "?"); if (err) err->Release(); return nullptr; }
        dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &psObjMvV[v]); code->Release(); if (err) err->Release(); }
    psObjMv = psObjMvV[0];
    BVR_LOG("[ac4 objmv] object-motion pass %s", psObjMv ? "ready" : "FAILED"); return psObjMv;
}
float half_to_float(uint16_t h) { const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, f = h & 1023; float v;
    if (!e) v = std::ldexp(float(f), -24); else if (e == 31) v = 65504.f; else v = std::ldexp(float(f | 1024), int(e) - 25); return s ? -v : v; }
unsigned probeX[2]{}, probeY[2]{}; float probeV[2]{};   // OBJPROBE: the pixel with the largest object motion (dbg 0), re-read in dbg 1/2/3
void objmv_stats(ID3D11DeviceContext* ctx, ObjEye& e, int eye) {   // non-blocking read-back every ~2 s (or on request)
    const ULONGLONG now = GetTickCount64();
    if (e.stagePending) {
        D3D11_MAPPED_SUBRESOURCE mp{}; if (ctx->Map(e.stage, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mp) != S_OK) return;
        unsigned moving = 0, sat = 0; double sum = 0; float mx = 0; const float hw = e.w * .5f, hh = e.h * .5f;
        {   // raw value census (DBG modes): finite min / max per channel, NaN / inf counts, centre and a near-ground pixel
            float lo[2]{1e30f, 1e30f}, hi[2]{-1e30f, -1e30f}; unsigned nan = 0, inf = 0; float ctr[2]{}, low[2]{};
            for (unsigned y = 0; y < e.h; y += 2) { const uint16_t* row = reinterpret_cast<const uint16_t*>(static_cast<const char*>(mp.pData) + size_t(y) * mp.RowPitch);
                for (unsigned x = 0; x < e.w; x += 2) for (int k = 0; k < 2; ++k) { const uint16_t hv = row[2 * x + k];
                    if ((hv & 0x7C00) == 0x7C00) { if (hv & 0x3FF) ++nan; else ++inf; continue; } const float f = half_to_float(hv); lo[k] = std::min(lo[k], f); hi[k] = std::max(hi[k], f); } }
            const uint16_t* rc = reinterpret_cast<const uint16_t*>(static_cast<const char*>(mp.pData) + size_t(e.h / 2) * mp.RowPitch) + 2 * (e.w / 2);
            const uint16_t* rl = reinterpret_cast<const uint16_t*>(static_cast<const char*>(mp.pData) + size_t(e.h * 7 / 8) * mp.RowPitch) + 2 * (e.w / 2);
            ctr[0] = half_to_float(rc[0]); ctr[1] = half_to_float(rc[1]); low[0] = half_to_float(rl[0]); low[1] = half_to_float(rl[1]);
            BVR_LOG("[ac4 objmv] eye %c dbg %d raw: x %.5f..%.5f y %.5f..%.5f | NaN %u inf %u (of %u samples) | centre %.5f %.5f | ground %.5f %.5f", eye ? 'R' : 'L', objMvDbg.load(),
                lo[0], hi[0], lo[1], hi[1], nan, inf, (e.w / 2) * (e.h / 2) * 2, ctr[0], ctr[1], low[0], low[1]); }
        const bool dump = objMvDump.load() && eye == 1 ? objMvDump.exchange(false) || true : objMvDump.load();
        std::vector<unsigned char> img; if (dump) img.assign(size_t(e.w) * e.h * 3, 0);
        for (unsigned y = 0; y < e.h; ++y) { const uint16_t* row = reinterpret_cast<const uint16_t*>(static_cast<const char*>(mp.pData) + size_t(y) * mp.RowPitch);
            for (unsigned x = 0; x < e.w; ++x) { const float ox = half_to_float(row[2 * x]), oy = half_to_float(row[2 * x + 1]);
                unsigned char* p = dump ? &img[(size_t(e.h - 1 - y) * e.w + x) * 3] : nullptr;
                if (std::fabs(ox) > 4 || std::fabs(oy) > 4) { ++sat; if (p) { p[0] = 255; p[2] = 255; } continue; }
                const float px = std::sqrt(ox * hw * ox * hw + oy * hh * oy * hh); if (px > .1f) { ++moving; sum += px; if (px > mx && !objMvDbg.load(std::memory_order_relaxed)) { probeX[eye] = x; probeY[eye] = y; } mx = std::max(mx, px); }
                if (x == probeX[eye] && y == probeY[eye]) { probeV[0] = ox; probeV[1] = oy; }
                if (p) { p[1] = (unsigned char)std::min(255.f, px * 128.f); p[2] = (unsigned char)std::clamp(128.f + ox * hw * 64.f, 0.f, 255.f); p[0] = (unsigned char)std::clamp(128.f + oy * hh * 64.f, 0.f, 255.f); } } }
        ctx->Unmap(e.stage, 0); e.stagePending = false;
        BVR_LOG("[ac4 objmv] probe eye %c dbg %d at %u,%u: %.5f %.5f", eye ? 'R' : 'L', objMvDbg.load(), probeX[eye], probeY[eye], probeV[0], probeV[1]);
        BVR_LOG("[ac4 objmv] eye %c: object-motion pixels %u (%.2f %%, > 0.1 px) mean %.2f px max %.1f px | saturated %u | mode %d | promoted %u viewfix %u draws %u | scale patch enc %u dec %u", eye ? 'R' : 'L', moving,
            100.0 * moving / (double(e.w) * e.h), moving ? sum / moving : 0.0, mx, sat, objMv.load(), objMvPromoted.load(), objMvViewFix.load(), objMvDraws.load(), objMvEnc.load(), objMvDec.load());
        if (dump) { wchar_t path[MAX_PATH]; swprintf_s(path, L"%s\\captures\\objmv_%c_%llu.bmp", log::data_dir(), eye ? L'R' : L'L', now);
            FILE* f = nullptr; if (!_wfopen_s(&f, path, L"wb") && f) { const unsigned rowB = (e.w * 3 + 3) & ~3u, sz = 54 + rowB * e.h; unsigned char hd[54]{'B', 'M'};
                auto put = [&](int o, uint32_t v) { memcpy(hd + o, &v, 4); }; put(2, sz); put(10, 54); put(14, 40); put(18, e.w); put(22, e.h); hd[26] = 1; hd[28] = 24; put(34, rowB * e.h);
                fwrite(hd, 1, 54, f); std::vector<unsigned char> pad(rowB, 0);   // green = speed (px x128), red / blue = x / y direction (128 = 0), magenta = saturated
                for (unsigned y = 0; y < e.h; ++y) { memcpy(pad.data(), &img[size_t(y) * e.w * 3], e.w * 3); fwrite(pad.data(), 1, rowB, f); } fclose(f);
                BVR_LOG("[ac4 objmv] dump %ls", path); } }
        e.lastStatMs = now; return;
    }
    /* on request only: the CPU walk cost ~50 ms per eye every 2 s (perf A/B 2026-11-29) */ if (objMvStatsNow.load() || objMvDump.load()) { ctx->CopyResource(e.stage, e.obj); e.stagePending = true; e.lastStatMs = now; if (eye) objMvStatsNow = false; }
}
// MVWATCH (TAGPOST-4, 2026-11-30): tagged guards end the frame with the motion target's CLEAR value although their G-buffer draws
// write it (masks F, current != previous matrices). `aa fx mvwatch L|R [x y]` (default: the OBJPROBE pixel of that eye): on that eye's
// next frame, one texel of the motion target is copied before EVERY draw into a staging row; the next frame logs each draw before
// which the value changed = the draw (or clear) just before it wrote it.
ID3D11Texture2D* motionTexE[2]{}; ID3D11Texture2D* mvwStage{}; std::atomic<int> mvwState{0}; int mvwEye = 0, mvwX = 0, mvwY = 0, mvwN = 0; bool mvwSeen = false;
struct MvwDraw { uint32_t ps, vs; unsigned n; int rtHasMotion; };
MvwDraw mvwDraws[4096];
void mvwatch_draw(ID3D11DeviceContext* ctx, unsigned n) {
    const int st = mvwState.load(std::memory_order_relaxed); if (!st) return;
    const int re = ::bvr::aa::native::render_eye(); const int eye = re > 0 ? 1 : re < 0 ? 0 : -1;
    if (st == 1) {   // armed: wait for the start of the chosen eye's frame
        if (eye != mvwEye) { mvwSeen = true; return; } if (!mvwSeen || !motionTexE[mvwEye]) return;
        D3D11_TEXTURE2D_DESC d{}; motionTexE[mvwEye]->GetDesc(&d);
        if (!mvwStage) { ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); D3D11_TEXTURE2D_DESC sd{}; sd.Width = 4096; sd.Height = 1; sd.MipLevels = 1; sd.ArraySize = 1; sd.Format = d.Format;
            sd.SampleDesc.Count = 1; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; if (dev) { dev->CreateTexture2D(&sd, nullptr, &mvwStage); dev->Release(); }
            if (!mvwStage) { BVR_LOG("[ac4 mvwatch] staging FAILED (fmt %u)", unsigned(d.Format)); mvwState = 0; return; } }
        mvwN = 0; mvwState = 2; BVR_LOG("[ac4 mvwatch] recording eye %c at %d,%d (target %ux%u fmt %u)", mvwEye ? 'R' : 'L', mvwX, mvwY, d.Width, d.Height, unsigned(d.Format));
    }
    if (mvwState.load() == 2) {
        if (eye != mvwEye || mvwN >= 4096) { mvwState = 3; return; }
        D3D11_BOX b{unsigned(mvwX), unsigned(mvwY), 0, unsigned(mvwX) + 1, unsigned(mvwY) + 1, 1};
        { bvr::frame_inspector::ScopedSuppress sup; ctx->CopySubresourceRegion(mvwStage, 0, unsigned(mvwN), 0, 0, motionTexE[mvwEye], 0, &b); }
        int has = 0; { ID3D11RenderTargetView* rt[8]{}; ctx->OMGetRenderTargets(8, rt, nullptr); for (int i = 0; i < 8; ++i) if (rt[i]) { ID3D11Resource* r = nullptr; rt[i]->GetResource(&r); if (r == motionTexE[mvwEye]) has = i + 1; if (r) r->Release(); rt[i]->Release(); } }
        mvwDraws[mvwN++] = MvwDraw{cur_ph(ctx), cur_vh(ctx), n, has};
        return;
    }
    if (mvwState.load() == 3) {   // read back (non-blocking)
        D3D11_MAPPED_SUBRESOURCE m{}; if (ctx->Map(mvwStage, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m) != S_OK) return;
        D3D11_TEXTURE2D_DESC d{}; mvwStage->GetDesc(&d); const unsigned bpp = d.Format == DXGI_FORMAT_R8G8_UNORM ? 2 : d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || d.Format == DXGI_FORMAT_R16G16B16A16_UNORM ? 8 : 4;
        auto val = [&](int i, float& x, float& y) { const uint8_t* p = static_cast<const uint8_t*>(m.pData) + i * bpp;
            if (bpp == 2) { x = p[0] / 255.f; y = p[1] / 255.f; }
            else if (d.Format == DXGI_FORMAT_R16G16_FLOAT || d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) { uint16_t a, b; memcpy(&a, p, 2); memcpy(&b, p + 2, 2);
                auto h = [](uint16_t v) { const int e = (v >> 10) & 31, f = v & 1023; float r = e ? std::ldexp(float(f | 1024), e - 25) : std::ldexp(float(f), -24); return (v & 0x8000) ? -r : r; }; x = h(a); y = h(b); }
            else { uint16_t a, b; memcpy(&a, p, 2); memcpy(&b, p + 2, 2); x = a / 65535.f; y = b / 65535.f; } };
        float px = -9, py = -9; unsigned changes = 0;
        for (int i = 0; i < mvwN; ++i) { float x, y; val(i, x, y);
            if (x != px || y != py) { ++changes; const MvwDraw& w = mvwDraws[i];
                const MvwDraw* prv = i ? &mvwDraws[i - 1] : nullptr;
                BVR_LOG("[ac4 mvwatch] before draw %d (ps %08X vs %08X n %u motion-RT %d): %.5f %.5f | changed by draw %d (ps %08X vs %08X n %u motion-RT %d) or a clear/copy after it",
                    i, w.ps, w.vs, w.n, w.rtHasMotion, x, y, i - 1, prv ? prv->ps : 0, prv ? prv->vs : 0, prv ? prv->n : 0, prv ? prv->rtHasMotion : 0);
                px = x; py = y; } }
        ctx->Unmap(mvwStage, 0); BVR_LOG("[ac4 mvwatch] done: %d draws, %u value changes", mvwN, changes); mvwState = 0;
    }
}
// MVBLOCK (TAGPOST-5, 2026-11-30): a 48x48 block (render pixels) around a point, recorded before every draw that binds the motion
// target (and the draw after it) for one eye frame: motion target, G-buffer target 0 (albedo) and target 2 (lighting accumulation,
// where the tag's glow goes). The next frame logs, per draw, how many block pixels each target changed and how many motion pixels it
// set to the CLEAR value, with the draw's shaders, count, slot-3 write mask, depth-stencil state and texture slot 5.
// `aa fx mvblock L|R x y` (render pixels). One-shot; staging atlases 16368x192 (341 tiles a row, 1364 snapshots).
constexpr int kMbS = 48, kMbPerRow = 341, kMbMax = 1364;
ID3D11Texture2D* mbStage[3]{}; std::atomic<int> mbState{0}; int mbEye = 0, mbX = 0, mbY = 0, mbN = 0, mbDraw = 0; bool mbSeen = false, mbPrevBound = false;
struct MbInfo { int draw; uint32_t ps, vs; unsigned n; unsigned mask3; void* dss; UINT sref; void* t5; void* blend; };
MbInfo mbInfo[kMbMax]; MbInfo mbLast{};
ID3D11Texture2D* mbSrc[3]{};
void mb_snap(ID3D11DeviceContext* ctx) {
    const int x = (mbN % kMbPerRow) * kMbS, y = (mbN / kMbPerRow) * kMbS;
    D3D11_BOX b{unsigned(mbX - kMbS / 2), unsigned(mbY - kMbS / 2), 0, unsigned(mbX + kMbS / 2), unsigned(mbY + kMbS / 2), 1};
    bvr::frame_inspector::ScopedSuppress sup;
    for (int k = 0; k < 3; ++k) if (mbStage[k] && mbSrc[k]) ctx->CopySubresourceRegion(mbStage[k], 0, unsigned(x), unsigned(y), 0, mbSrc[k], 0, &b);
}
void mvblock_draw(ID3D11DeviceContext* ctx, unsigned n) {
    const int st = mbState.load(std::memory_order_relaxed); if (!st) return;
    const int re = ::bvr::aa::native::render_eye(); const int eye = re > 0 ? 1 : re < 0 ? 0 : -1;
    ID3D11Texture2D* mt = motionTexE[mbEye];
    if (st == 1) { if (eye != mbEye) { mbSeen = true; return; } if (!mbSeen || !mt) return; mbN = 0; mbDraw = 0; mbPrevBound = false; for (auto*& t : mbSrc) t = nullptr; mbState = 2; BVR_LOG("[ac4 mvblock] recording eye %c around %d,%d", mbEye ? 'R' : 'L', mbX, mbY); }
    if (mbState.load() == 2) {
        if (eye != mbEye || mbN >= kMbMax - 1) { if (mbPrevBound && mbN < kMbMax && mbSrc[0]) { mbInfo[mbN] = mbLast; mb_snap(ctx); ++mbN; } mbState = 3; return; }
        ID3D11RenderTargetView* rt[8]{}; ctx->OMGetRenderTargets(8, rt, nullptr); int slot = -1; ID3D11Resource* res[8]{};
        for (int i = 0; i < 8; ++i) if (rt[i]) { rt[i]->GetResource(&res[i]); if (res[i] == mt) slot = i; }
        const bool bound = slot >= 0;
        if (bound && slot == 3 && res[0] && res[2] && !mbSrc[0]) {   // learn the G-buffer targets once and create the atlases
            mbSrc[0] = mt; mbSrc[1] = static_cast<ID3D11Texture2D*>(res[0]); mbSrc[2] = static_cast<ID3D11Texture2D*>(res[2]);
            ID3D11Device* dev = nullptr; ctx->GetDevice(&dev);
            for (int k = 0; k < 3 && dev; ++k) { D3D11_TEXTURE2D_DESC d{}; mbSrc[k]->GetDesc(&d); D3D11_TEXTURE2D_DESC sd{}; if (mbStage[k]) mbStage[k]->GetDesc(&sd);
                if (mbStage[k] && sd.Format != d.Format) { mbStage[k]->Release(); mbStage[k] = nullptr; }
                if (!mbStage[k]) { sd = {}; sd.Width = kMbS * kMbPerRow; sd.Height = kMbS * 4; sd.MipLevels = 1; sd.ArraySize = 1; sd.Format = d.Format; sd.SampleDesc.Count = 1; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    dev->CreateTexture2D(&sd, nullptr, &mbStage[k]); BVR_LOG("[ac4 mvblock] atlas %d fmt %u %s", k, unsigned(d.Format), mbStage[k] ? "ok" : "FAILED"); } }
            if (dev) dev->Release(); }
        if ((bound || mbPrevBound) && mbSrc[0]) { mbInfo[mbN] = mbLast; mb_snap(ctx); ++mbN; }   // state BEFORE this draw = after the previous one
        if (bound) { MbInfo& m = mbLast; m.draw = mbDraw; m.ps = cur_ph(ctx); m.vs = cur_vh(ctx); m.n = n;
            ID3D11BlendState* bs = nullptr; float bf[4]; UINT sm; ctx->OMGetBlendState(&bs, bf, &sm); D3D11_BLEND_DESC bd{}; if (bs) bs->GetDesc(&bd); m.mask3 = bs ? bd.RenderTarget[bd.IndependentBlendEnable ? slot : 0].RenderTargetWriteMask : 0xF; m.blend = bs; if (bs) bs->Release();
            ID3D11DepthStencilState* ds = nullptr; ctx->OMGetDepthStencilState(&ds, &m.sref); m.dss = ds; if (ds) ds->Release();
            ID3D11ShaderResourceView* sv = nullptr; ctx->PSGetShaderResources(5, 1, &sv); m.t5 = nullptr; if (sv) { ID3D11Resource* r = nullptr; sv->GetResource(&r); m.t5 = r; if (r) r->Release(); sv->Release(); } }
        else mbLast.draw = -1;
        mbPrevBound = bound; ++mbDraw;
        for (int i = 0; i < 8; ++i) { if (res[i]) res[i]->Release(); if (rt[i]) rt[i]->Release(); }
        return;
    }
    if (mbState.load() == 3) {
        if (!mbStage[0] || !mbStage[1] || !mbStage[2] || mbN < 2) { BVR_LOG("[ac4 mvblock] nothing recorded (%d snapshots)", mbN); mbState = 0; return; }
        D3D11_MAPPED_SUBRESOURCE m[3]{};
        for (int k = 0; k < 3; ++k) if (ctx->Map(mbStage[k], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m[k]) != S_OK) { for (int j = 0; j < k; ++j) ctx->Unmap(mbStage[j], 0); return; }
        D3D11_TEXTURE2D_DESC d1{}; mbStage[1]->GetDesc(&d1); D3D11_TEXTURE2D_DESC d2{}; mbStage[2]->GetDesc(&d2);
        auto bpp = [](DXGI_FORMAT f) { return f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R16G16B16A16_UNORM ? 8u : f == DXGI_FORMAT_R8G8_UNORM ? 2u : 4u; };
        const unsigned b0 = 4, b1 = bpp(d1.Format), b2 = bpp(d2.Format);
        auto px = [&](int k, int snap, int i, int j, unsigned bp) { const int x = (snap % kMbPerRow) * kMbS + i, y = (snap / kMbPerRow) * kMbS + j; return static_cast<const uint8_t*>(m[k].pData) + size_t(y) * m[k].RowPitch + size_t(x) * bp; };
        unsigned logged = 0; std::unordered_map<void*, int> dssId;
        for (int s = 1; s < mbN; ++s) {
            unsigned cm = 0, cclr = 0, ca = 0, cl = 0;
            for (int j = 0; j < kMbS; ++j) for (int i = 0; i < kMbS; ++i) {
                const uint8_t* a = px(0, s - 1, i, j, b0); const uint8_t* b = px(0, s, i, j, b0);
                if (memcmp(a, b, b0)) { ++cm; uint16_t u, v; memcpy(&u, b, 2); memcpy(&v, b + 2, 2); if (std::abs(int(u) - 32637) < 40 && std::abs(int(v) - 32637) < 40) ++cclr; }
                if (memcmp(px(1, s - 1, i, j, b1), px(1, s, i, j, b1), b1)) ++ca;
                if (memcmp(px(2, s - 1, i, j, b2), px(2, s, i, j, b2), b2)) ++cl; }
            const MbInfo& f = mbInfo[s];   // the draw between snapshot s-1 and s
            if ((cm || ca || cl) && f.draw >= 0 && logged++ < 150) { auto it = dssId.find(f.dss); const int id = it == dssId.end() ? (dssId[f.dss] = int(dssId.size())) : it->second;
                BVR_LOG("[ac4 mvblock] draw %d ps %08X vs %08X n %u | albedo px %u light px %u motion px %u (to CLEAR %u) | mask3 %X dss %p (#%d) sref %u t5 %p blend %p",
                    f.draw, f.ps, f.vs, f.n, ca, cl, cm, cclr, f.mask3, f.dss, id, f.sref, f.t5, f.blend); }
        }
        { unsigned clr = 0; for (int j = 0; j < kMbS; ++j) for (int i = 0; i < kMbS; ++i) { uint16_t u, v; const uint8_t* b = px(0, mbN - 1, i, j, b0); memcpy(&u, b, 2); memcpy(&v, b + 2, 2); if (std::abs(int(u) - 32637) < 40 && std::abs(int(v) - 32637) < 40) ++clr; }
          BVR_LOG("[ac4 mvblock] done: %d draws, %d snapshots, %u lines; block pixels holding the CLEAR motion value at the end: %u of %d", mbDraw, mbN, logged, clr, kMbS * kMbS); }
        for (int k = 0; k < 3; ++k) ctx->Unmap(mbStage[k], 0);
        mbState = 0;
    }
}
// TAGDEPTH (TAGPOST-6, 2026-11-30). Same guard before / after tagging (HEADSET MVBLOCK): untagged he is drawn with the characters
// (stencil ref 128, dss #0); tagged, the same shaders are drawn LATER with another depth-stencil state and stencil ref 64. Motion is
// written either way. Suspect: that late state does not WRITE depth, so DLSS + our object motion see the wall/ground behind him.
// `aa fx dssinfo`: logs the desc of every (depth-stencil state, ref) used by G-buffer draws (motion target bound) for 2 eye frames.
// `aa fx tagdepth 0|1|2|3` (test, not saved): G-buffer draws with stencil ref 64 ->
//   1 = drawn as the game does, then once more DEPTH ONLY (no colour) with depth write on (the game's own depth test direction)
//   2 = drawn with stencil ref 128 instead of 64 (diagnostic: the untagged mark)
//   3 = drawn with the untagged characters' depth-stencil state + ref 128 (diagnostic: exactly as untagged, depth + stencil)
std::atomic<int> tagDepth{0}, dssInfo{0}; std::atomic<unsigned long long> dssInfoMs{0}; std::atomic<unsigned> tagDepthDraws{}, tagDepthNoDsv{};
std::unordered_map<uint64_t, bool> dssLogged; ID3D11DepthStencilState* dssNormal = nullptr; UINT dssNormalRef = 128; D3D11_DEPTH_STENCIL_DESC dssNormalDesc{}; bool dssNormalSeen = false;
std::unordered_map<void*, ID3D11DepthStencilState*> tagDepthStates, tagNoDepthStates; ID3D11DepthStencilState* tagTrueDepth = nullptr; std::atomic<unsigned> tagVpLog{}; ID3D11BlendState* tagNoColour = nullptr;
int gbuf_motion_slot(ID3D11DeviceContext* ctx) {
    const int re = ::bvr::aa::native::render_eye(); ID3D11Texture2D* mt = motionTexE[re > 0 ? 1 : 0]; if (!mt) return -1;
    int slot = -1; ID3D11RenderTargetView* rt[8]{}; ctx->OMGetRenderTargets(8, rt, nullptr);
    for (int i = 0; i < 8; ++i) if (rt[i]) { ID3D11Resource* r = nullptr; rt[i]->GetResource(&r); if (r == mt) slot = i; if (r) r->Release(); rt[i]->Release(); }
    return slot;
}
void log_dss(ID3D11DepthStencilState* ds, UINT ref, uint32_t ps) {
    D3D11_DEPTH_STENCIL_DESC d{}; ds->GetDesc(&d);
    BVR_LOG("[ac4 dssinfo] dss %p ref %u (first ps %08X): depth test %d write %d func %d | stencil %d read %02X write %02X | front fail %d dfail %d pass %d func %d | back fail %d dfail %d pass %d func %d",
        ds, ref, ps, d.DepthEnable, d.DepthWriteMask, d.DepthFunc, d.StencilEnable, d.StencilReadMask, d.StencilWriteMask,
        d.FrontFace.StencilFailOp, d.FrontFace.StencilDepthFailOp, d.FrontFace.StencilPassOp, d.FrontFace.StencilFunc,
        d.BackFace.StencilFailOp, d.BackFace.StencilDepthFailOp, d.BackFace.StencilPassOp, d.BackFace.StencilFunc);
}
// TAGPOST-9 (2026-11-30): the guard VS (BF1A7915 & co.) outputs SV_Position = (dot(p,c41), dot(p,c42), dot(p,c43), dot(p,c44)) of
// g_WorldViewProj (VS cb0 offset 656). The tagged group writes a pinned-near depth while the viewport range is 0..1 (TAGPOST-8) ->
// the pin should be in the z row c43. Untagged characters (ref 128) give the projection's depth mapping: c43 = A*c44 + B*(0,0,0,1).
// Mode 8: after each tagged draw, redraw it DEPTH ONLY with c43 rebuilt as A*c44 + B (depth func ALWAYS, only on pixels whose stencil
// has bit 0x40 = the tagged body), so DLSS + object motion read his true distance; colours, outline, through-walls untouched.
// REDUNDANCY (JJ 2026-11-30: no more close/rebuild per guess) - all live: `aa fx tagz which all|body|shell`, `aa fx tagz stencil on|off`,
// `aa fx tagz func always|lequal`, `aa fx tagz set A B` (manual mapping), `aa fx tagz learn` (forget + relearn), `aa fx tagz dump` (raw c41-44 + c53-56
// of the next tagged AND untagged draw), `aa fx tagz source any|untagged|prev`.
std::atomic<int> tagZWhich{0}, tagZStencil{1}, tagZFunc{0}, tagZSource{0}, tagZDump{0};
std::atomic<float> tagZA{0.f}, tagZB{0.f}; std::atomic<bool> tagZLearned{false}; std::atomic<unsigned> tagZLog{}, tagZDraws{}, tagZFail{};
std::unordered_map<unsigned, ID3D11Buffer*> tagZCopies; ID3D11Buffer* tagZRow = nullptr; ID3D11DepthStencilState* tagZStates[2][2]{};
bool vs_wvp(ID3D11DeviceContext* ctx, float* m, ID3D11Buffer** keep = nullptr) {   // c41..c44 (16 floats) from the VS cb0 shadow
    ID3D11Buffer* b = nullptr; ctx->VSGetConstantBuffers(0, 1, &b); if (!b) return false;
    float c[45 * 4]{}; const unsigned got = bvr::frame_inspector::cb_shadow(b, c, sizeof c);
    if (keep) *keep = b; else b->Release();
    if (got < sizeof c) { if (tagZFail.fetch_add(1) < 6) BVR_LOG("[ac4 tagz] no constant copy for vs %08X (got %u of %u bytes)", cur_vh(ctx), got, unsigned(sizeof c)); return false; }
    memcpy(m, c + 41 * 4, 16 * sizeof(float)); return true;
}
void tagz_dump(ID3D11DeviceContext* ctx, const char* what) {
    ID3D11Buffer* b = nullptr; ctx->VSGetConstantBuffers(0, 1, &b); if (!b) return; float c[57 * 4]{}; const unsigned got = bvr::frame_inspector::cb_shadow(b, c, sizeof c); b->Release();
    BVR_LOG("[ac4 tagz dump] %s vs %08X ps %08X (%u bytes)", what, cur_vh(ctx), cur_ph(ctx), got);
    for (int r = 41; r <= 56; ++r) if (r <= 44 || r >= 53) BVR_LOG("[ac4 tagz dump]   c%d %.6f %.6f %.6f %.6f", r, c[r * 4], c[r * 4 + 1], c[r * 4 + 2], c[r * 4 + 3]);
}
void tagz_learn(ID3D11DeviceContext* ctx) {   // from an untagged character draw (ref 128)
    if (tagZDump.load() & 2) { tagZDump &= ~2; tagz_dump(ctx, "UNTAGGED (ref 128)"); }
    if (tagZSource.load() == 1 || tagZSource.load() == 2 || tagZLearned.load()) return;   // learned once; `tagz learn` relearns
    float m[16]; if (!vs_wvp(ctx, m)) return; const float* z = m + 8; const float* w = m + 12;
    int k = 0; for (int i = 1; i < 3; ++i) if (std::fabs(w[i]) > std::fabs(w[k])) k = i;
    if (std::fabs(w[k]) < 1e-6f) return;
    const float A = z[k] / w[k], B = z[3] - A * w[3];
    float res = 0; for (int i = 0; i < 3; ++i) res = std::max(res, std::fabs(z[i] - A * w[i]));
    if (res > 1e-3f * (std::fabs(z[k]) + 1e-3f)) { if (tagZLog.fetch_add(1) < 4) BVR_LOG("[ac4 tagz] untagged row not of the form A*w+B (residual %.6f) - skipped", res); return; }
    if (!(A > 0.5f && A < 1.5f)) { if (tagZLog.fetch_add(1) < 4) BVR_LOG("[ac4 tagz] untagged mapping z = %.6f w + %.6f is not a standard depth row - skipped", A, B); return; }
    const bool first = !tagZLearned.load(); tagZA = A; tagZB = B; tagZLearned = true;
    if (first) BVR_LOG("[ac4 tagz] depth mapping learned from an untagged character: z = %.6f * w + %.6f", A, B);
}
template <class F> bool tagz_draw(ID3D11DeviceContext* ctx, ID3D11Device* dev, ID3D11DepthStencilState* ds, UINT ref, const F& draw) {
    if (tagZDump.load() & 1) { tagZDump &= ~1; tagz_dump(ctx, "TAGGED (ref 64)"); }
    { const int wh = tagZWhich.load(); D3D11_DEPTH_STENCIL_DESC d{}; ds->GetDesc(&d); const bool body = d.FrontFace.StencilFunc == D3D11_COMPARISON_ALWAYS;
      if ((wh == 1 && !body) || (wh == 2 && body)) return false; }
    ID3D11Buffer* b = nullptr; float m[16]; if (!vs_wvp(ctx, m, &b)) { if (b) b->Release(); return false; }
    if (!tagZLearned.load() && (tagZSource.load() == 0 || tagZSource.load() == 2)) {   // fallback: the guard's own previous-frame matrix g_WorldViewProjPrevFrame (c53..c56)
        float c[57 * 4]{}; if (bvr::frame_inspector::cb_shadow(b, c, sizeof c) == sizeof c) {
            const float* z = c + 55 * 4; const float* w = c + 56 * 4; int k = 0; for (int i = 1; i < 3; ++i) if (std::fabs(w[i]) > std::fabs(w[k])) k = i;
            if (std::fabs(w[k]) > 1e-6f) { const float A = z[k] / w[k], B = z[3] - A * w[3]; float res = 0; for (int i = 0; i < 3; ++i) res = std::max(res, std::fabs(z[i] - A * w[i]));
                BVR_LOG("[ac4 tagz] from the tagged draw's PREVIOUS matrix: z = %.6f * w + %.6f (residual %.6f)", A, B, res);
                if (res < 1e-3f * (std::fabs(z[k]) + 1e-3f) && A > 0.5f && A < 1.5f) { tagZA = A; tagZB = B; tagZLearned = true; } } } }
    if (!tagZLearned.load()) { b->Release(); return false; }
    const float* w = m + 12; const float A = tagZA.load(), Bv = tagZB.load();
    const float row[4]{A * w[0], A * w[1], A * w[2], A * w[3] + Bv};
    if (tagZLog.fetch_add(1) < 8) BVR_LOG("[ac4 tagz] tagged ps %08X vs %08X: z row %.5f %.5f %.5f %.5f | rebuilt %.5f %.5f %.5f %.5f | w row %.5f %.5f %.5f %.5f",
        cur_ph(ctx), cur_vh(ctx), m[8], m[9], m[10], m[11], row[0], row[1], row[2], row[3], w[0], w[1], w[2], w[3]);
    D3D11_BUFFER_DESC bd{}; b->GetDesc(&bd);
    ID3D11Buffer*& cp = tagZCopies[bd.ByteWidth];
    if (!cp) { D3D11_BUFFER_DESC nd{}; nd.ByteWidth = bd.ByteWidth; nd.Usage = D3D11_USAGE_DEFAULT; nd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; dev->CreateBuffer(&nd, nullptr, &cp); }
    if (!tagZRow) { D3D11_BUFFER_DESC nd{}; nd.ByteWidth = 16; nd.Usage = D3D11_USAGE_DEFAULT; nd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; dev->CreateBuffer(&nd, nullptr, &tagZRow); }
    const int sv = tagZStencil.load() ? 1 : 0, fv = tagZFunc.load() ? 1 : 0; ID3D11DepthStencilState*& zs = tagZStates[sv][fv];
    if (!zs) { D3D11_DEPTH_STENCIL_DESC q{}; q.DepthEnable = TRUE; q.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; q.DepthFunc = fv ? D3D11_COMPARISON_LESS_EQUAL : D3D11_COMPARISON_ALWAYS;
        q.StencilEnable = sv ? TRUE : FALSE; q.StencilReadMask = 0x40; q.StencilWriteMask = 0;
        q.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_EQUAL}; q.BackFace = q.FrontFace;
        dev->CreateDepthStencilState(&q, &zs); BVR_LOG("[ac4 tagz] depth state stencil %d func %s: %s", sv, fv ? "lequal" : "always", zs ? "ok" : "FAILED"); }
    if (!tagNoColour) { D3D11_BLEND_DESC bl{}; bl.RenderTarget[0].RenderTargetWriteMask = 0; bl.RenderTarget[0].SrcBlend = bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bl.RenderTarget[0].DestBlend = bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO; bl.RenderTarget[0].BlendOp = bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        createBlendO ? createBlendO(dev, &bl, &tagNoColour) : dev->CreateBlendState(&bl, &tagNoColour); }
    if (!cp || !tagZRow || !zs || !tagNoColour || bd.ByteWidth < 45 * 16) { b->Release(); return false; }
    draw();   // the game's own draw, untouched
    ctx->CopyResource(cp, b); ctx->UpdateSubresource(tagZRow, 0, nullptr, row, 16, 16);
    D3D11_BOX box{0, 0, 0, 16, 1, 1}; ctx->CopySubresourceRegion(cp, 0, 43 * 16, 0, 0, tagZRow, 0, &box);
    ID3D11BlendState* ob = nullptr; float bf[4]{}; UINT sm = 0; ctx->OMGetBlendState(&ob, bf, &sm);
    ctx->VSSetConstantBuffers(0, 1, &cp); ctx->OMSetBlendState(tagNoColour, bf, sm); ctx->OMSetDepthStencilState(zs, 64);
    draw();
    ctx->VSSetConstantBuffers(0, 1, &b); ctx->OMSetBlendState(ob, bf, sm); ctx->OMSetDepthStencilState(ds, ref); if (ob) ob->Release();
    b->Release(); ++tagZDraws; return true;
}
// TAGMARK (TAGPOST-10, 2026-11-30). HEADSET: tagged guards drawn with stencil ref 128 instead of 64 (tagdepth 2) = object motion mean
// 33 -> 0.2 px, JJ "no flickering" - but fully white (the shell pass reads bit 0x40). So the TAG MARK (stencil 64) is what breaks the
// motion, read by some later pass. Fix: leave the G-buffer exactly as the game draws it; just BEFORE a chosen pass (default the game's
// motion pass AAAEBD1C) add bits to the tagged pixels' stencil with a full-screen stencil-only draw (no colour, no depth).
// All live: `aa fx tagmark on|off`, `aa fx tagmark ps <hex>` (which pass to precede), `aa fx tagmark set <ref hex> <writemask hex>`
// (default C0 80 = add 0x80 to pixels whose bit 0x40 is set -> 192), `aa fx tagmark sel <readmask hex> <value hex>` (default 40 40).
// Census: `aa fx stencilreaders` logs, for ~1 s, every draw state that TESTS the stencil (ps, vs, n, ref, masks, func) once each.
std::atomic<bool> tagMark{false}; std::atomic<bool> objDepthWant{false}; std::atomic<int> tagMarkMode{0}; std::unordered_map<uintptr_t, ID3D11DepthStencilState*> tagMarkMesh; std::atomic<uint32_t> tagMarkPs{0xAAAEBD1Cu}; std::atomic<unsigned> tagMarkRef{0xC0}, tagMarkWm{0x80}, tagMarkRm{0x40}, tagMarkVal{0x40};
std::atomic<unsigned> tagMarkDraws{}, tagMarkNoDsv{}, tagMarkLog{}; ID3D11DepthStencilView* tagDsv = nullptr; std::unordered_map<uint64_t, ID3D11DepthStencilState*> tagMarkStates;
std::atomic<int> stReaders{0}; std::atomic<unsigned long long> stReadersMs{0}; std::unordered_map<uint64_t, bool> stSeen;
void tag_note_dsv(ID3D11DeviceContext* ctx, UINT ref) {   // remember the depth-stencil view the tagged guards are drawn into
    if (ref != 64) return; ID3D11RenderTargetView* rt = nullptr; ID3D11DepthStencilView* dsv = nullptr; ctx->OMGetRenderTargets(1, &rt, &dsv); if (rt) rt->Release();
    if (dsv && dsv != tagDsv) { if (tagDsv) tagDsv->Release(); tagDsv = dsv; tagDsv->AddRef(); BVR_LOG("[ac4 tagmark] tagged guards' depth-stencil view %p", dsv); }
    if (dsv) dsv->Release();
}
void stencil_census(ID3D11DeviceContext* ctx, unsigned n, ID3D11DepthStencilState* ds, UINT ref) {
    if (!stReaders.load(std::memory_order_relaxed)) return;
    if (GetTickCount64() - stReadersMs.load() > 1200) { stReaders = 0; BVR_LOG("[ac4 stencilreaders] off"); return; }
    D3D11_DEPTH_STENCIL_DESC d{}; ds->GetDesc(&d); if (!d.StencilEnable) return;
    const uint32_t ph = cur_ph(ctx); const uint64_t key = (uint64_t(uintptr_t(ds)) << 32) ^ (uint64_t(ph) << 8) ^ ref; if (stSeen[key]) return; stSeen[key] = true;
    ID3D11RenderTargetView* rt[8]{}; ID3D11DepthStencilView* dsv = nullptr; ctx->OMGetRenderTargets(8, rt, &dsv); int nrt = 0; for (auto* v : rt) if (v) { ++nrt; v->Release(); }
    BVR_LOG("[ac4 stencilreaders] ps %08X vs %08X n %u rts %d dsv %p | ref %02X read %02X write %02X func %d pass %d fail %d | depth %d write %d",
        ph, cur_vh(ctx), n, nrt, dsv, ref, d.StencilReadMask, d.StencilWriteMask, d.FrontFace.StencilFunc, d.FrontFace.StencilPassOp, d.FrontFace.StencilFailOp, d.DepthEnable, d.DepthWriteMask);
    if (dsv) dsv->Release();
}
// TAGPOST-11 (2): `aa fx shellmv 0|1|2` - after each tagged SHELL draw (ref 64, stencil func NOT_EQUAL), redraw it writing ONLY the
// motion target, onto the BODY's pixels (stencil & 0x40 == 0x40), depth test 1 = LESS_EQUAL (no write), 2 = off. Colours untouched.
// TAGPOST-12 modes: 3 = shell DEPTH onto the body (LESS_EQUAL, write), 4 = depth + motion, 5 = colours only (not motion, no depth write;
// turns him white = diagnostic), 6 = depth only with depth func ALWAYS.
std::atomic<int> shellMv{0}; std::atomic<unsigned> shellMvDraws{}; ID3D11DepthStencilState* shellMvDs[7]{}; std::unordered_map<uint64_t, ID3D11BlendState*> shellMvBlend;
bool shellmv_draw(ID3D11DeviceContext* ctx, unsigned n) {
    const int m = shellMv.load(std::memory_order_relaxed); if (!m) return false;
    ID3D11DepthStencilState* ds = nullptr; UINT ref = 0; ctx->OMGetDepthStencilState(&ds, &ref); if (!ds) return false;
    D3D11_DEPTH_STENCIL_DESC d{}; ds->GetDesc(&d);
    if (ref != 64 || !d.StencilEnable || d.FrontFace.StencilFunc != D3D11_COMPARISON_NOT_EQUAL) { ds->Release(); return false; }
    const int slot = gbuf_motion_slot(ctx); if (slot < 0) { ds->Release(); return false; }
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (!dev) { ds->Release(); return false; }
    ID3D11DepthStencilState*& st = shellMvDs[m];
    const bool wMotion = m == 1 || m == 2 || m == 4, wColour = m == 5, wDepth = m == 3 || m == 4 || m == 6;
    if (!st) { D3D11_DEPTH_STENCIL_DESC q{}; q.DepthEnable = m != 2; q.DepthWriteMask = wDepth ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO; q.DepthFunc = m == 6 ? D3D11_COMPARISON_ALWAYS : D3D11_COMPARISON_LESS_EQUAL;
        q.StencilEnable = TRUE; q.StencilReadMask = 0x40; q.StencilWriteMask = 0;
        q.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_EQUAL}; q.BackFace = q.FrontFace;
        dev->CreateDepthStencilState(&q, &st); BVR_LOG("[ac4 shellmv] state %d: %s", m, st ? "ok" : "FAILED"); }
    ID3D11BlendState* ob = nullptr; float bf[4]{}; UINT sm = 0; ctx->OMGetBlendState(&ob, bf, &sm);
    ID3D11BlendState*& nb = shellMvBlend[(uint64_t(uintptr_t(ob)) << 8) | (unsigned(slot) << 4) | unsigned(m)];
    if (!nb) { D3D11_BLEND_DESC b{}; if (ob) ob->GetDesc(&b); else { b.RenderTarget[0].RenderTargetWriteMask = 0xF; b.RenderTarget[0].SrcBlend = b.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
            b.RenderTarget[0].DestBlend = b.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO; b.RenderTarget[0].BlendOp = b.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD; }
        if (!b.IndependentBlendEnable) { for (int i = 1; i < 8; ++i) b.RenderTarget[i] = b.RenderTarget[0]; b.IndependentBlendEnable = TRUE; }
        for (int i = 0; i < 8; ++i) if (i != slot && !wColour) b.RenderTarget[i].RenderTargetWriteMask = 0;
        if (wMotion) { b.RenderTarget[slot].BlendEnable = FALSE; b.RenderTarget[slot].RenderTargetWriteMask = 0xF; } else b.RenderTarget[slot].RenderTargetWriteMask = 0;
        createBlendO ? createBlendO(dev, &b, &nb) : dev->CreateBlendState(&b, &nb); }
    dev->Release();
    if (!st || !nb) { if (ob) ob->Release(); ds->Release(); return false; }
    bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
    { bvr::frame_inspector::ScopedSuppress sup;
      if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);   // the game's own shell draw
      ctx->OMSetBlendState(nb, bf, sm); ctx->OMSetDepthStencilState(st, 64);
      if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);   // its motion only, onto the body's pixels
      ctx->OMSetBlendState(ob, bf, sm); ctx->OMSetDepthStencilState(ds, ref); }
    if (ob) ob->Release(); ds->Release(); if (shellMvDraws.fetch_add(1) < 2) BVR_LOG("[ac4 shellmv] shell ps %08X motion copied onto the body (mode %d)", cur_ph(ctx), m); return true;
}
// TAGPOST-13 (2026-11-30): the guard VS skins with cb5 = g_BoneMatrixArray (this frame) and cb6 = g_BoneMatrixArrayPrevFrame. The tagged
// group is drawn late, out of the usual order -> are its PREVIOUS bones missing/stale? `aa fx bonesprobe` logs 6 tagged (ref 64) and 6
// untagged (ref 128) skinned draws: cb5/cb6 buffers, sizes, max difference between the two. `aa fx tagbones 0|1|2`: tagged draws get
// 1 = this frame's bones as previous (cb6 := cb5), 2 = only when cb6 is missing.
std::atomic<int> tagBones{0}, bonesProbeT{0}, bonesProbeU{0}; std::atomic<unsigned> tagBonesDraws{}, tagBonesMissing{};
void bones_probe(ID3D11DeviceContext* ctx, UINT ref) {
    std::atomic<int>& left = ref == 64 ? bonesProbeT : bonesProbeU; if (left.load() <= 0) return;
    ID3D11Buffer* b[2]{}; ctx->VSGetConstantBuffers(5, 2, b); if (!b[0]) { if (b[1]) b[1]->Release(); return; }   // not a skinned draw
    --left; D3D11_BUFFER_DESC d0{}, d1{}; b[0]->GetDesc(&d0); if (b[1]) b[1]->GetDesc(&d1);
    static float c0[504], c1[504]; const unsigned g0 = bvr::frame_inspector::cb_shadow(b[0], c0, sizeof c0), g1 = b[1] ? bvr::frame_inspector::cb_shadow(b[1], c1, sizeof c1) : 0;
    float mx = -1; const unsigned nf = std::min(g0, g1) / 4; for (unsigned i = 0; i < nf; ++i) mx = std::max(mx, std::fabs(c0[i] - c1[i]));
    BVR_LOG("[ac4 bonesprobe] %s ps %08X vs %08X | cb5 %p %u B (shadow %u) | cb6 %p %u B (shadow %u) | same buffer %d | max |cur-prev| %.5f over %u floats | cur[3] %.3f prev[3] %.3f",
        ref == 64 ? "TAGGED" : "untagged", cur_ph(ctx), cur_vh(ctx), b[0], d0.ByteWidth, g0, b[1], d1.ByteWidth, g1, int(b[0] == b[1]), mx, nf, g0 >= 16 ? c0[3] : 0.f, g1 >= 16 ? c1[3] : 0.f);
    b[0]->Release(); if (b[1]) b[1]->Release();
}
bool tagbones_draw(ID3D11DeviceContext* ctx, unsigned n) {
    const int m = tagBones.load(std::memory_order_relaxed); const bool pr = bonesProbeT.load(std::memory_order_relaxed) > 0 || bonesProbeU.load(std::memory_order_relaxed) > 0;
    if (!m && !pr) return false;
    ID3D11DepthStencilState* ds = nullptr; UINT ref = 0; ctx->OMGetDepthStencilState(&ds, &ref); if (ds) ds->Release();
    if (ref != 64 && ref != 128) return false;
    if (pr && gbuf_motion_slot(ctx) == 3) bones_probe(ctx, ref);
    if (!m || ref != 64) return false;
    ID3D11Buffer* b[2]{}; ctx->VSGetConstantBuffers(5, 2, b); if (!b[0]) { if (b[1]) b[1]->Release(); return false; }
    bool did = false;
    if (m == 1 || !b[1]) { if (!b[1]) ++tagBonesMissing;
        bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
        { bvr::frame_inspector::ScopedSuppress sup; ctx->VSSetConstantBuffers(6, 1, &b[0]);
          if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);
          ctx->VSSetConstantBuffers(6, 1, &b[1]); }
        did = true; if (tagBonesDraws.fetch_add(1) < 2) BVR_LOG("[ac4 tagbones] tagged ps %08X drawn with this frame's bones as previous (mode %d, prev was %p)", cur_ph(ctx), m, b[1]); }
    b[0]->Release(); if (b[1]) b[1]->Release(); return did;
}
// TAGPOST-13b: `aa fx tagkeep <which> <what>` - which: 1 = tagged draws that WRITE the stencil mark, 2 = tagged draws that TEST it;
// what: bit 1 = they do not write the motion target, bit 2 = they do not write depth (0 = off). Colours always as the game.
// Purpose: let the OTHER tagged pass's motion/depth stand on the guard's pixels while his red body stays visible.
std::atomic<int> tagKeepWhich{0}, tagKeepWhat{0}; std::atomic<unsigned> tagKeepDraws{}; std::unordered_map<uint64_t, ID3D11BlendState*> tagKeepBlend; std::unordered_map<void*, ID3D11DepthStencilState*> tagKeepDs;
bool tagkeep_draw(ID3D11DeviceContext* ctx, unsigned n) {
    const int wh = tagKeepWhich.load(std::memory_order_relaxed), wt = tagKeepWhat.load(std::memory_order_relaxed); if (!wh || !wt) return false;
    ID3D11DepthStencilState* ds = nullptr; UINT ref = 0; ctx->OMGetDepthStencilState(&ds, &ref); if (!ds) return false;
    D3D11_DEPTH_STENCIL_DESC d{}; ds->GetDesc(&d); const bool writes = d.StencilEnable && d.FrontFace.StencilPassOp == D3D11_STENCIL_OP_REPLACE, tests = d.StencilEnable && d.FrontFace.StencilFunc != D3D11_COMPARISON_ALWAYS;
    if (ref != 64 || !((wh == 1 && writes) || (wh == 2 && tests))) { ds->Release(); return false; }
    const int slot = gbuf_motion_slot(ctx); if (slot < 0) { ds->Release(); return false; }
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (!dev) { ds->Release(); return false; }
    ID3D11BlendState* ob = nullptr; float bf[4]{}; UINT sm = 0; ctx->OMGetBlendState(&ob, bf, &sm);
    ID3D11BlendState* nb = ob;
    if (wt & 1) { ID3D11BlendState*& b2 = tagKeepBlend[(uint64_t(uintptr_t(ob)) << 4) | unsigned(slot)];
        if (!b2) { D3D11_BLEND_DESC b{}; if (ob) ob->GetDesc(&b); else { b.RenderTarget[0].RenderTargetWriteMask = 0xF; b.RenderTarget[0].SrcBlend = b.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
                b.RenderTarget[0].DestBlend = b.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO; b.RenderTarget[0].BlendOp = b.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD; }
            if (!b.IndependentBlendEnable) { for (int i = 1; i < 8; ++i) b.RenderTarget[i] = b.RenderTarget[0]; b.IndependentBlendEnable = TRUE; }
            b.RenderTarget[slot].RenderTargetWriteMask = 0; createBlendO ? createBlendO(dev, &b, &b2) : dev->CreateBlendState(&b, &b2); }
        nb = b2; }
    ID3D11DepthStencilState* nd = ds;
    if (wt & 2) { ID3D11DepthStencilState*& d2 = tagKeepDs[ds]; if (!d2) { D3D11_DEPTH_STENCIL_DESC q = d; q.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO; dev->CreateDepthStencilState(&q, &d2); } nd = d2; }
    dev->Release();
    bool did = false;
    if (nb && nd) { bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
        { bvr::frame_inspector::ScopedSuppress sup; ctx->OMSetBlendState(nb, bf, sm); ctx->OMSetDepthStencilState(nd, ref);
          if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);
          ctx->OMSetBlendState(ob, bf, sm); ctx->OMSetDepthStencilState(ds, ref); }
        did = true; if (tagKeepDraws.fetch_add(1) < 2) BVR_LOG("[ac4 tagkeep] ps %08X (%s) drawn without %s%s", cur_ph(ctx), writes ? "writes the mark" : "tests the mark", (wt & 1) ? "motion " : "", (wt & 2) ? "depth" : ""); }
    if (ob) ob->Release(); ds->Release(); return did;
}
// TAGPOST-14 (2026-11-30): HEADSET: the mark-TESTING tagged pass drawn without depth write = object motion 16 -> 1 px (but white);
// without motion write = no change -> that pass's DEPTH is off, likely a raster depth bias so it wins over the first pass.
// `aa fx rsprobe`: logs the rasterizer state (depth bias, slope, clamp, clip, cull) + vs/ps of every tagged pass kind, once each.
// `aa fx tagbias 0|1|2` on the mark-testing tagged pass: 1 = drawn with depth bias 0; 2 = drawn as the game, then a depth-only redraw
// with bias 0 (depth func GREATER_EQUAL, same stencil test, no colour) = his depth without the offset, picture as the game.
std::atomic<int> tagBias{0}, rsProbe{0}; std::atomic<unsigned> tagBiasDraws{}; std::unordered_map<void*, ID3D11RasterizerState*> tagBiasRs; std::unordered_map<void*, ID3D11DepthStencilState*> tagBiasDs;
std::unordered_map<uint64_t, bool> rsSeen;
bool tagbias_draw(ID3D11DeviceContext* ctx, unsigned n) {
    const int m = tagBias.load(std::memory_order_relaxed), pr = rsProbe.load(std::memory_order_relaxed); if (!m && !pr) return false;
    ID3D11DepthStencilState* ds = nullptr; UINT ref = 0; ctx->OMGetDepthStencilState(&ds, &ref); if (!ds) return false;
    if (ref != 64) { ds->Release(); return false; }
    D3D11_DEPTH_STENCIL_DESC d{}; ds->GetDesc(&d); const bool tests = d.StencilEnable && d.FrontFace.StencilFunc != D3D11_COMPARISON_ALWAYS;
    ID3D11RasterizerState* rs = nullptr; ctx->RSGetState(&rs); D3D11_RASTERIZER_DESC r{}; if (rs) rs->GetDesc(&r); else { r.FillMode = D3D11_FILL_SOLID; r.CullMode = D3D11_CULL_BACK; r.DepthClipEnable = TRUE; }
    if (pr) { const uint64_t key = (uint64_t(uintptr_t(rs)) << 32) ^ cur_ph(ctx) ^ (tests ? 1 : 0); if (!rsSeen[key]) { rsSeen[key] = true;
        BVR_LOG("[ac4 rsprobe] tagged %s pass ps %08X vs %08X | depth bias %d slope %.4f clamp %.4f clip %d cull %d fill %d | depth func %d write %d",
            tests ? "mark-TESTING" : "mark-writing", cur_ph(ctx), cur_vh(ctx), r.DepthBias, r.SlopeScaledDepthBias, r.DepthBiasClamp, r.DepthClipEnable, r.CullMode, r.FillMode, d.DepthFunc, d.DepthWriteMask); } }
    bool did = false;
    if (m && tests && gbuf_motion_slot(ctx) >= 0) {
        ID3D11Device* dev = nullptr; ctx->GetDevice(&dev);
        ID3D11RasterizerState*& nr = tagBiasRs[rs]; if (dev && !nr) { D3D11_RASTERIZER_DESC q = r; q.DepthBias = 0; q.SlopeScaledDepthBias = 0; q.DepthBiasClamp = 0; dev->CreateRasterizerState(&q, &nr); }
        ID3D11DepthStencilState*& nd = tagBiasDs[ds]; if (dev && m == 2 && !nd) { D3D11_DEPTH_STENCIL_DESC q = d; q.DepthEnable = TRUE; q.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; q.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL; q.StencilWriteMask = 0; dev->CreateDepthStencilState(&q, &nd); }
        if (dev && m == 2 && !tagNoColour) { D3D11_BLEND_DESC bl{}; bl.RenderTarget[0].RenderTargetWriteMask = 0; bl.RenderTarget[0].SrcBlend = bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
            bl.RenderTarget[0].DestBlend = bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO; bl.RenderTarget[0].BlendOp = bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
            createBlendO ? createBlendO(dev, &bl, &tagNoColour) : dev->CreateBlendState(&bl, &tagNoColour); }
        if (dev) dev->Release();
        bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
        auto draw = [&] { if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start); };
        if (m == 1 && nr) { bvr::frame_inspector::ScopedSuppress sup; ctx->RSSetState(nr); draw(); ctx->RSSetState(rs); did = true; }
        else if (m == 2 && nr && nd && tagNoColour) { bvr::frame_inspector::ScopedSuppress sup; draw();
            ID3D11BlendState* ob = nullptr; float bf[4]{}; UINT sm = 0; ctx->OMGetBlendState(&ob, bf, &sm);
            ctx->RSSetState(nr); ctx->OMSetDepthStencilState(nd, ref); ctx->OMSetBlendState(tagNoColour, bf, sm); draw();
            ctx->RSSetState(rs); ctx->OMSetDepthStencilState(ds, ref); ctx->OMSetBlendState(ob, bf, sm); if (ob) ob->Release(); did = true; }
        if (did && tagBiasDraws.fetch_add(1) < 2) BVR_LOG("[ac4 tagbias] mode %d: tagged mark-testing ps %08X (bias %d slope %.4f -> 0)", m, cur_ph(ctx), r.DepthBias, r.SlopeScaledDepthBias);
    }
    if (rs) rs->Release(); ds->Release(); return did;
}
// REDZ (TAGPOST-15, 2026-11-30). JJ: "the red overlay draws in front of everything ... it has priority"; the white outline does not.
// HEADSET TAGPOST-13: the mark-TESTING tagged pass (= the red overlay) without depth write = object motion 16 -> 1 px. So the red overlay
// writes a "nearest" depth wherever it draws, and DLSS + our object motion trust it. Fix without touching the picture:
// (1) before the first red-overlay draw of an eye frame, copy the depth-stencil texture (PRE: the guard's true body / the wall);
// (2) the red overlay also sets stencil bit 0x20 where it draws (its own test is unchanged: read mask 0x40);
// (3) at the motion pass AAAEBD1C: corrected depth = PRE where bit 0x20 is set, else the game's depth (a depth-only full-screen pass
//     into our own R24G8 texture); our object motion reads it (`aa fx redz 1`), and DLSS's depth copy is replaced too (`aa fx redz 2`).
std::atomic<int> redZ{0}; std::atomic<unsigned> redZFrames{}, redZMarked{}, redZFail{}, redZSeen{}, redZNoDsv{}, redZNoRes{}, redZNoPre{}, redZFixSkip{};
struct RedZ { ID3D11Texture2D* pre{}; ID3D11ShaderResourceView* preSrv{}; ID3D11Texture2D* post{}; ID3D11ShaderResourceView* postSrv{}; ID3D11ShaderResourceView* postSt{};
    ID3D11Texture2D* fix{}; ID3D11DepthStencilView* fixDsv{}; ID3D11ShaderResourceView* fixSrv{};
    ID3D11Texture2D* unb{}; ID3D11DepthStencilView* unbDsv{}; ID3D11ShaderResourceView* unbSrv{}; unsigned w{}, h{}; bool preTaken{}; bool fixReady{}; ULONGLONG fixMs{}; } redz[2];
ID3D11VertexShader* redzVs{}; ID3D11PixelShader* redzPs{}; ID3D11PixelShader* redzPs3{}; ID3D11PixelShader* redzPs4{}; ID3D11DepthStencilState* redzUnbDs{}; std::atomic<unsigned> redZUnb{}; ID3D11DepthStencilState* redzWriteAll{}; std::unordered_map<void*, ID3D11DepthStencilState*> redzMarkDs; bool redzTried{};
const char* kRedzHlsl = R"(
Texture2D<float> tPre : register(t0); Texture2D<float> tPost : register(t1); Texture2D<uint2> tSt : register(t2);
void vs(uint id : SV_VertexID, out float4 pos : SV_Position) { float2 uv = float2((id << 1) & 2, id & 2); pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); }
void ps(float4 pos : SV_Position, out float oD : SV_Depth) { int3 p = int3(pos.xy, 0); oD = (tSt.Load(p).y & 0x20) ? tPre.Load(p) : tPost.Load(p); }
void ps3(float4 pos : SV_Position, out float oD : SV_Depth) { int3 p = int3(pos.xy, 0); float u = tPre.Load(p); oD = u < 0.99999 ? u : tPost.Load(p); }
// D24 depth bias -8388608 = -0.5 of the range: the red overlay's depth is (true - 0.5); nothing real is that near (< 0.5 = 2x the near plane)
void ps4(float4 pos : SV_Position, out float oD : SV_Depth) { int3 p = int3(pos.xy, 0); float d = tPost.Load(p); oD = d < 0.5 ? d + 0.5 : d; }
)";
bool redz_shaders(ID3D11Device* dev) {
    if (redzTried) return redzVs && redzPs; redzTried = true;
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll"); if (!dc) return false;
    using Compile_t = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    auto compile = reinterpret_cast<Compile_t>(GetProcAddress(dc, "D3DCompile")); if (!compile) return false;
    ID3DBlob* c = nullptr; ID3DBlob* e = nullptr;
    if (SUCCEEDED(compile(kRedzHlsl, strlen(kRedzHlsl), "ac4_redz", nullptr, nullptr, "vs", "vs_4_0", 0, 0, &c, &e)) && c) { dev->CreateVertexShader(c->GetBufferPointer(), c->GetBufferSize(), nullptr, &redzVs); c->Release(); }
    else BVR_LOG("[ac4 redz] vs compile FAILED: %s", e ? static_cast<const char*>(e->GetBufferPointer()) : "?");
    if (e) { e->Release(); e = nullptr; } c = nullptr;
    for (int k = 0; k < 3; ++k) { c = nullptr; const char* en = k == 0 ? "ps" : k == 1 ? "ps3" : "ps4"; ID3D11PixelShader** dst = k == 0 ? &redzPs : k == 1 ? &redzPs3 : &redzPs4;
        if (SUCCEEDED(compile(kRedzHlsl, strlen(kRedzHlsl), "ac4_redz", nullptr, nullptr, en, "ps_4_0", 0, 0, &c, &e)) && c) { dev->CreatePixelShader(c->GetBufferPointer(), c->GetBufferSize(), nullptr, dst); c->Release(); }
        else { BVR_LOG("[ac4 redz] %s compile FAILED: %s", en, e ? static_cast<const char*>(e->GetBufferPointer()) : "?"); if (e) { e->Release(); e = nullptr; } } }
    if (true) {}
    else BVR_LOG("[ac4 redz] ps compile FAILED: %s", e ? static_cast<const char*>(e->GetBufferPointer()) : "?");
    if (e) e->Release();
    D3D11_DEPTH_STENCIL_DESC q{}; q.DepthEnable = TRUE; q.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; q.DepthFunc = D3D11_COMPARISON_ALWAYS; dev->CreateDepthStencilState(&q, &redzWriteAll);
    BVR_LOG("[ac4 redz] shaders %s", redzVs && redzPs && redzWriteAll ? "ok" : "FAILED"); return redzVs && redzPs && redzWriteAll;
}
bool redz_ensure(ID3D11Device* dev, RedZ& z, ID3D11Texture2D* depth) {
    D3D11_TEXTURE2D_DESC d{}; depth->GetDesc(&d);
    if (z.pre && z.w == d.Width && z.h == d.Height) return true;
    for (auto** x : {(IUnknown**)&z.preSrv, (IUnknown**)&z.pre, (IUnknown**)&z.postSt, (IUnknown**)&z.postSrv, (IUnknown**)&z.post, (IUnknown**)&z.fixSrv, (IUnknown**)&z.fixDsv, (IUnknown**)&z.fix, (IUnknown**)&z.unbSrv, (IUnknown**)&z.unbDsv, (IUnknown**)&z.unb}) if (*x) { (*x)->Release(); *x = nullptr; }
    if (d.Format != DXGI_FORMAT_R24G8_TYPELESS) { if (redZFail.fetch_add(1) < 3) BVR_LOG("[ac4 redz] depth format %u not R24G8 - off", unsigned(d.Format)); return false; }
    D3D11_TEXTURE2D_DESC c = d; c.BindFlags = D3D11_BIND_SHADER_RESOURCE; c.MiscFlags = 0; c.CPUAccessFlags = 0; c.Usage = D3D11_USAGE_DEFAULT; c.MipLevels = 1; c.ArraySize = 1;
    D3D11_TEXTURE2D_DESC f = c; f.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL;
    D3D11_SHADER_RESOURCE_VIEW_DESC vd{}; vd.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS; vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; vd.Texture2D.MipLevels = 1;
    D3D11_SHADER_RESOURCE_VIEW_DESC vs = vd; vs.Format = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    D3D11_DEPTH_STENCIL_VIEW_DESC dv{}; dv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    const bool ok = SUCCEEDED(dev->CreateTexture2D(&c, nullptr, &z.pre)) && SUCCEEDED(dev->CreateShaderResourceView(z.pre, &vd, &z.preSrv)) &&
        SUCCEEDED(dev->CreateTexture2D(&c, nullptr, &z.post)) && SUCCEEDED(dev->CreateShaderResourceView(z.post, &vd, &z.postSrv)) && SUCCEEDED(dev->CreateShaderResourceView(z.post, &vs, &z.postSt)) &&
        SUCCEEDED(dev->CreateTexture2D(&f, nullptr, &z.fix)) && SUCCEEDED(dev->CreateDepthStencilView(z.fix, &dv, &z.fixDsv)) && SUCCEEDED(dev->CreateShaderResourceView(z.fix, &vd, &z.fixSrv)) &&
        SUCCEEDED(dev->CreateTexture2D(&f, nullptr, &z.unb)) && SUCCEEDED(dev->CreateDepthStencilView(z.unb, &dv, &z.unbDsv)) && SUCCEEDED(dev->CreateShaderResourceView(z.unb, &vd, &z.unbSrv));
    z.w = d.Width; z.h = d.Height; BVR_LOG("[ac4 redz] textures %ux%u %s", d.Width, d.Height, ok ? "ok" : "FAILED"); return ok;
}
ID3D11Texture2D* dsv_tex(ID3D11DepthStencilView* v) { if (!v) return nullptr; ID3D11Resource* r = nullptr; v->GetResource(&r); ID3D11Texture2D* t = nullptr; if (r) { r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t); r->Release(); } return t; }
bool redz_draw(ID3D11DeviceContext* ctx, unsigned n) {   // the red overlay (tagged mark-testing pass): PRE copy once per eye frame + bit 0x20
    if (!redZ.load(std::memory_order_relaxed)) return false;
    ID3D11DepthStencilState* ds = nullptr; UINT ref = 0; ctx->OMGetDepthStencilState(&ds, &ref); if (!ds) return false;
    D3D11_DEPTH_STENCIL_DESC d{}; ds->GetDesc(&d);
    if (ref != 64 || !d.StencilEnable || d.FrontFace.StencilFunc == D3D11_COMPARISON_ALWAYS || gbuf_motion_slot(ctx) < 0) { ds->Release(); return false; }
    ++redZSeen; const int eye = ::bvr::aa::native::render_eye() > 0 ? 1 : 0; RedZ& z = redz[eye];
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev);
    ID3D11RenderTargetView* rt = nullptr; ID3D11DepthStencilView* dsv = nullptr; ctx->OMGetRenderTargets(1, &rt, &dsv); if (rt) rt->Release();
    ID3D11Texture2D* dt = dsv_tex(dsv); if (!dt) ++redZNoDsv;
    bool did = false;
    if (dt && dev && !(redz_shaders(dev) && redz_ensure(dev, z, dt))) ++redZNoRes;
    if (dev && dt && redz_shaders(dev) && redz_ensure(dev, z, dt)) {
        if (!z.preTaken) { ctx->CopyResource(z.pre, dt); if (redZ.load() == 3) ctx->ClearDepthStencilView(z.unbDsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.f, 0); z.preTaken = true; }
        ID3D11DepthStencilState*& md = redzMarkDs[ds];
        if (!md) { D3D11_DEPTH_STENCIL_DESC q = d; q.StencilWriteMask = 0x20; q.FrontFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE; q.BackFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE; dev->CreateDepthStencilState(&q, &md); }
        if (md) { bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
            { bvr::frame_inspector::ScopedSuppress sup; ctx->OMSetDepthStencilState(md, ref | 0x20);   // test unchanged (read mask 0x40), writes only our bit
              if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);
              ctx->OMSetDepthStencilState(ds, ref);
              if (redZ.load() == 3) {   // REDZ 3: the same draw WITHOUT the raster depth offset into our own depth buffer (no colour, game unaffected)
                  ID3D11RasterizerState* rs = nullptr; ctx->RSGetState(&rs); D3D11_RASTERIZER_DESC rd{}; if (rs) rs->GetDesc(&rd); else { rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_BACK; rd.DepthClipEnable = TRUE; }
                  ID3D11RasterizerState*& nr = tagBiasRs[rs]; if (!nr) { D3D11_RASTERIZER_DESC q = rd; q.DepthBias = 0; q.SlopeScaledDepthBias = 0; q.DepthBiasClamp = 0; dev->CreateRasterizerState(&q, &nr); }
                  if (!redzUnbDs) { D3D11_DEPTH_STENCIL_DESC q{}; q.DepthEnable = TRUE; q.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; q.DepthFunc = D3D11_COMPARISON_LESS_EQUAL; dev->CreateDepthStencilState(&q, &redzUnbDs); }
                  ID3D11RenderTargetView* ort[8]{}; ID3D11DepthStencilView* odsv = nullptr; ctx->OMGetRenderTargets(8, ort, &odsv);
                  ID3D11RenderTargetView* none[8]{};
                  if (nr && redzUnbDs) { ctx->OMSetRenderTargets(8, none, z.unbDsv); ctx->RSSetState(nr); ctx->OMSetDepthStencilState(redzUnbDs, 0);
                      if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);
                      ctx->RSSetState(rs); ctx->OMSetDepthStencilState(ds, ref); ctx->OMSetRenderTargets(8, ort, odsv); ++redZUnb; }
                  for (auto* v : ort) if (v) v->Release(); if (odsv) odsv->Release(); if (rs) rs->Release(); } }
            did = true; if (redZMarked.fetch_add(1) < 2) BVR_LOG("[ac4 redz] red overlay ps %08X marked (eye %d, depth saved before it)", cur_ph(ctx), eye); }
    }
    if (dt) dt->Release(); if (dsv) dsv->Release(); if (dev) dev->Release(); ds->Release(); return did;
}
void redz_fix(ID3D11DeviceContext* ctx, ID3D11Device* dev, int eye) {   // at AAAEBD1C (before the game's pass): build the corrected depth
    RedZ& z = redz[eye]; z.fixReady = false;
    if (!redZ.load()) { z.preTaken = false; return; }
    const bool m4 = redZ.load() == 4;
    if ((!m4 && !z.preTaken) || !tagDsv || !redz_shaders(dev)) { if (!z.preTaken && !m4) ++redZNoPre; else ++redZFixSkip; z.preTaken = false; return; }
    z.preTaken = false;
    ID3D11Texture2D* dt = dsv_tex(tagDsv); if (!dt) return;
    if (!redz_ensure(dev, z, dt)) { dt->Release(); return; }
    ctx->CopyResource(z.post, dt); dt->Release();
    // save state
    ID3D11RenderTargetView* ort[8]{}; ID3D11DepthStencilView* odsv = nullptr; ctx->OMGetRenderTargets(8, ort, &odsv);
    ID3D11DepthStencilState* ods = nullptr; UINT oref = 0; ctx->OMGetDepthStencilState(&ods, &oref);
    ID3D11BlendState* ob = nullptr; float bf[4]{}; UINT sm = 0; ctx->OMGetBlendState(&ob, bf, &sm);
    ID3D11RasterizerState* ors = nullptr; ctx->RSGetState(&ors); D3D11_VIEWPORT ovp[8]{}; UINT nvp = 8; ctx->RSGetViewports(&nvp, ovp);
    ID3D11VertexShader* ovs = nullptr; ctx->VSGetShader(&ovs, nullptr, nullptr); ID3D11PixelShader* ops = nullptr; ctx->PSGetShader(&ops, nullptr, nullptr);
    ID3D11InputLayout* oil = nullptr; ctx->IAGetInputLayout(&oil); D3D11_PRIMITIVE_TOPOLOGY otp{}; ctx->IAGetPrimitiveTopology(&otp);
    ID3D11ShaderResourceView* osrv[3]{}; ctx->PSGetShaderResources(0, 3, osrv);
    ID3D11GeometryShader* ogs = nullptr; ctx->GSGetShader(&ogs, nullptr, nullptr); ID3D11HullShader* ohs = nullptr; ctx->HSGetShader(&ohs, nullptr, nullptr); ID3D11DomainShader* odsh = nullptr; ctx->DSGetShader(&odsh, nullptr, nullptr);
    // draw
    ID3D11RenderTargetView* none[8]{}; ctx->OMSetRenderTargets(8, none, z.fixDsv);
    ctx->OMSetDepthStencilState(redzWriteAll, 0); ctx->OMSetBlendState(tagNoColour, bf, 0xFFFFFFFF); ctx->RSSetState(nullptr);
    D3D11_VIEWPORT vp{0, 0, float(z.w), float(z.h), 0, 1}; ctx->RSSetViewports(1, &vp);
    ctx->VSSetShader(redzVs, nullptr, 0); ctx->PSSetShader(redZ.load() == 4 ? redzPs4 : redZ.load() == 3 ? redzPs3 : redzPs, nullptr, 0); ctx->GSSetShader(nullptr, nullptr, 0); ctx->HSSetShader(nullptr, nullptr, 0); ctx->DSSetShader(nullptr, nullptr, 0);
    ctx->IASetInputLayout(nullptr); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11ShaderResourceView* sv[3]{redZ.load() == 3 ? z.unbSrv : z.preSrv, z.postSrv, z.postSt}; ctx->PSSetShaderResources(0, 3, sv);
    ctx->Draw(3, 0);
    // restore
    ID3D11ShaderResourceView* nul[3]{}; ctx->PSSetShaderResources(0, 3, nul);
    ctx->OMSetRenderTargets(8, ort, odsv); ctx->OMSetDepthStencilState(ods, oref); ctx->OMSetBlendState(ob, bf, sm); ctx->RSSetState(ors); ctx->RSSetViewports(nvp, ovp);
    ctx->VSSetShader(ovs, nullptr, 0); ctx->PSSetShader(ops, nullptr, 0); ctx->GSSetShader(ogs, nullptr, 0); ctx->HSSetShader(ohs, nullptr, 0); ctx->DSSetShader(odsh, nullptr, 0);
    ctx->IASetInputLayout(oil); ctx->IASetPrimitiveTopology(otp); ctx->PSSetShaderResources(0, 3, osrv);
    for (auto* v : ort) if (v) v->Release(); if (odsv) odsv->Release(); if (ods) ods->Release(); if (ob) ob->Release(); if (ors) ors->Release();
    if (ovs) ovs->Release(); if (ops) ops->Release(); if (oil) oil->Release(); for (auto* v : osrv) if (v) v->Release(); if (ogs) ogs->Release(); if (ohs) ohs->Release(); if (odsh) odsh->Release();
    z.fixReady = true; z.fixMs = GetTickCount64(); if (redZFrames.fetch_add(1) == 0) BVR_LOG("[ac4 redz] first corrected depth (eye %d)", eye);
}
bool tagmark_draw(ID3D11DeviceContext* ctx, unsigned n) {
    const bool on = tagMark.load(std::memory_order_relaxed), cen = stReaders.load(std::memory_order_relaxed) != 0, need = objDepthWant.load(std::memory_order_relaxed) || redZ.load(std::memory_order_relaxed) != 0;
    if (!on && !cen && !need) return false;
    ID3D11DepthStencilState* ds = nullptr; UINT ref = 0; ctx->OMGetDepthStencilState(&ds, &ref);
    if (ds) { if (cen) stencil_census(ctx, n, ds, ref); if (on || need) tag_note_dsv(ctx, ref); }
    if (!on) { if (ds) ds->Release(); return false; }
    if (on && tagMarkMode.load() == 0 && ds && ref == 64) {   // MESH mode (default): right after each tagged draw that writes the stencil, add bit 0x80
        D3D11_DEPTH_STENCIL_DESC d{}; ds->GetDesc(&d);
        if (d.StencilEnable && d.FrontFace.StencilPassOp == D3D11_STENCIL_OP_REPLACE && d.DepthEnable) {
            ID3D11Device* dev = nullptr; ctx->GetDevice(&dev);
            ID3D11DepthStencilState*& st = tagMarkMesh[uintptr_t(d.DepthFunc)];
            if (dev && !st) { D3D11_DEPTH_STENCIL_DESC q{}; q.DepthEnable = TRUE; q.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO; q.DepthFunc = d.DepthFunc;
                q.StencilEnable = TRUE; q.StencilReadMask = 0xFF; q.StencilWriteMask = UINT8(tagMarkWm.load());
                q.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_REPLACE, D3D11_COMPARISON_ALWAYS}; q.BackFace = q.FrontFace;
                dev->CreateDepthStencilState(&q, &st); BVR_LOG("[ac4 tagmark] mesh state (depth func %d, write mask %02X): %s", d.DepthFunc, tagMarkWm.load(), st ? "ok" : "FAILED"); }
            if (dev && !tagNoColour) { D3D11_BLEND_DESC bl{}; bl.RenderTarget[0].RenderTargetWriteMask = 0; bl.RenderTarget[0].SrcBlend = bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
                bl.RenderTarget[0].DestBlend = bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO; bl.RenderTarget[0].BlendOp = bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
                createBlendO ? createBlendO(dev, &bl, &tagNoColour) : dev->CreateBlendState(&bl, &tagNoColour); }
            if (dev) dev->Release();
            if (st && tagNoColour) {
                bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
                ID3D11BlendState* ob = nullptr; float bf[4]{}; UINT sm = 0; ctx->OMGetBlendState(&ob, bf, &sm);
                { bvr::frame_inspector::ScopedSuppress sup;
                  if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);   // the game's own draw
                  ctx->OMSetBlendState(tagNoColour, bf, sm); ctx->OMSetDepthStencilState(st, UINT(tagMarkRef.load()));
                  if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);   // stencil-only: add the mark bits on the same pixels
                  ctx->OMSetBlendState(ob, bf, sm); ctx->OMSetDepthStencilState(ds, ref); }
                if (ob) ob->Release(); ds->Release(); if (tagMarkDraws.fetch_add(1) < 2) BVR_LOG("[ac4 tagmark] mesh: tagged draw ps %08X marked", cur_ph(ctx)); return true; } } }
    if (ds) ds->Release();
    if (!on || tagMarkMode.load() != 1 || cur_ph(ctx) != tagMarkPs.load(std::memory_order_relaxed)) return false;
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (!dev) return false;
    ID3D11RenderTargetView* rt[8]{}; ID3D11DepthStencilView* dsv = nullptr; ctx->OMGetRenderTargets(8, rt, &dsv);
    ID3D11DepthStencilView* use = dsv ? dsv : tagDsv;
    if (tagMarkLog.fetch_add(1) < 3) BVR_LOG("[ac4 tagmark] pass %08X n %u: depth-stencil bound %p (using %p)", cur_ph(ctx), n, dsv, use);
    bool did = false;
    if (!use) ++tagMarkNoDsv;
    else {
        const unsigned rf = tagMarkRef.load(), wm = tagMarkWm.load(), rm = tagMarkRm.load(), vl = tagMarkVal.load();
        const uint64_t key = (uint64_t(wm) << 16) | (uint64_t(rm) << 8) | vl; ID3D11DepthStencilState*& st = tagMarkStates[key];
        if (!st) { D3D11_DEPTH_STENCIL_DESC q{}; q.DepthEnable = FALSE; q.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO; q.DepthFunc = D3D11_COMPARISON_ALWAYS;
            q.StencilEnable = TRUE; q.StencilReadMask = UINT8(rm); q.StencilWriteMask = UINT8(wm);
            q.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_REPLACE, D3D11_COMPARISON_EQUAL}; q.BackFace = q.FrontFace;
            dev->CreateDepthStencilState(&q, &st); BVR_LOG("[ac4 tagmark] stencil-only state (pixels with stencil & %02X == %02X get ref %02X under write mask %02X): %s", rm, vl, rf, wm, st ? "ok" : "FAILED"); }
        if (!tagNoColour) { D3D11_BLEND_DESC bl{}; bl.RenderTarget[0].RenderTargetWriteMask = 0; bl.RenderTarget[0].SrcBlend = bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
            bl.RenderTarget[0].DestBlend = bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO; bl.RenderTarget[0].BlendOp = bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
            createBlendO ? createBlendO(dev, &bl, &tagNoColour) : dev->CreateBlendState(&bl, &tagNoColour); }
        if (st && tagNoColour) {
            // the stencil test compares (ref & readmask) with (stencil & readmask): the value we select on must be given as ref for the TEST,
            // but REPLACE writes ref too -> use ref = (vl & rm) | (rf & ~rm) so the test selects vl and the write (masked by wm) puts rf's bits
            const UINT r = UINT((vl & rm) | (rf & ~rm & 0xFF));
            bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
            ID3D11BlendState* ob = nullptr; float bf[4]{}; UINT sm = 0; ctx->OMGetBlendState(&ob, bf, &sm);
            ID3D11DepthStencilState* ods = nullptr; UINT oref = 0; ctx->OMGetDepthStencilState(&ods, &oref);
            { bvr::frame_inspector::ScopedSuppress sup;
              ID3D11ShaderResourceView* srv[16]{}; ctx->PSGetShaderResources(0, 16, srv);
              if (!dsv) ctx->OMSetRenderTargets(8, rt, use);
              ctx->OMSetBlendState(tagNoColour, bf, sm); ctx->OMSetDepthStencilState(st, r);
              if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);
              ctx->OMSetBlendState(ob, bf, sm); ctx->OMSetDepthStencilState(ods, oref);
              if (!dsv) ctx->OMSetRenderTargets(8, rt, nullptr);
              ctx->PSSetShaderResources(0, 16, srv); for (auto* v : srv) if (v) v->Release(); }
            if (ob) ob->Release(); if (ods) ods->Release();
            did = true; ++tagMarkDraws; }
    }
    for (auto* v : rt) if (v) v->Release(); if (dsv) dsv->Release(); dev->Release();
    return false;   // the game's pass is drawn normally right after (by the chain)
}
bool tagdepth_draw(ID3D11DeviceContext* ctx, unsigned n) {
    if (dssInfo.load(std::memory_order_relaxed) && GetTickCount64() - dssInfoMs > 2000) { dssInfo = 0; BVR_LOG("[ac4 dssinfo] off"); }
    const int mode = tagDepth.load(std::memory_order_relaxed), info = dssInfo.load(std::memory_order_relaxed);
    if (!mode && !info && dssNormalSeen) return false;
    ID3D11DepthStencilState* ds = nullptr; UINT ref = 0; ctx->OMGetDepthStencilState(&ds, &ref); if (!ds) return false; ds->Release();   // still bound
    if (!info && !mode && ref != 128) return false;
    if (!info && mode && ref != 64 && !(mode == 8 && ref == 128) && dssNormalSeen) return false;
    if (ref != 64 && ref != 128 && !info) return false;
    if (gbuf_motion_slot(ctx) != 3) return false;   // a G-buffer draw (motion target at slot 3)
    if (ref == 128 && !dssNormalSeen) { D3D11_DEPTH_STENCIL_DESC d{}; ds->GetDesc(&d);
        if (d.DepthEnable && d.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL) { dssNormal = ds; ds->AddRef(); dssNormalRef = ref; dssNormalDesc = d; dssNormalSeen = true;
            BVR_LOG("[ac4 tagdepth] untagged characters' state learned: dss %p ref %u depth func %d", ds, ref, d.DepthFunc); } }
    if (ref == 128 && tagDepth.load(std::memory_order_relaxed) == 8) tagz_learn(ctx);
    if (info) { const uint64_t key = (uint64_t(uintptr_t(ds)) << 8) | (ref & 0xFF); if (!dssLogged[key]) { dssLogged[key] = true; log_dss(ds, ref, cur_ph(ctx)); } }
    if (!mode || ref != 64) return false;
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (!dev) return false;
    bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
    auto draw = [&] { if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start); };
    bool done = false;
    { bvr::frame_inspector::ScopedSuppress sup;
      if (mode == 1) {
        ID3D11RenderTargetView* rt[8]{}; ID3D11DepthStencilView* dsv = nullptr; ctx->OMGetRenderTargets(8, rt, &dsv);
        if (!dsv) ++tagDepthNoDsv;
        else {
            ID3D11DepthStencilState*& st = tagDepthStates[ds];
            if (!st) { D3D11_DEPTH_STENCIL_DESC d{}; ds->GetDesc(&d);
                const auto f = d.DepthFunc; const bool cmp = f == D3D11_COMPARISON_LESS || f == D3D11_COMPARISON_LESS_EQUAL || f == D3D11_COMPARISON_GREATER || f == D3D11_COMPARISON_GREATER_EQUAL;
                d.DepthEnable = TRUE; d.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; d.DepthFunc = cmp ? f : (dssNormalSeen ? dssNormalDesc.DepthFunc : D3D11_COMPARISON_LESS_EQUAL); d.StencilEnable = FALSE;
                dev->CreateDepthStencilState(&d, &st);
                BVR_LOG("[ac4 tagdepth] depth-only twin for dss %p: func %d -> %d (%s)", ds, f, d.DepthFunc, st ? "ok" : "FAILED"); }
            if (!tagNoColour) { D3D11_BLEND_DESC b{}; b.IndependentBlendEnable = FALSE; b.RenderTarget[0].RenderTargetWriteMask = 0; b.RenderTarget[0].SrcBlend = b.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
                b.RenderTarget[0].DestBlend = b.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO; b.RenderTarget[0].BlendOp = b.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
                createBlendO ? createBlendO(dev, &b, &tagNoColour) : dev->CreateBlendState(&b, &tagNoColour); }
            if (st && tagNoColour) {
                draw();   // the game's own draw first (colour, motion, stencil 64 as it wants)
                ID3D11BlendState* ob = nullptr; float bf[4]{}; UINT sm = 0; ctx->OMGetBlendState(&ob, bf, &sm);
                ctx->OMSetBlendState(tagNoColour, bf, sm); ctx->OMSetDepthStencilState(st, ref); draw();
                ctx->OMSetBlendState(ob, bf, sm); ctx->OMSetDepthStencilState(ds, ref); if (ob) ob->Release();
                done = true; }
        }
        for (auto* r : rt) if (r) r->Release(); if (dsv) dsv->Release();
      } else if (mode == 2) { ctx->OMSetDepthStencilState(ds, 128); draw(); ctx->OMSetDepthStencilState(ds, ref); done = true; }
      else if (mode == 4 || mode == 5) {   // TAGPOST-7: the tagged draws drawn WITHOUT writing depth (4 = only the stencil-tested shell, 5 = all)
        D3D11_DEPTH_STENCIL_DESC d{}; ds->GetDesc(&d);
        if (mode == 5 || d.FrontFace.StencilFunc != D3D11_COMPARISON_ALWAYS) {
            ID3D11DepthStencilState*& st = tagNoDepthStates[ds];
            if (!st) { D3D11_DEPTH_STENCIL_DESC q = d; q.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO; dev->CreateDepthStencilState(&q, &st);
                BVR_LOG("[ac4 tagdepth] no-depth-write twin for dss %p (stencil func %d): %s", ds, d.FrontFace.StencilFunc, st ? "ok" : "FAILED"); }
            if (st) { ctx->OMSetDepthStencilState(st, ref); draw(); ctx->OMSetDepthStencilState(ds, ref); done = true; } } }
      else if (mode == 6) {   // TAGPOST-8: the game draws the tagged body as it wants (pinned near, outline, through walls); then we redraw it
        // DEPTH ONLY with the full viewport depth range, depth func ALWAYS, only on pixels the body marked (stencil bit 0x40 == 64), no colour
        D3D11_DEPTH_STENCIL_DESC d{}; ds->GetDesc(&d);
        D3D11_VIEWPORT vp[2]{}; UINT nvp = 2; ctx->RSGetViewports(&nvp, vp);
        if (tagVpLog.fetch_add(1) < 6) BVR_LOG("[ac4 tagdepth] tagged draw ps %08X stencil func %d: viewport depth range %.4f..%.4f (%u viewports)", cur_ph(ctx), d.FrontFace.StencilFunc, nvp ? vp[0].MinDepth : -1.f, nvp ? vp[0].MaxDepth : -1.f, nvp);
        if (d.FrontFace.StencilFunc == D3D11_COMPARISON_ALWAYS && nvp) {
            if (!tagTrueDepth) { D3D11_DEPTH_STENCIL_DESC q{}; q.DepthEnable = TRUE; q.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; q.DepthFunc = D3D11_COMPARISON_ALWAYS;
                q.StencilEnable = TRUE; q.StencilReadMask = 0x40; q.StencilWriteMask = 0;
                q.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_EQUAL}; q.BackFace = q.FrontFace;
                dev->CreateDepthStencilState(&q, &tagTrueDepth); BVR_LOG("[ac4 tagdepth] true-depth state %s", tagTrueDepth ? "ok" : "FAILED"); }
            if (!tagNoColour) { D3D11_BLEND_DESC b{}; b.RenderTarget[0].RenderTargetWriteMask = 0; b.RenderTarget[0].SrcBlend = b.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
                b.RenderTarget[0].DestBlend = b.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO; b.RenderTarget[0].BlendOp = b.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
                createBlendO ? createBlendO(dev, &b, &tagNoColour) : dev->CreateBlendState(&b, &tagNoColour); }
            if (tagTrueDepth && tagNoColour) {
                draw();
                ID3D11BlendState* ob = nullptr; float bf[4]{}; UINT sm = 0; ctx->OMGetBlendState(&ob, bf, &sm);
                D3D11_VIEWPORT full[2]; for (UINT i = 0; i < nvp; ++i) { full[i] = vp[i]; full[i].MinDepth = 0.f; full[i].MaxDepth = 1.f; }
                ctx->RSSetViewports(nvp, full); ctx->OMSetBlendState(tagNoColour, bf, sm); ctx->OMSetDepthStencilState(tagTrueDepth, 64); draw();
                ctx->RSSetViewports(nvp, vp); ctx->OMSetBlendState(ob, bf, sm); ctx->OMSetDepthStencilState(ds, ref); if (ob) ob->Release();
                done = true; } } }
      else if (mode == 8) done = tagz_draw(ctx, dev, ds, ref, draw);
      else if (mode == 7) done = true;   // diagnostic: tagged draws skipped entirely
      else if (mode == 3 && dssNormalSeen) { ctx->OMSetDepthStencilState(dssNormal, dssNormalRef); draw(); ctx->OMSetDepthStencilState(ds, ref); done = true; } }
    dev->Release();
    if (done && tagDepthDraws.fetch_add(1) < 3) BVR_LOG("[ac4 tagdepth] mode %d: tagged draw ps %08X n %u handled", mode, cur_ph(ctx), n);
    return done;
}
// MVKEEP (TAGPOST-4 fix candidate): `aa fx mvkeep <ps hex>|off` - draws with that pixel shader keep their colour outputs but may not
// write the motion target (its blend write mask set to 0 in a copy of the bound blend state). Up to 4 shaders, test switch (not saved).
std::atomic<uint32_t> mvKeep[4]{}; std::atomic<uintptr_t> mvKeepDss[4]{}; std::atomic<int> mvKeepN{0}; std::atomic<unsigned> mvKeepDraws{};
std::unordered_map<uint64_t, ID3D11BlendState*> mvKeepStates;
bool mvkeep_draw(ID3D11DeviceContext* ctx, unsigned n) {
    const int k = mvKeepN.load(std::memory_order_relaxed); if (!k) return false;
    const uint32_t ph = cur_ph(ctx); uintptr_t dssNow = 0; { ID3D11DepthStencilState* ds = nullptr; UINT r = 0; ctx->OMGetDepthStencilState(&ds, &r); dssNow = uintptr_t(ds); if (ds) ds->Release(); }
    bool hit = false; for (int i = 0; i < k; ++i) hit |= mvKeep[i].load() == ph && (!mvKeepDss[i].load() || mvKeepDss[i].load() == dssNow); if (!hit) return false;   // optional: only with that depth-stencil state
    const int re = ::bvr::aa::native::render_eye(); ID3D11Texture2D* mt = motionTexE[re > 0 ? 1 : 0]; if (!mt) return false;
    int slot = -1; { ID3D11RenderTargetView* rt[8]{}; ctx->OMGetRenderTargets(8, rt, nullptr); for (int i = 0; i < 8; ++i) if (rt[i]) { ID3D11Resource* r = nullptr; rt[i]->GetResource(&r); if (r == mt) slot = i; if (r) r->Release(); rt[i]->Release(); } }
    if (slot < 0) return false;
    ID3D11BlendState* ob = nullptr; float bf[4]{}; UINT sm = 0; ctx->OMGetBlendState(&ob, bf, &sm);
    const uint64_t key = (uint64_t(uintptr_t(ob)) << 4) | unsigned(slot); ID3D11BlendState*& nb = mvKeepStates[key];
    if (!nb) { D3D11_BLEND_DESC d{}; if (ob) ob->GetDesc(&d); else { d.RenderTarget[0].RenderTargetWriteMask = 0xF; d.RenderTarget[0].SrcBlend = d.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
            d.RenderTarget[0].DestBlend = d.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO; d.RenderTarget[0].BlendOp = d.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD; }
        if (!d.IndependentBlendEnable) { for (int i = 1; i < 8; ++i) d.RenderTarget[i] = d.RenderTarget[0]; d.IndependentBlendEnable = TRUE; }
        d.RenderTarget[slot].RenderTargetWriteMask = 0;
        ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (dev) { createBlendO ? createBlendO(dev, &d, &nb) : dev->CreateBlendState(&d, &nb); dev->Release(); } }
    if (!nb) { if (ob) ob->Release(); return false; }
    bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
    { bvr::frame_inspector::ScopedSuppress sup; ctx->OMSetBlendState(nb, bf, sm);
      if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);
      ctx->OMSetBlendState(ob, bf, sm); }
    if (ob) ob->Release(); if (mvKeepDraws.fetch_add(1) < 3) BVR_LOG("[ac4 mvkeep] ps %08X drawn without writing the motion target (slot %d)", ph, slot); return true;
}
// TAGPOST-11 (1): the depth my object-motion step reads is the game's own t1 at its motion pass AAAEBD1C. Is it made BEFORE the late
// tagged group is drawn (= misses the guard)? `aa fx t1probe`: logs t1's texture vs the guards' depth-stencil texture, when t1 was last
// written (draw index + ps) vs the tagged draws (draw indexes), and both values at the probe pixel.
// Fixes (live): `aa fx objdepth 0|1|2` - 1 = before the pass, copy the real depth-stencil texture INTO t1 (game + ours), if compatible;
// 2 = our step only reads the real depth through its own view.
std::atomic<int> objDepth{0}, t1Probe{0}; std::atomic<unsigned> objDepthCopies{}, objDepthViews{}, objDepthFail{};
ID3D11Resource* t1Res = nullptr; int frameDraw = 0, t1LastWrite = -1, tagFirst = -1, tagLast = -1; uint32_t t1LastPs = 0;
ID3D11Texture2D* t1Stage[2]{}; int t1StageState = 0; ID3D11ShaderResourceView* realDepthSrv = nullptr; ID3D11Resource* realDepthFor = nullptr;
void t1_track(ID3D11DeviceContext* ctx) {   // every draw: frame draw counter, last write of t1, tagged draw range
    ++frameDraw; if (!t1Res || !t1Probe.load(std::memory_order_relaxed)) return;
    ID3D11RenderTargetView* rt[8]{}; ID3D11DepthStencilView* dsv = nullptr; ctx->OMGetRenderTargets(8, rt, &dsv);
    for (auto* v : rt) if (v) { ID3D11Resource* r = nullptr; v->GetResource(&r); if (r == t1Res) { t1LastWrite = frameDraw; t1LastPs = cur_ph(ctx); } if (r) r->Release(); v->Release(); }
    if (dsv) { ID3D11Resource* r = nullptr; dsv->GetResource(&r); if (r == t1Res) { t1LastWrite = frameDraw; t1LastPs = cur_ph(ctx); } if (r) r->Release(); dsv->Release(); }
    ID3D11DepthStencilState* ds = nullptr; UINT ref = 0; ctx->OMGetDepthStencilState(&ds, &ref); if (ds) ds->Release();
    if (ref == 64) { if (tagFirst < 0) tagFirst = frameDraw; tagLast = frameDraw; }
}
DXGI_FORMAT depth_srv_format(DXGI_FORMAT f) {
    switch (f) { case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM; default: return DXGI_FORMAT_UNKNOWN; }
}
void objdepth_pre(ID3D11DeviceContext* ctx, ID3D11Device* dev) {   // at AAAEBD1C, before the game's pass
    ID3D11ShaderResourceView* sv = nullptr; ctx->PSGetShaderResources(1, 1, &sv); if (!sv) { frameDraw = 0; tagFirst = tagLast = -1; return; }
    ID3D11Resource* r = nullptr; sv->GetResource(&r); sv->Release();
    if (r != t1Res) { if (t1Res) t1Res->Release(); t1Res = r; t1Res->AddRef(); }
    ID3D11Resource* dr = nullptr; if (tagDsv) tagDsv->GetResource(&dr);
    if (!dr) { ID3D11RenderTargetView* x = nullptr; ID3D11DepthStencilView* d2 = nullptr; ctx->OMGetRenderTargets(1, &x, &d2); if (x) x->Release(); if (d2) { d2->GetResource(&dr); d2->Release(); } }
    D3D11_TEXTURE2D_DESC td{}, dd{}; static_cast<ID3D11Texture2D*>(r)->GetDesc(&td); if (dr) static_cast<ID3D11Texture2D*>(dr)->GetDesc(&dd);
    if (t1Probe.load() == 1) {
        BVR_LOG("[ac4 t1probe] t1 %p %ux%u fmt %u bind %X | guards' depth-stencil texture %p %ux%u fmt %u | SAME %d | t1 last written at draw %d (ps %08X), tagged draws %d..%d, this pass at draw %d",
            r, td.Width, td.Height, unsigned(td.Format), td.BindFlags, dr, dd.Width, dd.Height, unsigned(dd.Format), int(r == dr), t1LastWrite, t1LastPs, tagFirst, tagLast, frameDraw);
        for (int k = 0; k < 2; ++k) { ID3D11Resource* src = k ? dr : r; if (!src) continue; D3D11_TEXTURE2D_DESC sd{}; static_cast<ID3D11Texture2D*>(src)->GetDesc(&sd);
            sd.BindFlags = 0; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0; rel(t1Stage[k]);
            if (SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &t1Stage[k]))) ctx->CopyResource(t1Stage[k], src); }
        t1Probe = 2; t1StageState = 1;
    } else if (t1Probe.load() == 2 && t1StageState == 1) {
        const unsigned x = probeX[1] ? probeX[1] : td.Width / 2, y = probeY[1] ? probeY[1] : td.Height / 2;
        for (int k = 0; k < 2; ++k) { if (!t1Stage[k]) continue; D3D11_MAPPED_SUBRESOURCE m{};
            if (ctx->Map(t1Stage[k], 0, D3D11_MAP_READ, 0, &m) == S_OK) { D3D11_TEXTURE2D_DESC sd{}; t1Stage[k]->GetDesc(&sd);
                const unsigned xx = std::min(x, sd.Width - 1), yy = std::min(y, sd.Height - 1); uint32_t raw[2]{}; memcpy(raw, static_cast<const uint8_t*>(m.pData) + size_t(yy) * m.RowPitch + size_t(xx) * 4, 4);
                float f; memcpy(&f, raw, 4);
                BVR_LOG("[ac4 t1probe] %s at %u,%u: raw %08X float %.6f unorm24 %.6f", k ? "REAL depth-stencil" : "t1 (what the motion step reads)", xx, yy, raw[0], f, double(raw[0] & 0xFFFFFF) / 16777215.0);
                ctx->Unmap(t1Stage[k], 0); } }
        t1Probe = 0; t1StageState = 0;
    }
    const int fx = objDepth.load();
    if (fx == 1 && dr && r != dr) {
        if (td.Width == dd.Width && td.Height == dd.Height && td.Format == dd.Format) { ctx->CopyResource(r, dr); if (objDepthCopies.fetch_add(1) == 0) BVR_LOG("[ac4 objdepth] real depth copied into t1 before the motion pass"); }
        else if (objDepthFail.fetch_add(1) < 3) BVR_LOG("[ac4 objdepth] copy impossible: t1 %ux%u fmt %u vs depth %ux%u fmt %u", td.Width, td.Height, unsigned(td.Format), dd.Width, dd.Height, unsigned(dd.Format));
    }
    if (fx == 2 && dr && realDepthFor != dr) { rel(realDepthSrv); realDepthFor = dr; D3D11_SHADER_RESOURCE_VIEW_DESC v{}; v.Format = depth_srv_format(dd.Format); v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; v.Texture2D.MipLevels = 1;
        if (v.Format == DXGI_FORMAT_UNKNOWN || FAILED(dev->CreateShaderResourceView(dr, &v, &realDepthSrv))) { realDepthSrv = nullptr; BVR_LOG("[ac4 objdepth] no view on the real depth (fmt %u)", unsigned(dd.Format)); }
        else BVR_LOG("[ac4 objdepth] own view on the real depth (fmt %u -> %u)", unsigned(dd.Format), unsigned(v.Format)); }
    if (dr) dr->Release(); if (r) r->Release();
    frameDraw = 0; tagFirst = tagLast = -1;
}
bool objmv_draw(ID3D11DeviceContext* ctx, unsigned n) {
    if (objMv.load(std::memory_order_relaxed) <= 0 || n != 3 || cur_ph(ctx) != 0xAAAEBD1Cu) return false;
    const int re = ::bvr::aa::native::render_eye(); if (!re) return false;
    const int eye = re > 0 ? 1 : 0;
    ID3D11RenderTargetView* rtv = nullptr; ID3D11DepthStencilView* dsv = nullptr; ctx->OMGetRenderTargets(1, &rtv, &dsv); if (!rtv) { if (dsv) dsv->Release(); return false; }
    ID3D11Resource* res = nullptr; rtv->GetResource(&res); ID3D11Texture2D* tex = nullptr; if (res) { res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex); res->Release(); }
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev);
    D3D11_TEXTURE2D_DESC rd{}; if (tex) tex->GetDesc(&rd);
    const bool ok = tex && dev && objmv_ps(dev) && obj_ensure(dev, objEye[eye], rd);
    bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
    if (dev) { bvr::frame_inspector::ScopedSuppress sup; objdepth_pre(ctx, dev); if (!tagNoColour) { D3D11_BLEND_DESC bl{}; bl.RenderTarget[0].RenderTargetWriteMask = 0; bl.RenderTarget[0].SrcBlend = bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE; bl.RenderTarget[0].DestBlend = bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO; bl.RenderTarget[0].BlendOp = bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD; createBlendO ? createBlendO(dev, &bl, &tagNoColour) : dev->CreateBlendState(&bl, &tagNoColour); } redz_fix(ctx, dev, eye); }   // TAGPOST-11 / REDZ
    { bvr::frame_inspector::ScopedSuppress sup;
      if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);   // the game's camera pass (far pixels)
      if (ok) {
        ObjEye& e = objEye[eye];
        ctx->CopyResource(e.copy, tex);
        ID3D11PixelShader* ops = nullptr; ctx->PSGetShader(&ops, nullptr, nullptr); ID3D11ShaderResourceView* osrv = nullptr; ctx->PSGetShaderResources(3, 1, &osrv);
        ID3D11BlendState* ob = nullptr; float bf[4]{}; UINT sm = 0; ctx->OMGetBlendState(&ob, bf, &sm);
        ctx->OMSetRenderTargets(1, &e.objRtv, nullptr); ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        const float zero[4]{}; ctx->ClearRenderTargetView(e.objRtv, zero);
        { const int dv = objMvDbg.load() & 3, uv = objMvUnk.load(); const int vi = dv ? dv : uv == 1 ? 4 : uv == 2 ? 5 : uv == 3 ? 6 : uv == 4 ? 7 : 0; ctx->PSSetShader(psObjMvV[vi] ? psObjMvV[vi] : psObjMv, nullptr, 0); } ctx->PSSetShaderResources(3, 1, &e.copySrv);
        ID3D11ShaderResourceView* t1Old = nullptr; ID3D11ShaderResourceView* t1New = redz[eye].fixReady ? redz[eye].fixSrv : (objDepth.load() == 2 ? realDepthSrv : nullptr); const bool realD = t1New != nullptr; if (realD) { ctx->PSGetShaderResources(1, 1, &t1Old); ctx->PSSetShaderResources(1, 1, &t1New); ++objDepthViews; }
        if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);
        if (realD) { ctx->PSSetShaderResources(1, 1, &t1Old); if (t1Old) t1Old->Release(); }
        ID3D11ShaderResourceView* nullSrv = nullptr; ctx->PSSetShaderResources(3, 1, osrv ? &osrv : &nullSrv); ctx->PSSetShader(ops, nullptr, 0); ctx->OMSetBlendState(ob, bf, sm);
        ctx->OMSetRenderTargets(1, &rtv, dsv);
        if (osrv) osrv->Release(); if (ops) ops->Release(); if (ob) ob->Release();
        if (motionTexE[eye] != tex) { if (motionTexE[eye]) motionTexE[eye]->Release(); motionTexE[eye] = tex; tex->AddRef(); }   // MVWATCH
        e.writtenMs = GetTickCount64(); if (objMvDraws.fetch_add(1) == 0) BVR_LOG("[ac4 objmv] first object-motion pass (eye %c, %ux%u, target fmt %u)", eye ? 'R' : 'L', rd.Width, rd.Height, unsigned(rd.Format));
        objmv_stats(ctx, e, eye);
      } }
    if (tex) tex->Release(); if (dev) dev->Release(); rtv->Release(); if (dsv) dsv->Release();
    return true;
}
bool tag_dejitter(ID3D11DeviceContext* ctx, unsigned n) {
    const int m = tagJit.load(std::memory_order_relaxed); if (!m) return false;
    if (cur_ph(ctx) != 0xA3FB21A8u) return false;
    tagSeenMs.store(GetTickCount64(), std::memory_order_relaxed); ++tagSeen;
    if (m != 1 && m != 3) return false;
    float jx = 0, jy = 0; unsigned w = 0, h = 0;
    if (!::bvr::aa::native::last_jitter(jx, jy, w, h) || (jx == 0 && jy == 0)) return false;
    D3D11_VIEWPORT v{}; UINT nv = 1; ctx->RSGetViewports(&nv, &v); if (!nv || v.Width < 1) return false;
    const float s = m == 1 ? -1.f : 1.f;
    D3D11_VIEWPORT o = v; o.TopLeftX += s * jx * v.Width / float(w); o.TopLeftY += s * jy * v.Height / float(h);
    ctx->RSSetViewports(1, &o);
    bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
    if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);
    ctx->RSSetViewports(1, &v);
    if (tagDejits.fetch_add(1) < 2) BVR_LOG("[ac4 tagjit] glow pass %.0fx%.0f drawn with the nudge removed (%+.3f, %+.3f px of %ux%u, mode %d)", v.Width, v.Height, jx, jy, w, h, m);
    return true;
}
// MKHOLD (2026-11-27, JJ: with OFXR a marker "flickers back onto the 2D HUD sheet while also staying in 3D"): every early-out below
// left a marker piece on the flat sheet. Under OFXR's 100+ ms stalls the likely ones are frames with no eye label (held / flat
// re-submits), one-frame menu flips and anchors older than 2 UI steps. MKHOLD: reuse the last anchor set for 400 ms, and while VR runs
// a piece that matches a marker is never left on the sheet (dropped when it cannot be drawn in the eye). Counters say which fired.
// `aa fx mkhold on|off` (ini MarkerHold, default on).
std::atomic<bool> mkHold{true}; std::atomic<unsigned> mkFlat{}, mkMenu{}, mkHeldAnchors{}, mkDropped{}, mkNoShadow{}, mkNoVerts{};
static float mkCache[64][5]; static int mkCacheN = 0; static ULONGLONG mkCacheTick = 0;
int mkUiIdx = 0; bool on_sheet(ID3D11DeviceContext* ctx); extern std::atomic<bool> mkOutside;
void mk_frame(int eye) {   // MKPREV / MKINST: one eye frame = one list of moved pieces (+ their UI draw index)
    const uint64_t frameKey = (uint64_t(::bvr::aa::native::completed_pairs()) << 2) | unsigned(eye + 1);
    if (frameKey != mkFrameKey) { const int pe = std::clamp(mkFrameEye + 1, 0, 2); memcpy(mkPrev[pe], mkMoved, sizeof(MkBox) * mkMovedN); mkPrevN[pe] = mkMovedN; mkFrameKey = frameKey; mkFrameEye = eye; mkMovedN = 0; mkUiIdx = 0; mkIconOrd = 0; }
}
// MKINST (2026-11-30, JJ: the loot amount's dark strip stays on the flat HUD; it never reached the matcher): the HUD also draws
// INSTANCED pieces, which only had a counting tap. Now: every instanced draw while the HUD sheet is bound is logged into the ring
// (reason 6) and, with `aa fx mkinst on` (ini MarkerInstanced), joins the moved marker piece drawn within the next 4 UI draws (this
// frame or this eye's previous frame) - drawn into the eye on that marker's card instead of the sheet. `aa fx mkinstlog N` logs them.
std::atomic<bool> mkInst{true}; std::atomic<int> mkInstReach{4}; std::atomic<int> mkInstLog{0}; std::atomic<unsigned> mkInstSeen{}, mkInstMoved{};
// REFLLENS (2026-12-01, JJ on the ship: ocean reflections "aren't fusing" and "move when rolling head"; live A/B: angled eyes (centred
// lens per eye) FUSE, the shifted lens does not; sun glint better with the shifted lens). The planar reflection (vs EEA1CCC7 & co, clip
// plane g_ClipPlane, into one half-size target, 9 shader pairs, every eye frame) is drawn through the engine's CENTRED lens and read by
// the ocean (ps F43F4105) at the pixel's own screen position = the exact lens. The centred -> exact map is affine in NDC, so it is a
// VIEWPORT change: W' = a W, X' = X + W (b + 1 - a) / 2, H' = c H, Y' = Y + H (1 - d - c) / 2 (VR_ESSENTIALS §6 viewport move).
// The target is learned from vs EEA1CCC7's render target; every draw into it (any shader, instanced too) gets the moved viewport while
// it has the target's full size; the original comes back when another target is drawn. `aa fx refllens on|off` (ini ReflLens, default 1).
float reflSign[3]{1, 1, 1}; std::atomic<bool> reflLens{true}; std::atomic<unsigned> reflMoved{}, reflSeen{}; void* reflTex{}; D3D11_VIEWPORT reflOrig{}, reflWant{}; bool reflApplied{}; std::atomic<unsigned> reflRestored{};
// REFLSHARP (2026-12-01, JJ: island reflections look "painted on"; measured: the reflection's left-right shift equals the island's (556 px)
// with DLSS on and off = right depth; the ocean (ps 1F6CF1B0 / 62046404) reads the BLURRED quarter-size copy R314 at t7 (blur ps 1FB29F5F
// R86 -> 384x408 -> 192x204), too soft to fuse). `aa fx reflsharp on|off` (ini ReflSharp, default 0): the ocean draws read the sharp
// half-size reflection itself (the game's own SRV of it, taken from the blur pass's t0 and HELD with AddRef - LENDSAFE) at t7; t7 is
// put back on the next non-ocean draw.
std::atomic<bool> reflSharp{false}; ID3D11ShaderResourceView* reflSharpSrv{}; ID3D11ShaderResourceView* reflSharpPrev{}; bool reflSharpSet{}; std::atomic<unsigned> reflSharpDraws{};
void *reflTexFwd{};
void refl_sharp(ID3D11DeviceContext* ctx) {
    const uint32_t ph = cur_ph(ctx);
    if (ph == 0x1FB29F5Fu && reflTexFwd) {   // the blur's first step reads the sharp reflection at t0: keep that view
        ID3D11ShaderResourceView* v = nullptr; ctx->PSGetShaderResources(0, 1, &v);
        if (v) { ID3D11Resource* r = nullptr; v->GetResource(&r);
            if (r == reflTexFwd && v != reflSharpSrv) { if (reflSharpSrv) reflSharpSrv->Release(); reflSharpSrv = v; v = nullptr; static unsigned lg{}; if (lg++ < 3) BVR_LOG("[ac4 reflsharp] sharp reflection view held %p", (void*)reflSharpSrv); }
            if (r) r->Release(); if (v) v->Release(); }
    }
    const bool ocean = ph == 0x1F6CF1B0u || ph == 0x62046404u;
    if (ocean && reflSharp.load(std::memory_order_relaxed) && reflSharpSrv) {
        if (!reflSharpSet) { ctx->PSGetShaderResources(7, 1, &reflSharpPrev); reflSharpSet = true; }
        ctx->PSSetShaderResources(7, 1, &reflSharpSrv); ++reflSharpDraws;
    } else if (!ocean && reflSharpSet) {
        ID3D11ShaderResourceView* cur = nullptr; ctx->PSGetShaderResources(7, 1, &cur);
        if (cur == reflSharpSrv) ctx->PSSetShaderResources(7, 1, &reflSharpPrev);
        if (cur) cur->Release(); if (reflSharpPrev) { reflSharpPrev->Release(); reflSharpPrev = nullptr; } reflSharpSet = false;
    }
}
// WATERHOLD (2026-12-02, JJ: "is there any way we can stop the water movement?" - to judge reflections and waves in stereo; FREEZE
// sped the ocean up because its waves run on their own clock). The ocean's wave textures (vs 92F7FEDA t-slots) are written by no draw
// (trace 01:47: compute or CPU upload), so: `aa fx waterhold on` snapshots every texture the ocean VERTEX shader reads (CopyResource
// into our own copies, once) and binds the snapshots to every ocean draw (vs and the ps slots holding the same textures), and holds
// the ps scrolling NormalMapUVScrolling ($Globals byte 2256) at its first value (GPU copy, no read-back). Everything is put back on
// the next non-ocean draw. Live test switch, not saved. Log "[ac4 waterhold]".
std::atomic<bool> waterHold{false}, waterHoldReset{false}; std::atomic<unsigned> whMask{0x1FFFFu}; /* v2: bits 0-15 vs slots, bit 16 scrolling */ std::atomic<unsigned> whDraws{}, whTex{}, whFail{};
struct WhTex { ID3D11Resource* copy; ID3D11ShaderResourceView* srv; };
std::unordered_map<ID3D11Resource*, WhTex> whMap; std::unordered_map<unsigned, ID3D11Buffer*> whCb; ID3D11Buffer* whScroll{}; bool whScrollSet{};
ID3D11ShaderResourceView* whVsOrig[16]{}; ID3D11ShaderResourceView* whPsOrig[16]{}; ID3D11ShaderResourceView* whVsOurs[16]{}; ID3D11ShaderResourceView* whPsOurs[16]{};
ID3D11Buffer* whPsCbOrig{}; ID3D11Buffer* whPsCbOurs{}; bool whBound{}; void* whLastVs[16]{};
void water_restore(ID3D11DeviceContext* ctx) {
    for (int s = 0; s < 16; ++s) {
        if (whVsOurs[s]) { ID3D11ShaderResourceView* c = nullptr; ctx->VSGetShaderResources(s, 1, &c); if (c == whVsOurs[s]) ctx->VSSetShaderResources(s, 1, &whVsOrig[s]); if (c) c->Release(); }
        if (whPsOurs[s]) { ID3D11ShaderResourceView* c = nullptr; ctx->PSGetShaderResources(s, 1, &c); if (c == whPsOurs[s]) ctx->PSSetShaderResources(s, 1, &whPsOrig[s]); if (c) c->Release(); }
        if (whVsOrig[s]) whVsOrig[s]->Release(); if (whPsOrig[s]) whPsOrig[s]->Release(); whVsOrig[s] = whPsOrig[s] = whVsOurs[s] = whPsOurs[s] = nullptr;
    }
    if (whPsCbOurs) { ID3D11Buffer* c = nullptr; ctx->PSGetConstantBuffers(0, 1, &c); if (c == whPsCbOurs) ctx->PSSetConstantBuffers(0, 1, &whPsCbOrig); if (c) c->Release(); }
    if (whPsCbOrig) whPsCbOrig->Release(); whPsCbOrig = whPsCbOurs = nullptr; whBound = false;
}
// OCEANTEX (2026-12-04, JJ: waves "fusing, but at the wrong depth"; "turn the water transparency off too"): measured (re/waterdepth/wd.py)
// the pattern on far water fuses at ~375 px = ~9 m while the depth buffer's water surface says ~370.6 (~30 m). To name WHICH part of the
// ocean carries it, `aa fx oceantex <slot> black|white|grey|flat|off` replaces one PIXEL-shader texture slot of the ocean draws (ps
// 1F6CF1B0 / 62046404) with a 1x1 texture: t0 NormalMap (flat = no ripples), t7 reflection (black = none), t12 refraction (black = opaque
// water, no sea bed), t2 WaveFoamMap ... `aa fx oceantex off` = all back. Put back on the next non-ocean draw. Not saved.
std::atomic<int> otMode[16]{}; std::atomic<unsigned> otDraws{}; ID3D11ShaderResourceView* otSrv[5]{}; ID3D11ShaderResourceView* otOrig[16]{}; bool otBound{};
void ocean_tex_restore(ID3D11DeviceContext* ctx) {
    for (int s = 0; s < 16; ++s) if (otOrig[s] || otMode[s].load()) { ID3D11ShaderResourceView* c = nullptr; ctx->PSGetShaderResources(s, 1, &c);
        bool ours = false; for (auto* o : otSrv) if (o && c == o) ours = true;
        if (ours) ctx->PSSetShaderResources(s, 1, &otOrig[s]); if (c) c->Release(); if (otOrig[s]) { otOrig[s]->Release(); otOrig[s] = nullptr; } }
    otBound = false;
}
void ocean_tex(ID3D11DeviceContext* ctx, bool oceanPs) {
    if (otBound) ocean_tex_restore(ctx);
    if (!oceanPs) return;
    bool any = false; for (auto& m : otMode) if (m.load(std::memory_order_relaxed)) any = true; if (!any) return;
    if (!otSrv[1]) { ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (!dev) return;
        const uint32_t px[5] = {0, 0xFF000000u, 0xFFFFFFFFu, 0xFF808080u, 0xFFFF8080u};   // -, black, white, grey, flat normal (0.5, 0.5, 1)
        for (int k = 1; k < 5; ++k) { D3D11_TEXTURE2D_DESC d{}; d.Width = d.Height = 1; d.MipLevels = d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA sd{&px[k], 4, 4}; ID3D11Texture2D* t = nullptr; if (SUCCEEDED(dev->CreateTexture2D(&d, &sd, &t)) && t) { dev->CreateShaderResourceView(t, nullptr, &otSrv[k]); t->Release(); } }
        dev->Release(); if (!otSrv[1]) return; }
    bvr::frame_inspector::ScopedSuppress sup;
    for (int s = 0; s < 16; ++s) { const int m = otMode[s].load(std::memory_order_relaxed); if (m < 1 || m > 4 || !otSrv[m]) continue;
        ctx->PSGetShaderResources(s, 1, &otOrig[s]); ctx->PSSetShaderResources(s, 1, &otSrv[m]); }
    otBound = true; ++otDraws;
}
// WATERHOLD v3 (2026-12-04): v1/v2 froze the wave TEXTURES but the ocean vs (92F7FEDA) places them relative to OceanConstscb (vs cb5) row
// 21 m_OceanViewOffset (+ rows 0, 1, 8: scales, normal/foam offset), which kept moving = the frozen mesh drifted away ("the water
// disappeared"). Mask bit 17 also freezes the whole vs cb5 (one GPU copy, bound to ocean vs draws). `aa fx waterhold 3FFFF` = all.
ID3D11Buffer* whCb5{}; ID3D11Buffer* whCb5Orig{}; bool whCb5Set{}, whCb5Bound{};
void water_hold(ID3D11DeviceContext* ctx) {
    const uint32_t ph = cur_ph(ctx), vh = cur_vh(ctx);
    const bool ocean = vh == 0x92F7FEDAu || ph == 0x1F6CF1B0u || ph == 0x62046404u;
    ocean_tex(ctx, ph == 0x1F6CF1B0u || ph == 0x62046404u);   // OCEANTEX
    if (whCb5Bound) { ID3D11Buffer* c = nullptr; ctx->VSGetConstantBuffers(5, 1, &c); if (c == whCb5) ctx->VSSetConstantBuffers(5, 1, &whCb5Orig); if (c) c->Release(); if (whCb5Orig) { whCb5Orig->Release(); whCb5Orig = nullptr; } whCb5Bound = false; }
    if (waterHold.load(std::memory_order_relaxed) && vh == 0x92F7FEDAu && (whMask.load(std::memory_order_relaxed) >> 17 & 1)) {   // WATERHOLD v3
        ID3D11Buffer* b = nullptr; ctx->VSGetConstantBuffers(5, 1, &b);
        if (b) { D3D11_BUFFER_DESC bd{}; b->GetDesc(&bd); ID3D11Device* dev = nullptr; ctx->GetDevice(&dev);
            if (dev && !whCb5) { D3D11_BUFFER_DESC nd{}; nd.ByteWidth = bd.ByteWidth; nd.Usage = D3D11_USAGE_DEFAULT; nd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; dev->CreateBuffer(&nd, nullptr, &whCb5); whCb5Set = false; }
            if (whCb5) { D3D11_BUFFER_DESC od{}; whCb5->GetDesc(&od);
                if (od.ByteWidth == bd.ByteWidth) { bvr::frame_inspector::ScopedSuppress sup;
                    if (!whCb5Set) { ctx->CopyResource(whCb5, b); whCb5Set = true; BVR_LOG("[ac4 waterhold] v3 ocean vs cb5 (%u bytes) held: view offset + scales frozen with the wave textures", bd.ByteWidth); }
                    whCb5Orig = b; b = nullptr; ctx->VSSetConstantBuffers(5, 1, &whCb5); whCb5Bound = true; } }
            if (dev) dev->Release(); if (b) b->Release(); }
    }
    if (whBound && (!ocean || !waterHold.load(std::memory_order_relaxed))) water_restore(ctx);
    if (waterHoldReset.exchange(false)) { for (auto& kv : whMap) { if (kv.second.srv) kv.second.srv->Release(); if (kv.second.copy) kv.second.copy->Release(); } whMap.clear(); if (whScroll) { whScroll->Release(); whScroll = nullptr; } whScrollSet = false; whCb5Set = false; }
    if (!ocean || !waterHold.load(std::memory_order_relaxed)) return;
    if (whBound) water_restore(ctx);
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (!dev) return;
    bvr::frame_inspector::ScopedSuppress sup;
    ID3D11ShaderResourceView* v[16]{}; if (vh == 0x92F7FEDAu) ctx->VSGetShaderResources(0, 16, v); ID3D11Resource* vr[16]{};   // snapshots only from the ocean's own vs layout
    for (int s = 0; s < 16; ++s) { if (!v[s]) continue;
        ID3D11Resource* r = nullptr; v[s]->GetResource(&r); vr[s] = r;
        // keyed by VS SLOT (a pooled / ping-pong texture would otherwise give two frozen moments, one per frame = per eye)
        ID3D11Resource* key = reinterpret_cast<ID3D11Resource*>(uintptr_t(s + 1));
        auto it = whMap.find(key);
        if (it == whMap.end()) { WhTex t{};
            D3D11_RESOURCE_DIMENSION dim{}; r->GetType(&dim);
            if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) { D3D11_TEXTURE2D_DESC d{}; static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
                d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE; d.CPUAccessFlags = 0; d.MiscFlags &= D3D11_RESOURCE_MISC_TEXTURECUBE;
                ID3D11Texture2D* c = nullptr; if (SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &c)) && c) { ctx->CopyResource(c, r); t.copy = c;
                    D3D11_SHADER_RESOURCE_VIEW_DESC sd{}; v[s]->GetDesc(&sd); if (FAILED(dev->CreateShaderResourceView(c, &sd, &t.srv))) t.srv = nullptr; } }
            if (!t.srv) ++whFail; else ++whTex;
            { D3D11_SHADER_RESOURCE_VIEW_DESC sd{}; v[s]->GetDesc(&sd); D3D11_TEXTURE2D_DESC d{}; if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
              BVR_LOG("[ac4 waterhold] ocean vs t%d: %s | dim %d view %d %ux%u array %u mips %u format %d bind %X usage %d", s, t.srv ? "snapshot taken" : "not a plain 2D texture - left live", int(dim), int(sd.ViewDimension), d.Width, d.Height, d.ArraySize, d.MipLevels, int(d.Format), d.BindFlags, int(d.Usage)); }
            it = whMap.emplace(key, t).first;
        }
        if (it->second.srv && (whMask.load(std::memory_order_relaxed) >> s & 1)) { whVsOrig[s] = v[s]; v[s] = nullptr; whVsOurs[s] = it->second.srv; ctx->VSSetShaderResources(s, 1, &whVsOurs[s]); }
        if (v[s]) v[s]->Release();
    }
    ID3D11ShaderResourceView* p[16]{}; ctx->PSGetShaderResources(0, 16, p);
    for (int s = 0; s < 16; ++s) { if (!p[s]) continue;
        ID3D11Resource* r = nullptr; p[s]->GetResource(&r);
        int vs = -1; for (int k = 0; k < 16 && vs < 0; ++k) if (r && (vr[k] == r || (!vr[k] && whLastVs[k] == r))) vs = k;   // the ps reads a texture the ocean vs reads (this draw or its last one)
        auto it = vs < 0 ? whMap.end() : whMap.find(reinterpret_cast<ID3D11Resource*>(uintptr_t(vs + 1)));
        if (it != whMap.end() && it->second.srv && (whMask.load(std::memory_order_relaxed) >> vs & 1)) { whPsOrig[s] = p[s]; p[s] = nullptr; whPsOurs[s] = it->second.srv; ctx->PSSetShaderResources(s, 1, &whPsOurs[s]); }
        if (r) r->Release(); if (p[s]) p[s]->Release();
    }
    if (vh == 0x92F7FEDAu) for (int k = 0; k < 16; ++k) whLastVs[k] = vr[k];   // compare-only pointers
    for (auto* r : vr) if (r) r->Release();
    if ((ph == 0x1F6CF1B0u || ph == 0x62046404u) && (whMask.load(std::memory_order_relaxed) >> 16 & 1)) {   // hold NormalMapUVScrolling (ps $Globals byte 2256)
        ID3D11Buffer* b = nullptr; ctx->PSGetConstantBuffers(0, 1, &b);
        if (b) { D3D11_BUFFER_DESC bd{}; b->GetDesc(&bd);
            if (bd.ByteWidth >= 2272) {
                if (!whScroll) { D3D11_BUFFER_DESC nd{}; nd.ByteWidth = 16; nd.Usage = D3D11_USAGE_DEFAULT; nd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; dev->CreateBuffer(&nd, nullptr, &whScroll); }
                ID3D11Buffer*& cp = whCb[bd.ByteWidth]; if (!cp) { D3D11_BUFFER_DESC nd{}; nd.ByteWidth = bd.ByteWidth; nd.Usage = D3D11_USAGE_DEFAULT; nd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; dev->CreateBuffer(&nd, nullptr, &cp); }
                if (whScroll && cp) {
                    D3D11_BOX box{2256, 0, 0, 2272, 1, 1};
                    if (!whScrollSet) { ctx->CopySubresourceRegion(whScroll, 0, 0, 0, 0, b, 0, &box); whScrollSet = true; BVR_LOG("[ac4 waterhold] scrolling held"); }
                    ctx->CopyResource(cp, b); D3D11_BOX one{0, 0, 0, 16, 1, 1}; ctx->CopySubresourceRegion(cp, 0, 2256, 0, 0, whScroll, 0, &one);
                    whPsCbOrig = b; b = nullptr; whPsCbOurs = cp; ctx->PSSetConstantBuffers(0, 1, &whPsCbOurs);
                } }
            if (b) b->Release(); }
    }
    dev->Release(); whBound = true; ++whDraws;
}
void refl_vp(ID3D11DeviceContext* ctx) {
    water_hold(ctx);   // WATERHOLD
    if (!reflLens.load(std::memory_order_relaxed)) return;
    ID3D11RenderTargetView* rtv = nullptr; ctx->OMGetRenderTargets(1, &rtv, nullptr); void* tex = nullptr;
    if (rtv) { ID3D11Resource* r = nullptr; rtv->GetResource(&r); tex = r; if (r) r->Release(); rtv->Release(); }
    if (!tex) return;
    if (cur_vh(ctx) == 0xEEA1CCC7u && tex != reflTex) { reflTex = tex; reflTexFwd = tex; BVR_LOG("[ac4 refllens] reflection target learned %p", tex); }
    if (tex != reflTex) { if (reflApplied) { reflApplied = false; D3D11_VIEWPORT cv{}; UINT cn = 1; ctx->RSGetViewports(&cn, &cv); if (cn == 1 && std::fabs(cv.Width - reflWant.Width) < .01f && std::fabs(cv.TopLeftX - reflWant.TopLeftX) < .01f && std::fabs(cv.Height - reflWant.Height) < .01f) { ctx->RSSetViewports(1, &reflOrig); ++reflRestored; } } return; }
    ++reflSeen; const int eye = ::bvr::aa::native::render_eye(); if (eye == 0) return;
    float m[4]; if (!::bvr::aa::native::refl_lens_map(m)) return;
    m[1] *= reflSign[0]; m[3] *= reflSign[1]; if (reflSign[2] < 0) { m[0] = 1.f / m[0]; m[2] = 1.f / m[2]; m[1] = -m[1] * m[0]; m[3] = -m[3] * m[2]; }   // REFLSIGN: live sign / inverse checks
    D3D11_VIEWPORT vp{}; UINT n = 1; ctx->RSGetViewports(&n, &vp); if (n != 1) return;
    D3D11_TEXTURE2D_DESC td{}; static_cast<ID3D11Texture2D*>(tex)->GetDesc(&td);
    D3D11_VIEWPORT want = vp; want.Width = m[0] * vp.Width; want.TopLeftX = vp.TopLeftX + vp.Width * (m[1] + 1.f - m[0]) * .5f;
    want.Height = m[2] * vp.Height; want.TopLeftY = vp.TopLeftY + vp.Height * (1.f - m[3] - m[2]) * .5f;
    const bool full = std::fabs(vp.Width - float(td.Width)) < 1.f && std::fabs(vp.Height - float(td.Height)) < 1.f && std::fabs(vp.TopLeftX) < .5f && std::fabs(vp.TopLeftY) < .5f;
    if (!full) return;   // already moved (or a partial viewport of the game's own)
    reflOrig = vp; reflWant = want; ctx->RSSetViewports(1, &want); reflApplied = true; ++reflMoved;
    static unsigned logs{}; if (logs++ < 4) BVR_LOG("[ac4 refllens] eye %d: %.0fx%.0f -> x %.1f y %.1f %.1fx%.1f (map a %.4f b %.4f c %.4f d %.4f)", eye, vp.Width, vp.Height, want.TopLeftX, want.TopLeftY, want.Width, want.Height, m[0], m[1], m[2], m[3]);
}
bool mk_inst_skip(ID3D11DeviceContext* ctx, bool indexed, unsigned count, unsigned instances, unsigned start, int base, unsigned startInstance) {
    refl_vp(ctx);   // REFLLENS
    if (censusLeft.load(std::memory_order_relaxed) > 0 && bvr::ac4::hud::ui_bound()) { census_pre(ctx, count * instances, true); t_census = false; }
    if (!markerEyes.load(std::memory_order_relaxed) || !bvr::ac4::hud::ui_bound()) return false;
    const int eye = ::bvr::aa::native::render_eye(); if (eye == 0 || ::bvr::aa::native::menu_now()) return false;
    mk_frame(eye); const int uiIdx = mkUiIdx++; ++mkInstSeen;
    const ULONGLONG now = GetTickCount64(); const uint32_t ph = cur_ph(ctx);
    // the marker piece this one belongs to: drawn just AFTER it (a background) - this frame's later pieces are unknown yet, so use this
    // eye's previous frame (same draw order), else a piece drawn just BEFORE it in this frame
    const MkBox* hit = nullptr; const int pe = std::clamp(eye + 1, 0, 2);
    for (int k = 0; k < mkPrevN[pe] && !hit; ++k) { const int d = mkPrev[pe][k].idx - uiIdx; if (d > 0 && d <= mkInstReach.load()) hit = &mkPrev[pe][k]; }
    for (int k = mkMovedN - 1; k >= 0 && !hit; --k) { const int d = uiIdx - mkMoved[k].idx; if (d > 0 && d <= mkInstReach.load()) hit = &mkMoved[k]; }
    { MkRec& r = mkRing[mkRingPos++ % kMkRing]; r = {now, ph, nullptr, 0.f, 0.f, float(instances), float(count), hit ? 7 : 6, hit ? hit->anchor : -1, eye}; }
    if (mkInstLog.load(std::memory_order_relaxed) > 0 && mkInstLog.fetch_sub(1) > 0)
        BVR_LOG("[ac4 mkinst] instanced UI draw ps %08X vs %08X %s count %u x %u instances, ui index %d -> %s", ph, cur_vh(ctx), indexed ? "indexed" : "plain", count, instances, uiIdx, hit ? "next to a moved marker" : "no marker next to it");
    if (!hit || !mkInst.load(std::memory_order_relaxed)) return false;
    ID3D11RenderTargetView* eyeRtv = bvr::ac4::hud::final_rtv(ctx); if (!eyeRtv) return false;
    ID3D11RenderTargetView* rt = nullptr; ID3D11DepthStencilView* ds = nullptr; ctx->OMGetRenderTargets(1, &rt, &ds);
    D3D11_VIEWPORT o{}; UINT nv = 1; ctx->RSGetViewports(&nv, &o);
    InstCall ic; ic.on = true; ic.indexed = indexed; ic.count = count; ic.instances = instances; ic.start = start; ic.base = base; ic.startInstance = startInstance;
    const bool ok = marker_card_draw(ctx, count, hit->a, eyeRtv, o, ic);
    ctx->OMSetRenderTargets(1, &rt, ds); ctx->RSSetViewports(1, &o); if (rt) rt->Release(); if (ds) ds->Release();
    if (ok && mkInstMoved.fetch_add(1) < 3) BVR_LOG("[ac4 mkinst] instanced UI draw ps %08X moved into 3D with its marker (ui index %d)", ph, uiIdx);
    return ok;
}
thread_local int t_mkWhy = 0;   // MKWHY: last marker_draw exit (see mk_why_name)
// AIMMARK (2026-12-02, JJ: "the gun target ... is on the 2D HUD sheet and it doesn't line up with where the gun actually shoots"; skip
// stepper 23:47 with controls: the pistol reticle = ps C8795E41 at the stage centre). VR_WORLD_MARKERS_GUIDE "Aim reticles" / Batman City
// AIMDEPTH: a small C8795E41 piece at the stage centre is drawn into the eye as a marker card at the first surface along the aim line
// (one-thread compute march of THIS eye's scene depth copy, 96 geometric steps + 8 halvings, answer read back a few frames later), never
// on the flat sheet. `aa fx aim 0|1|2` (0 game, 1 game camera centre line, 2 head look line; ini AimMark, default 1), `aa fx aimmin <m>`
// (surfaces nearer are skipped: Edward, default 3), `aa fx aimfar <m>` (no hit / sky, default 40), `aa fx aimrev on|off` (depth direction).
std::atomic<int> aimLog{0}; std::atomic<int> aimMode{1}; std::atomic<float> aimMin{3.f}, aimFar{40.f}; std::atomic<bool> aimRev{false};
std::atomic<unsigned> aimPieces{}, aimDrawn{}, aimHits{}, aimMiss{}, aimMarches{}, aimNoDepth{}, aimFail{};
float aimDist[2]{40.f, 40.f}; uint64_t aimMarchKey = 0; std::atomic<unsigned long long> aimSeenMs{0};
ID3D11ComputeShader* aimCs{}; ID3D11Buffer* aimCbuf{}; ID3D11Buffer* aimOut{}; ID3D11UnorderedAccessView* aimUav{}; ID3D11Buffer* aimStage[4]{}; int aimStageEye[4]{}; bool aimStageBusy[4]{}; unsigned aimStagePos = 0; bool aimInitDone = false, aimInitOk = false;
const char* kAimCs = R"(
Texture2D<float> depthT : register(t0);
RWStructuredBuffer<float> outT : register(u0);
cbuffer C : register(b0) { row_major float4x4 VP; float4 O; float4 D; float4 P; };
float side(float t, out bool on) { float3 p = O.xyz + D.xyz * t; float4 c = mul(float4(p, 1), VP); on = false; if (c.w <= 1e-4) return 0;
  float2 n = c.xy / c.w; if (abs(n.x) > 1 || abs(n.y) > 1) return 0;
  uint2 px = min(uint2((n.x * .5 + .5) * P.z, (.5 - n.y * .5) * P.w), uint2(P.z - 1, P.w - 1));
  float d = depthT.Load(int3(px, 0)); float z = c.z / c.w; on = true; return O.w > .5 ? d - z : z - d; }
[numthreads(1, 1, 1)] void main() {
  float t0 = P.x, t1 = P.y, k = pow(t1 / t0, 1.0 / 96.0), prev = t0, hit = -1;
  for (int i = 0; i <= 96; ++i) { float t = t0 * pow(k, i); bool on; float s = side(t, on);
    if (on && s > 0) { float a = prev, b = t; for (int j = 0; j < 8; ++j) { float m = (a + b) * .5; bool o2; float s2 = side(m, o2); if (o2 && s2 > 0) b = m; else a = m; } hit = b; break; }
    prev = t; }
  outT[0] = hit; }
)";
bool aim_init(ID3D11Device* dev) {
    if (aimInitDone) return aimInitOk; aimInitDone = true;
    ID3DBlob* code = nullptr; ID3DBlob* err = nullptr;
    if (FAILED(D3DCompile(kAimCs, strlen(kAimCs), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &err)) || !code) { BVR_LOG("[ac4 aim] march shader failed: %s", err ? static_cast<const char*>(err->GetBufferPointer()) : "?"); if (err) err->Release(); return false; }
    if (err) err->Release();
    bool ok = SUCCEEDED(dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &aimCs)); code->Release();
    D3D11_BUFFER_DESC cb{}; cb.ByteWidth = 112; cb.Usage = D3D11_USAGE_DEFAULT; cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER; ok = ok && SUCCEEDED(dev->CreateBuffer(&cb, nullptr, &aimCbuf));
    D3D11_BUFFER_DESC ob{}; ob.ByteWidth = 16; ob.Usage = D3D11_USAGE_DEFAULT; ob.BindFlags = D3D11_BIND_UNORDERED_ACCESS; ob.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; ob.StructureByteStride = 4;
    ok = ok && SUCCEEDED(dev->CreateBuffer(&ob, nullptr, &aimOut));
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{}; ud.Format = DXGI_FORMAT_UNKNOWN; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = 4; ok = ok && SUCCEEDED(dev->CreateUnorderedAccessView(aimOut, &ud, &aimUav));
    D3D11_BUFFER_DESC sb{}; sb.ByteWidth = 16; sb.Usage = D3D11_USAGE_STAGING; sb.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sb.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; sb.StructureByteStride = 4;
    for (auto& s : aimStage) ok = ok && SUCCEEDED(dev->CreateBuffer(&sb, nullptr, &s));
    BVR_LOG("[ac4 aim] depth march %s", ok ? "ready" : "FAILED (reticle at the fixed distance)"); aimInitOk = ok; return ok;
}
void aim_poll(ID3D11DeviceContext* ctx) {   // answers from earlier eye frames (never waits)
    for (int i = 0; i < 4; ++i) { if (!aimStageBusy[i]) continue;
        D3D11_MAPPED_SUBRESOURCE ms{}; if (ctx->Map(aimStage[i], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &ms) != S_OK) continue;
        float h = -1; memcpy(&h, ms.pData, 4); ctx->Unmap(aimStage[i], 0); aimStageBusy[i] = false;
        const int e = aimStageEye[i]; if (h > 0 && std::isfinite(h)) { aimDist[e] = h; ++aimHits; } else { aimDist[e] = aimFar.load(); ++aimMiss; } }
}
void aim_march(ID3D11DeviceContext* ctx, int eye, const float o[3], const float d[3]) {
    const uint64_t key = (uint64_t(::bvr::aa::native::completed_pairs()) << 2) | unsigned(eye + 1); if (key == aimMarchKey) return; aimMarchKey = key;
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev); if (!dev) return; const bool ok = aim_init(dev); dev->Release(); if (!ok) return;
    ID3D11ShaderResourceView* depth = bvr::ac4::hud::afw_depth(); if (!depth) { ++aimNoDepth; return; }
    const int slot = int(aimStagePos % 4); if (aimStageBusy[slot]) return;
    float vp[16], inv[16], pos[3]; if (!::bvr::aa::native::eye_view_proj(vp, inv, pos)) return;
    ID3D11Resource* r = nullptr; depth->GetResource(&r); D3D11_TEXTURE2D_DESC td{}; if (r) { static_cast<ID3D11Texture2D*>(r)->GetDesc(&td); r->Release(); } if (!td.Width) return;
    float cb[28]; memcpy(cb, vp, 64); cb[16] = o[0]; cb[17] = o[1]; cb[18] = o[2]; cb[19] = aimRev.load() ? 1.f : 0.f; cb[20] = d[0]; cb[21] = d[1]; cb[22] = d[2]; cb[23] = 0;
    cb[24] = aimMin.load(); cb[25] = std::fmax(aimFar.load(), aimMin.load() + 1.f); cb[26] = float(td.Width); cb[27] = float(td.Height);
    bvr::frame_inspector::ScopedSuppress sup;
    ID3D11ComputeShader* oCs = nullptr; ctx->CSGetShader(&oCs, nullptr, nullptr); ID3D11ShaderResourceView* oSrv = nullptr; ctx->CSGetShaderResources(0, 1, &oSrv);
    ID3D11UnorderedAccessView* oUav = nullptr; ctx->CSGetUnorderedAccessViews(0, 1, &oUav); ID3D11Buffer* oCb = nullptr; ctx->CSGetConstantBuffers(0, 1, &oCb);
    ctx->UpdateSubresource(aimCbuf, 0, nullptr, cb, 0, 0);
    ctx->CSSetShader(aimCs, nullptr, 0); ctx->CSSetShaderResources(0, 1, &depth); ctx->CSSetUnorderedAccessViews(0, 1, &aimUav, nullptr); ctx->CSSetConstantBuffers(0, 1, &aimCbuf);
    ctx->Dispatch(1, 1, 1);
    ID3D11UnorderedAccessView* nu = nullptr; ctx->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
    ctx->CSSetShader(oCs, nullptr, 0); ctx->CSSetShaderResources(0, 1, &oSrv); ctx->CSSetUnorderedAccessViews(0, 1, &oUav, nullptr); ctx->CSSetConstantBuffers(0, 1, &oCb);
    if (oCs) oCs->Release(); if (oSrv) oSrv->Release(); if (oUav) oUav->Release(); if (oCb) oCb->Release();
    ctx->CopyResource(aimStage[slot], aimOut); aimStageBusy[slot] = true; aimStageEye[slot] = eye > 0 ? 1 : 0; ++aimStagePos; ++aimMarches;
}
bool aim_piece(ID3D11DeviceContext* ctx, unsigned n) {
    const int mode = aimMode.load(std::memory_order_relaxed); if (!mode || cur_ph(ctx) != 0xC8795E41u) return false;
    const int eye = ::bvr::aa::native::render_eye(); if (eye == 0 || ::bvr::aa::native::menu_now()) return false;
    float c0[184]{}; ID3D11Buffer* b0 = nullptr; ctx->VSGetConstantBuffers(0, 1, &b0); const unsigned got = b0 ? bvr::frame_inspector::cb_shadow(b0, c0, sizeof c0) : 0; if (b0) b0->Release();
    if (got < 720) return false;
    float v[4][3]{}; if (ui_vertices(ctx, v) != 4) return false;
    const float* m = c0 + 164; float lo[2] = {9, 9}, hi[2] = {-9, -9}; int sane = 0;
    for (int i = 0; i < 4; ++i) { const float cw = m[12] * v[i][0] + m[13] * v[i][1] + m[14] * v[i][2] + m[15]; if (std::fabs(cw) < 1e-6f) return false;
        const float x = (m[0] * v[i][0] + m[1] * v[i][1] + m[2] * v[i][2] + m[3]) / cw, y = (m[4] * v[i][0] + m[5] * v[i][1] + m[6] * v[i][2] + m[7]) / cw;
        if (!(std::fabs(x) < 4.f && std::fabs(y) < 4.f)) continue; ++sane; lo[0] = std::fmin(lo[0], x); lo[1] = std::fmin(lo[1], y); hi[0] = std::fmax(hi[0], x); hi[1] = std::fmax(hi[1], y); }
    if (!sane) return false;
    const float cx = (lo[0] + hi[0]) * .5f, cy = (lo[1] + hi[1]) * .5f;
    if (aimLog.load(std::memory_order_relaxed) > 0 && aimLog.fetch_sub(1) > 0) BVR_LOG("[ac4 aimlog] C8795E41 piece at %.3f,%.3f size %.3fx%.3f n %u sub %u eye %d", cx, cy, hi[0] - lo[0], hi[1] - lo[1], n, t_subOff, eye);
    if (!(hi[0] - lo[0] < .15f && hi[1] - lo[1] < .25f && std::fabs(cx) < .08f && std::fabs(cy) < .12f)) return false;
    ++aimPieces; aimSeenMs.store(GetTickCount64(), std::memory_order_relaxed);
    static unsigned lg{}; if (lg++ < 6) BVR_LOG("[ac4 aim] reticle piece at %.3f,%.3f size %.3fx%.3f n %u eye %d (mode %d)", cx, cy, hi[0] - lo[0], hi[1] - lo[1], n, eye, mode);
    float o[3], d[3]; if (!::bvr::aa::native::aim_ray(mode, o, d)) { ++aimFail; return false; }
    aim_poll(ctx); aim_march(ctx, eye, o, d);
    const float dist = aimDist[eye > 0 ? 1 : 0];
    const float A[5] = {o[0] + d[0] * dist, o[1] + d[1] * dist, o[2] + d[2] * dist, 0.f, 0.f};
    ID3D11RenderTargetView* eyeRtv = bvr::ac4::hud::final_rtv(ctx); if (!eyeRtv) { ++aimFail; return false; }
    ID3D11RenderTargetView* rt = nullptr; ID3D11DepthStencilView* ds = nullptr; ctx->OMGetRenderTargets(1, &rt, &ds);
    D3D11_VIEWPORT vo{}; UINT nv = 1; ctx->RSGetViewports(&nv, &vo);
    const bool drawn = marker_card_draw(ctx, n, A, eyeRtv, vo);
    ctx->OMSetRenderTargets(1, &rt, ds); ctx->RSSetViewports(1, &vo); if (rt) rt->Release(); if (ds) ds->Release();
    if (!drawn) { ++aimFail; return false; }
    ++aimDrawn; return true;
}
bool aim_seen_impl(unsigned ms) { return GetTickCount64() - aimSeenMs.load(std::memory_order_relaxed) < ms; }
bool marker_draw(ID3D11DeviceContext* ctx, unsigned n) {
    if (aim_piece(ctx, n)) return true;   // AIMMARK
    t_mkWhy = 1;
    if (!markerEyes.load(std::memory_order_relaxed)) { t_mkWhy = 2; return false; }
    if (!bvr::ac4::hud::ui_bound() && !(mkOutside.load(std::memory_order_relaxed) && on_sheet(ctx))) { t_mkWhy = 3; return false; }   // MKOUTSIDE
    const int eye = ::bvr::aa::native::render_eye(); const bool menu = ::bvr::aa::native::menu_now();
    const bool hold = mkHold.load(std::memory_order_relaxed) && ::bvr::aa::native::pairs_per_second() > 0;
    if (!hold && (eye == 0 || menu)) { t_mkWhy = 4; return false; }
    float an[64][5]; int na = ::bvr::aa::native::marker_anchors(an, 64);   /* 2026-11-25: was 16 - crowds lost markers to the flat HUD */
    const ULONGLONG now = GetTickCount64(); bool fromCache = false;
    if (na > 0) { memcpy(mkCache, an, sizeof(float) * 5 * na); mkCacheN = na; mkCacheTick = now; }
    else if (hold && mkCacheN > 0 && now - mkCacheTick < ULONGLONG(mkHoldMs.load())) { memcpy(an, mkCache, sizeof(float) * 5 * mkCacheN); na = mkCacheN; fromCache = true; ++mkHeldAnchors; }
    else { ++mkNoAnchor; t_mkWhy = 5; return false; }   /* MKSTALE: UI pieces while no fresh anchor */
    float c0[184]{}; ID3D11Buffer* b0 = nullptr; ctx->VSGetConstantBuffers(0, 1, &b0); const unsigned got = b0 ? bvr::frame_inspector::cb_shadow(b0, c0, sizeof c0) : 0; if (b0) b0->Release();
    if (got < 720) { ++mkNoShadow; t_mkWhy = 6; return false; }
    float v[4][3]{}; if (ui_vertices(ctx, v) != 4) { ++mkNoVerts; t_mkWhy = 7; return false; }
    ++mkPieces;
    const float* m = c0 + 164; float lo[2] = {9, 9}, hi[2] = {-9, -9};
    int sane = 0; const bool badBoxFix = mkBadBox.load(std::memory_order_relaxed);
    for (int i = 0; i < 4; ++i) { const float cw = m[12] * v[i][0] + m[13] * v[i][1] + m[14] * v[i][2] + m[15]; if (std::fabs(cw) < 1e-6f) { t_mkWhy = 8; return false; }
        const float x = (m[0] * v[i][0] + m[1] * v[i][1] + m[2] * v[i][2] + m[3]) / cw, y = (m[4] * v[i][0] + m[5] * v[i][1] + m[6] * v[i][2] + m[7]) / cw;
        // MKBADBOX (2026-11-30, LOOTMK-5 loot 5: JJ saw a dot flash flat while looting): a loot progress piece (ps B469ADA4) came with two
        // corners at x = +-3.8e34 -> "too big" -> left on the flat HUD for 2 frames. Corners off the stage by > 4 are ignored for the box.
        if (badBoxFix && !(std::fabs(x) < 4.f && std::fabs(y) < 4.f)) continue;
        ++sane; lo[0] = std::fmin(lo[0], x); lo[1] = std::fmin(lo[1], y); hi[0] = std::fmax(hi[0], x); hi[1] = std::fmax(hi[1], y); }
    if (sane == 0) { ++mkBadBoxes; t_mkWhy = 9; return false; }
    if (sane < 4) ++mkBadBoxes;
    const float cx = (lo[0] + hi[0]) * .5f, cy = (lo[1] + hi[1]) * .5f;
    const uint32_t mph = cur_ph(ctx); void* mtex = nullptr; { ID3D11ShaderResourceView* sv = nullptr; ctx->PSGetShaderResources(0, 1, &sv); if (sv) { ID3D11Resource* r = nullptr; sv->GetResource(&r); mtex = r; if (r) r->Release(); sv->Release(); } }
    // MKRING (2026-11-30, JJ: no talking while playing): every UI piece of the last ~2 s goes into a ring, saved with each panel capture
    // (captures\C_*\hud_pieces.txt). MKGROUP: a piece that is NOT matched itself but overlaps a piece moved in this eye frame goes with that
    // piece's anchor (`aa fx mkgroup on|off`, ini MarkerGroup). MKBIG: the size limit for marker parts (`aa fx mkbig <w> <h>`, ini, default .3 .4).
    const uint64_t frameKey = (uint64_t(::bvr::aa::native::completed_pairs()) << 2) | unsigned(eye + 1);
    mk_frame(eye); const int uiIdx = mkUiIdx++;
    auto ring = [&](int reason, int anchor) { MkRec& r = mkRing[mkRingPos++ % kMkRing]; r = {now, mph, mtex, cx, cy, hi[0] - lo[0], hi[1] - lo[1], reason, anchor, eye}; };
    int best = -1; bool viaGroup = false; const float* A = nullptr; float ga[5]{};
    const bool big = hi[0] - lo[0] > mkBigW || hi[1] - lo[1] > mkBigH;
    if (big && !mkGroup.load()) { ring(1, -1); return false; }
    // The HUD's fixed corners (minimap + its icons, health, button prompts, weapon) stay on the panel even if an anchor lies there.
    if ((cx < -.5f && cy < -.15f) || (cx < -.4f && cy > .7f) || (cx > .6f && cy > .5f) || (cx > .6f && cy < -.6f)) { ring(2, -1); return false; }
    // LOOTMK (2026-11-30, JJ: the loot amount floats above Edward's head in 3D while its dark background strips stay on the flat HUD):
    // `aa fx mklog N` logs the next N UI pieces near an anchor (shader, texture, centre, size, matched anchor, dy); `aa fx mkexclude ps <hex>`
    // / `tex <hex>` / `off` keeps pieces with that pixel shader / slot-0 texture on the HUD (never moved into the eyes).
    for (int i = 0; i < 4; ++i) if ((mkExPs[i].load() && mkExPs[i].load() == mph) || (mkExTex[i].load() && mkExTex[i].load() == uintptr_t(mtex))) { ++mkExcluded; ring(3, -1); return false; }
    float bestD = 9;
    // MKEXPECT (2026-11-30 23:5x, JJ: green + blue markers on two characters; when the characters line up on screen one marker jumps to the
    // other's spot, flickering as the character sways). Census re/census_jump.txt: each marker is its own draw, centred a FIXED 0.053-0.054
    // stage units above its own anchor at every distance; the lower marker was nearer the OTHER anchor (0.042) by the plain distance. Score
    // anchors by the distance from that expected spot (dy - mkExpectDy) - the reach window itself is unchanged. `aa fx mkexpect <dy>` (0 = old).
    const float eDy = mkExpectDy;
    if (!big) for (int i = 0; i < na; ++i) { const float dx = std::fabs(cx - an[i][3]), dy = cy - an[i][4];
        const float d = dx + std::fabs(dy - eDy);
        if (dx < mkReachX && dy < mkUp && dy > -mkDown && d < bestD) { bestD = d; best = i; } }
    {   // MKSTICK: only marker icons (ring quad ~0.025 x 0.044), only when another anchor scores nearly as well
        const bool icon = mph == 0x6103591Du && hi[0] - lo[0] < .05f && hi[1] - lo[1] < .08f; const int ord = icon ? mkIconOrd++ : -1; const int pe = std::clamp(eye + 1, 0, 2);
        if (icon && best >= 0 && ord < 8 && mkStickMargin > 0.f) {
            MkStick& st = mkStickMem[pe][ord];
            if (now - st.ms < 600) { int pick = best; float bw = 1e30f;
                for (int i = 0; i < na; ++i) { const float dx = std::fabs(cx - an[i][3]), dy = cy - an[i][4]; const float d = dx + std::fabs(dy - eDy);
                    if (!(dx < mkReachX && dy < mkUp && dy > -mkDown) || d > bestD + mkStickMargin) continue;
                    const float ex = an[i][0] - st.w[0], ey = an[i][1] - st.w[1], ez = an[i][2] - st.w[2], wd = ex * ex + ey * ey + ez * ez; if (wd < bw) { bw = wd; pick = i; } }
                if (pick != best) { ++mkStickUsed; best = pick; } }
            memcpy(st.w, an[best], sizeof st.w); st.ms = now; } }
    // MKBEST (2026-12-05, JJ: two stacked skinning popups - "first banner fine, the banner under it was not"): a banner is drawn BEFORE
    // its own text, so the first overlap in this frame was the UPPER popup's text (+ MKGROUPNEAR) and the previous-frame list (its own
    // text) was never asked. Now both lists are candidates: a piece whose centre lies inside this one wins, else the smallest gap.
    // `aa fx mkbest on|off` (default on; off = the old first-match order).
    if (best < 0 && mkGroup.load(std::memory_order_relaxed)) { const int pe = std::clamp(eye + 1, 0, 2); const MkBox* bq = nullptr; bool bPrev = false; float bScore = 1e30f;
        for (int L2 = 0; L2 < 2; ++L2) { const MkBox* list = L2 == 0 ? mkMoved : mkPrev[pe]; const int nL = L2 == 0 ? mkMovedN : mkPrevN[pe];
            for (int k = 0; k < nL; ++k) { const MkBox& q = list[k]; const float gN = mkGroupNear; if (!(lo[0] < q.x1 + gN && hi[0] > q.x0 - gN && lo[1] < q.y1 + gN && hi[1] > q.y0 - gN)) continue;
                // only pieces of a similar size join (loot background 0.26x0.29 over a 0.10x0.23 marker = 3.3x); a 0.95-wide banner never does
                const float pa = (hi[0] - lo[0]) * (hi[1] - lo[1]), qa = (q.x1 - q.x0) * (q.y1 - q.y0);
                if (hi[0] - lo[0] > mkGroupMaxW || pa > mkGroupMaxArea * qa) { ++mkGroupTooBig; continue; }
                const float qcx = (q.x0 + q.x1) * .5f, qcy = (q.y0 + q.y1) * .5f; const bool inside = qcx > lo[0] && qcx < hi[0] && qcy > lo[1] && qcy < hi[1];
                const float gx = std::fmax(0.f, std::fmax(q.x0 - hi[0], lo[0] - q.x1)), gy = std::fmax(0.f, std::fmax(q.y0 - hi[1], lo[1] - q.y1));
                const float sc = mkBest.load() ? (inside ? -1.f + std::fabs(qcy - (lo[1] + hi[1]) * .5f) : gx + gy) + (L2 ? 1e-4f : 0.f) : float(L2 * 1000 + k);
                if (sc < bScore) { bScore = sc; bq = &q; bPrev = L2 == 1; } } }
        if (bq) { best = bPrev ? 0 : bq->anchor; viaGroup = true; ++mkGrouped; if (bPrev) ++mkGroupedPrev; memcpy(ga, bq->a, sizeof ga); A = ga; } }
    // MKPIN (2026-11-30, JJ: the blue marker over the other character "is detached and on the 2D sheet and sometimes it will reattach if you
    // spin around"): when the character is outside the GAME's narrow view, the game pins his marker to its stage edge (x +-0.83, SPINCAP
    // C_20261130_0155*) - no anchor near it (no-target), while the VR view still shows him. A small piece at the stage edge with no target
    // takes the anchor no moved piece uses whose stage direction matches its own, drawn just above that point; behind the eye = stays flat.
    // `aa fx mkpin on|off` (ini MarkerPin), `aa fx mkpinat <edge> <dy> <maxangle>`.
    bool pinned = false;
    if (best < 0 && !big && mkPin.load(std::memory_order_relaxed) && hi[0] - lo[0] < .1f && hi[1] - lo[1] < .1f &&
        (std::fabs(cx) > mkPinEdge || std::fabs(cy) > mkPinEdge) && !(cx < -.55f && cy > .4f)) {
        // MKPIN v2: candidates = anchors the game called OFF screen, in this eye's view (|ndc| < 1.1), >= mkPinMinD away, whose EYE direction
        // matches the pinned piece's stage direction within mkPinAng
        float off[32][5]; const int no = ::bvr::aa::native::marker_anchors_off(off, 32);
        const float pa = std::atan2(cy, cx); int pick = -1; float bestAng = mkPinAng, pb[2]{}, pd = 0;
        for (int i = 0; i < no; ++i) { float b2[2], d = 0;
            if (!::bvr::aa::native::eye_ndc(off[i], b2, nullptr, nullptr, &d) || d < mkPinMinD || std::fabs(b2[0]) > 1.1f || std::fabs(b2[1]) > 1.1f) continue;
            float g = std::fabs(std::atan2(b2[1], b2[0]) - pa); if (g > 3.14159265f) g = 6.2831853f - g;
            if (g < bestAng) { bestAng = g; pick = i; pb[0] = b2[0]; pb[1] = b2[1]; pd = d; } }
        if (mkPinLog.load(std::memory_order_relaxed) > 0 && mkPinLog.fetch_sub(1) > 0)
            BVR_LOG("[ac4 mkpin] piece ps %08X at %.3f,%.3f: %d off-screen anchors -> %s (world %.1f %.1f %.1f, dist %.1f, eye ndc %.2f,%.2f, layer ndc %.2f,%.2f, angle %.2f)",
                mph, cx, cy, no, pick >= 0 ? "PINNED" : "none", pick >= 0 ? off[pick][0] : 0.f, pick >= 0 ? off[pick][1] : 0.f, pick >= 0 ? off[pick][2] : 0.f, pd, pb[0], pb[1],
                pick >= 0 ? off[pick][3] : 0.f, pick >= 0 ? off[pick][4] : 0.f, pick >= 0 ? bestAng : 0.f);
        if (pick >= 0) { memcpy(ga, off[pick], sizeof ga); ga[3] = cx; ga[4] = cy - mkPinDy; A = ga; best = 0; viaGroup = true; pinned = true; ++mkPinned; }
        else {   // MKPINLAST: the last world point this kind of piece was MOVED to, if recent (`aa fx mkpinlast <ms>`, 0 = off)
            const int lm = mkPinLastMs.load(); const uint64_t k = pin_key(mph, mtex, hi[0] - lo[0], hi[1] - lo[1]); const PinLast* L = nullptr;
            if (lm > 0) for (auto& e : mkPinLast) if (e.key == k && now - e.ms < ULONGLONG(lm)) { L = &e; break; }
            float b3[2]; if (L && ::bvr::aa::native::eye_ndc(L->a, b3, nullptr, nullptr)) { memcpy(ga, L->a, sizeof ga); ga[3] = cx; ga[4] = cy - mkPinDy; A = ga; best = 0; viaGroup = true; pinned = true; ++mkPinFromLast; }
            else ++mkPinNone; } }
    if (best >= na && !A) best = -1;
    if (best >= 0 && !A) A = an[best];
    // MKLABEL v2 (2026-12-01 00:1x, JJ: "the dots are now not snapping to each other, but the word reach is snapping to the other one"):
    // the label sits ~0.13 above its anchor, so the dot-height score (0.0435) rated both overlapping anchors alike. A text piece starting
    // just above a marker icon moved in this eye frame now rides THAT icon's anchor (world point) - or is hidden with `mklabel hide`.
    if (mph == 0x5A4943EEu)
        for (int k = 0; k < mkMovedN; ++k) { const MkBox& q = mkMoved[k]; if (!q.icon) continue;
            if (std::fabs(cx - (q.x0 + q.x1) * .5f) < .07f && lo[1] > q.y1 - .01f && lo[1] < q.y1 + .07f) {
                if (mkLabelHide.load(std::memory_order_relaxed)) { ++mkLabelsHidden; ring(3, -1); t_mkWhy = 22; return true; }
                best = q.anchor; memcpy(ga, q.a, sizeof ga); A = ga; viaGroup = true; ++mkLabelsFollowed; break; } }
    if (best >= 0 && !viaGroup && mkMovedN < 64) { MkBox& mb = mkMoved[mkMovedN++]; mb = {lo[0], lo[1], hi[0], hi[1], best, {}, uiIdx}; memcpy(mb.a, A, sizeof mb.a);
        mb.icon = mph == 0x6103591Du && hi[0] - lo[0] < .05f && hi[1] - lo[1] < .08f; }
    if (best >= 0 && !viaGroup && A && mkPinLastMs.load(std::memory_order_relaxed) > 0) { const uint64_t k = pin_key(mph, mtex, hi[0] - lo[0], hi[1] - lo[1]); PinLast* slotp = &mkPinLast[0];
        for (auto& e : mkPinLast) { if (e.key == k) { slotp = &e; break; } if (e.ms < slotp->ms) slotp = &e; }
        slotp->key = k; memcpy(slotp->a, A, sizeof slotp->a); slotp->ms = now; }
    ring(best >= 0 ? (pinned ? 8 : viaGroup ? 5 : 4) : (big ? 1 : 0), best);
    t_mkWhy = 20 + (best >= 0 ? 1 : 0);
    // MKAUTO v2 (2026-11-30): the loot popup is too short to press capture and its background overlaps nothing -> a FULL capture (eyes +
    // HUD sheet + hud_pieces.txt) 0.4 s after a text piece (ps 5A4943EE) is moved into 3D for the first time in 2 s (= a new popup such as
    // the loot amount; steady waypoint distances do not re-trigger). At most every 10 s; `aa fx mkauto on|off` (ini MarkerAutoCapture).
    if (best >= 0 && mph == 0x5A4943EEu) { if (now - mkTextMovedMs > 2000 && mkAuto.load() && now - mkAutoLast > 10000) { mkAutoDue = now + 400; mkAutoLast = now; uiTraceLeft = 900; bvr::frame_inspector::set_cb_shadow(true); BVR_LOG("[ac4 mkauto] new text moved into 3D at %.3f,%.3f - capture in 0.4 s + UI trace of the next 900 HUD draws", cx, cy); } mkTextMovedMs = now; }
    if (mkLog.load(std::memory_order_relaxed) > 0 && mkLog.fetch_sub(1) > 0)
        BVR_LOG("[ac4 mklog] piece ps %08X tex %p centre %.3f,%.3f size %.3fx%.3f n %u -> %s anchor %d (dy %.3f)", mph, mtex, cx, cy, hi[0] - lo[0], hi[1] - lo[1], n,
            best >= 0 ? "MOVED to" : "left on HUD, nearest", best, best >= 0 && A ? cy - A[4] : 0.f);
    if (best < 0) return false;
    ++mkMatched;
    if (eye == 0) { ++mkFlat; if (hold) ++mkDropped; return hold; }   // no eye frame: never onto the sheet while VR runs
    if (menu) { ++mkMenu; if (hold && !fromCache) { ++mkDropped; return true; } return false; }   // a one-frame menu flip with fresh anchors; real menus keep their pieces
    float b[2], sx = 1, sy = 1; if (!::bvr::aa::native::eye_ndc(A, b, &sx, &sy)) { ++mkBehind; return true; }
    ID3D11RenderTargetView* eyeRtv = bvr::ac4::hud::final_rtv(ctx); if (!eyeRtv) { ++mkNoRtv; if (hold) ++mkDropped; return hold; }
    ID3D11RenderTargetView* rt = nullptr; ID3D11DepthStencilView* ds = nullptr; ctx->OMGetRenderTargets(1, &rt, &ds);
    D3D11_VIEWPORT o{}; UINT nv = 1; ctx->RSGetViewports(&nv, &o);
    const float W = o.Width, H = o.Height, ax = A[3], ay = A[4];
    if (markerCard.load(std::memory_order_relaxed) && marker_card_draw(ctx, n, A, eyeRtv, o)) { ctx->OMSetRenderTargets(1, &rt, ds); if (rt) rt->Release(); if (ds) ds->Release(); ++mkDrawn; ++mkCard; return true; }
    D3D11_VIEWPORT q = o; q.Width = sx * W; q.Height = sy * H;
    q.TopLeftX = o.TopLeftX + (b[0] - ax * sx + 1 - sx) * .5f * W; q.TopLeftY = o.TopLeftY + (1 - sy - b[1] + ay * sy) * .5f * H;
    ctx->OMSetRenderTargets(1, &eyeRtv, nullptr); ctx->RSSetViewports(1, &q);
    bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev); start += t_subOff;
    if (indexed) ctx->DrawIndexed(n, start, basev); else ctx->Draw(n, start);
    ctx->OMSetRenderTargets(1, &rt, ds); ctx->RSSetViewports(1, &o);
    if (rt) rt->Release(); if (ds) ds->Release();
    ++mkDrawn; return true;
}
// MKSPLIT (2026-11-30, BLUEMK-3 trace re/bluemk3_flat_*.txt: the HUD BATCHES icons sharing an atlas into one draw - ps 6103591D draws of
// 12 / 18 / 30 / 36 / 72 indices onto the sheet; the matcher judged a whole draw by its FIRST quad, so the helper's blue dot riding in a
// batch led by a minimap / corner icon stayed flat, and which batch it rides in changes with the camera angle - JJ: "half of the rotation".
// VR_ESSENTIALS §6 "A Scaleform HUD BATCHES its pieces" (Sekiro / DS3). Each 6-index quad of a batched draw is matched on its own; when
// any quad goes into 3D, the others are re-issued onto the sheet one by one. `aa fx mksplit on|off` (ini MarkerSplit, default on).
std::atomic<bool> mkSplit{true}; std::atomic<unsigned> mkSplitDraws{}, mkSplitMoved{}; float mkSplitGap = .03f, mkSplitMax = .12f; std::atomic<unsigned> mkSplitBig{}, mkSplitNoBox{};
// MKSPLITMAX 0.12 (2026-11-30 23:48, census re/census_ring_pad.txt): the gamepad loot button's gold ring is 0.060 x 0.107 -> at 0.10 it was a
// BIG group left flat on the sheet while the B went into 3D. The tall rotating pieces this limit protects are 0.32-0.40. Ini MarkerSplitMax.
std::atomic<bool> mkSplitIcon{true}; std::atomic<unsigned> mkSplitIconCuts{};
bool marker_draw_split(ID3D11DeviceContext* ctx, unsigned n) {
    if (!mkSplit.load(std::memory_order_relaxed) || n <= 6 || n % 6 || n / 6 > 64 || !bvr::ac4::hud::ui_bound()) return marker_draw(ctx, n);
    // quad boxes (stage NDC) from the HUD transform; runs of NEIGHBOURING quads (gap < mkSplitGap: the glyphs of one label, an icon + its
    // frame) stay one group judged by its first quad, as before; only groups apart from each other are matched separately
    float c0[184]{}; ID3D11Buffer* b0 = nullptr; ctx->VSGetConstantBuffers(0, 1, &b0); const unsigned got = b0 ? bvr::frame_inspector::cb_shadow(b0, c0, sizeof c0) : 0; if (b0) b0->Release();
    if (got < 720) return marker_draw(ctx, n);
    const float* m = c0 + 164; const unsigned quads = n / 6; float bx[64][4];
    for (unsigned k = 0; k < quads; ++k) { t_subOff = 6 * k; float v[4][3]{}; if (ui_vertices(ctx, v) != 4) { t_subOff = 0; return marker_draw(ctx, n); }
        bx[k][0] = bx[k][1] = 9; bx[k][2] = bx[k][3] = -9;
        for (int i = 0; i < 4; ++i) { const float cw = m[12] * v[i][0] + m[13] * v[i][1] + m[14] * v[i][2] + m[15]; if (std::fabs(cw) < 1e-6f) continue;
            const float x = (m[0] * v[i][0] + m[1] * v[i][1] + m[2] * v[i][2] + m[3]) / cw, y = (m[4] * v[i][0] + m[5] * v[i][1] + m[6] * v[i][2] + m[7]) / cw;
            if (!(std::fabs(x) < 4.f && std::fabs(y) < 4.f)) continue;
            bx[k][0] = std::fmin(bx[k][0], x); bx[k][1] = std::fmin(bx[k][1], y); bx[k][2] = std::fmax(bx[k][2], x); bx[k][3] = std::fmax(bx[k][3], y); } }
    // MKSPLITICON (2026-11-30 23:5x, JJ: the green + blue markers ride one batch; turning so they come close on the stage, one jumps to
    // the other's 3D spot until they part = both fell into one neighbour group judged by its first quad). Atlas icons (stride 24: pos,
    // colour, uv) of one marker never repeat that marker's LEADING piece; the next marker's leading piece does -> start a new group there.
    // Text (stride 20) is exempt: labels repeat letters. Census re/census_ring_pad.txt: the loot button's 5 pieces repeat no leading uv.
    float uv[64][2]; bool hasUv[64]{};
    if (mkSplitIcon.load(std::memory_order_relaxed)) for (unsigned k = 0; k < quads; ++k) { t_subOff = 6 * k; unsigned char rv[4][32]{}; unsigned stride = 0;
        if (ui_vertices_raw(ctx, rv, &stride) == 4 && stride == 24) { float f[6]; memcpy(f, rv[0], 24); if (std::isfinite(f[4]) && std::isfinite(f[5])) { uv[k][0] = f[4]; uv[k][1] = f[5]; hasUv[k] = true; } } }
    t_subOff = 0;
    // MKSPLIT v3 (BLUEMK-5, JJ: the dot "duplicated" at some distances = a tube quad grouped with it and leading the group; with no grouping
    // "only half there" = the dot is a ring quad + a centre quad and the centre's vertex read can fail -> no box): a quad without a valid box
    // joins the group before it; a BIG quad (> mkSplitMax) is always a group of its own and never absorbs neighbours
    unsigned gs[64], gn[64]; int ng = 0; float u[4]{}; bool lastBig = false;
    for (unsigned k = 0; k < quads; ++k) {
        const bool valid = bx[k][2] >= bx[k][0] && bx[k][3] >= bx[k][1];
        const bool big = valid && (bx[k][2] - bx[k][0] > mkSplitMax || bx[k][3] - bx[k][1] > mkSplitMax);
        if (!valid) { ++mkSplitNoBox; if (ng > 0) { ++gn[ng - 1]; continue; } gs[ng] = k; gn[ng] = 1; ++ng; lastBig = false; u[0] = u[1] = 9; u[2] = u[3] = -9; continue; }
        if (big) { gs[ng] = k; gn[ng] = 1; ++ng; lastBig = true; memcpy(u, bx[k], sizeof u); continue; }
        const float g = mkSplitGap; bool near_ = ng > 0 && !lastBig && bx[k][0] < u[2] + g && bx[k][2] > u[0] - g && bx[k][1] < u[3] + g && bx[k][3] > u[1] - g;
        if (near_ && hasUv[k] && hasUv[gs[ng - 1]] && std::fabs(uv[k][0] - uv[gs[ng - 1]][0]) < 1e-4f && std::fabs(uv[k][1] - uv[gs[ng - 1]][1]) < 1e-4f) { near_ = false; ++mkSplitIconCuts; if (t_census) BVR_LOG("[ac4 census]   split: q%u repeats the leading icon of q%u -> new marker", k, gs[ng - 1]); }
        lastBig = false;
        if (near_) { ++gn[ng - 1]; u[0] = std::fmin(u[0], bx[k][0]); u[1] = std::fmin(u[1], bx[k][1]); u[2] = std::fmax(u[2], bx[k][2]); u[3] = std::fmax(u[3], bx[k][3]); }
        else { gs[ng] = k; gn[ng] = 1; ++ng; memcpy(u, bx[k], sizeof u); } }
    if (ng <= 1) { if (t_census) BVR_LOG("[ac4 census]   split: one group"); return marker_draw(ctx, n); }   // one group = one piece, the old behaviour
    bool took[64]{}; bool any = false;
    // MKSPLITMAX (BLUEMK-4, JJ: "some other HUD elements are now jumping to the character" = tall rotating atlas pieces 0.07x0.40 /
    // 0.16x0.32 that used to ride flat in corner-led batches): only marker-sized groups (first quad <= mkSplitMax) may go into 3D
    for (int g = 0; g < ng; ++g) { const float* q = bx[gs[g]]; if (q[2] - q[0] > mkSplitMax || q[3] - q[1] > mkSplitMax) { took[g] = false; ++mkSplitBig; if (t_census) BVR_LOG("[ac4 census]   split group q%u..q%u BIG -> sheet", gs[g], gs[g] + gn[g] - 1); continue; }
        t_subOff = 6 * gs[g]; took[g] = marker_draw(ctx, 6 * gn[g]); any |= took[g]; if (t_census) BVR_LOG("[ac4 census]   split group q%u..q%u -> %s (exit %d)", gs[g], gs[g] + gn[g] - 1, took[g] ? "3D" : "sheet", t_mkWhy); }
    t_subOff = 0; ++mkSplitDraws;
    if (!any) return false;   // nothing went into 3D: the game's own draw puts the whole batch on the sheet
    ++mkSplitMoved;
    bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
    { bvr::frame_inspector::ScopedSuppress sup;
      for (int g = 0; g < ng; ++g) if (!took[g]) { if (indexed) ctx->DrawIndexed(6 * gn[g], start + 6 * gs[g], basev); else ctx->Draw(6 * gn[g], start + 6 * gs[g]); } }
    return true;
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
    BVR_LOG("[ac4 cbprobe] vs %08X eye %d more | clip %s | world %s %s %s %s | invview %s %s %s %s", h, ::bvr::aa::native::render_eye(), row(18).c_str(), row(49).c_str(), row(50).c_str(), row(51).c_str(), row(52).c_str(), row(19).c_str(), row(20).c_str(), row(21).c_str(), row(22).c_str());   // REFLLENS: g_ClipPlane c18, g_World c49-52, g_InverseView c19-22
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
    bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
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
    bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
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
        bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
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
    bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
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
// LOOTMK-4 (2026-11-30): the loot strip never reaches marker_draw. MKFIRST (`aa fx mkfirst on|off`, ini MarkerFirst): marker matching runs
// right after the UI trace, before the map / menu / cursor handlers. SHEETWATCH (`aa fx sheetwatch on|off`): any draw onto the HUD sheet
// texture while the HUD step is NOT active is logged once per pixel shader.
std::atomic<bool> mkFirst{false}, sheetWatch{true}, mkOutside{false}; std::unordered_map<uint32_t, bool> sheetSeen; std::atomic<unsigned> sheetOutside{};
bool on_sheet(ID3D11DeviceContext* ctx) { ID3D11Texture2D* sh = bvr::ac4::hud::sheet_texture(); if (!sh) return false; ID3D11RenderTargetView* rt = nullptr; ctx->OMGetRenderTargets(1, &rt, nullptr); if (!rt) return false;
    ID3D11Resource* r = nullptr; rt->GetResource(&r); rt->Release(); const bool hit = r == sh; if (r) r->Release(); return hit; }
void sheet_watch(ID3D11DeviceContext* ctx) {
    if (!sheetWatch.load(std::memory_order_relaxed) || bvr::ac4::hud::ui_bound()) return;
    ID3D11Texture2D* sh = bvr::ac4::hud::sheet_texture(); if (!sh) return;
    ID3D11RenderTargetView* rt = nullptr; ctx->OMGetRenderTargets(1, &rt, nullptr); if (!rt) return;
    ID3D11Resource* r = nullptr; rt->GetResource(&r); rt->Release(); const bool hit = r == sh; if (r) r->Release(); if (!hit) return;
    ++sheetOutside; const uint32_t ph = cur_ph(ctx); if (sheetSeen[ph]) return; sheetSeen[ph] = true;
    BVR_LOG("[ac4 sheetwatch] draw onto the HUD sheet OUTSIDE the HUD step: ps %08X vs %08X (eye %d)", ph, cur_vh(ctx), ::bvr::aa::native::render_eye());
}
// MKWHY (2026-11-30, BLUEMK-2: the helper's blue dot is drawn flat at stage (0, 0.14) every frame, seen by uitrace, but never in the piece
// record and no reject counter grows): `aa fx mkwhy <x0> <y0> <x1> <y1> <N>` logs, for the next N UI draws whose centre lies in that stage
// box, which handler took the draw or where marker_draw left it.
std::atomic<int> mkWhyLeft{0}; float mkWhyBox[4]{};
const char* mk_why_name(int w) { switch (w) { case 0: return "marker_draw NOT called"; case 1: return "entered, no exit code"; case 2: return "markers off"; case 3: return "HUD sheet not bound";
    case 4: return "no eye frame / menu"; case 5: return "no anchor"; case 6: return "no cb shadow"; case 7: return "no vertices"; case 8: return "w = 0"; case 9: return "bad box";
    case 20: return "recorded, left"; case 21: return "recorded, MOVED"; case 22: return "marker label HIDDEN (MKLABEL)"; default: return "?"; } }
bool mk_why_in_box(ID3D11DeviceContext* ctx, float* ocx, float* ocy) {
    float c0[184]{}; ID3D11Buffer* b0 = nullptr; ctx->VSGetConstantBuffers(0, 1, &b0); const unsigned got = b0 ? bvr::frame_inspector::cb_shadow(b0, c0, sizeof c0) : 0; if (b0) b0->Release();
    if (got < 720) return false; float v[4][3]{}; if (ui_vertices(ctx, v) != 4) return false; const float* m = c0 + 164; float sx = 0, sy = 0;
    for (int i = 0; i < 4; ++i) { const float cw = m[12] * v[i][0] + m[13] * v[i][1] + m[14] * v[i][2] + m[15]; if (std::fabs(cw) < 1e-6f) return false;
        sx += (m[0] * v[i][0] + m[1] * v[i][1] + m[2] * v[i][2] + m[3]) / cw * .25f; sy += (m[4] * v[i][0] + m[5] * v[i][1] + m[6] * v[i][2] + m[7]) / cw * .25f; }
    *ocx = sx; *ocy = sy; return sx > mkWhyBox[0] && sx < mkWhyBox[2] && sy > mkWhyBox[1] && sy < mkWhyBox[3]; }
// HUDCENSUS (2026-11-30, BLUEMK-7 - JJ: "band-aids ... whack-a-mole"; memory scaleform-batched-hud-markers: census FIRST). `aa fx hudcensus N`:
// the next N UI draws (all kinds) are logged before any handler: draw no., eye, ps/vs, slot-0 texture, count, stride, then EVERY quad: stage
// box (from the HUD transform) + the raw floats after the position of its 4 vertices (UV / colour, decoded offline); after the handlers the
// outcome (taken by the mod / drawn by the game) and, for MKSPLIT, every group's decision. Anchors of the frame are logged at the start.
std::atomic<int> censusLeft{0}; std::atomic<unsigned> censusNo{}; thread_local bool t_census = false;
void census_pre(ID3D11DeviceContext* ctx, unsigned n, bool instanced) {
    t_census = false;
    if (censusLeft.load(std::memory_order_relaxed) <= 0 || !bvr::ac4::hud::ui_bound()) return;
    if (censusLeft.fetch_sub(1) <= 0) return;
    t_census = true; const unsigned no = censusNo++;
    if (no == 0) { float an[64][5]; const int na = ::bvr::aa::native::marker_anchors(an, 64);
        BVR_LOG("[ac4 census] START anchors %d", na); for (int i = 0; i < na; ++i) BVR_LOG("[ac4 census] anchor %d world %.2f %.2f %.2f stage %.3f %.3f", i, an[i][0], an[i][1], an[i][2], an[i][3], an[i][4]); }
    ID3D11ShaderResourceView* sv = nullptr; ctx->PSGetShaderResources(0, 1, &sv); void* tex = nullptr; if (sv) { ID3D11Resource* r = nullptr; sv->GetResource(&r); tex = r; if (r) r->Release(); sv->Release(); }
    bool indexed = false; unsigned start = 0; int basev = 0; fx_draw_args(&indexed, &start, &basev);
    BVR_LOG("[ac4 census] D%u eye %d pairs %u vs %08X ps %08X tex %p n %u %s%s start %u", no, ::bvr::aa::native::render_eye(), ::bvr::aa::native::completed_pairs(), cur_vh(ctx), cur_ph(ctx), tex, n, indexed ? "idx" : "plain", instanced ? " INSTANCED" : "", start);
    if (instanced) return;
    float c0[184]{}; ID3D11Buffer* b0 = nullptr; ctx->VSGetConstantBuffers(0, 1, &b0); const unsigned got = b0 ? bvr::frame_inspector::cb_shadow(b0, c0, sizeof c0) : 0; if (b0) b0->Release();
    if (got < 720) { BVR_LOG("[ac4 census]   no cb shadow"); return; }
    const float* m = c0 + 164; const unsigned quads = n % 6 == 0 ? n / 6 : 1;
    for (unsigned k = 0; k < quads && k < 64; ++k) { t_subOff = n % 6 == 0 ? 6 * k : 0;
        unsigned char rv[4][32]{}; unsigned stride = 0; const int r = ui_vertices_raw(ctx, rv, &stride);
        if (r != 4) { BVR_LOG("[ac4 census]   q%u read failed %d", k, r); continue; }
        float lo[2] = {9, 9}, hi[2] = {-9, -9}; char ex[200]; int e = 0;
        for (int i = 0; i < 4; ++i) { float v[8]{}; memcpy(v, rv[i], std::min<unsigned>(stride, 32));
            const float cw = m[12] * v[0] + m[13] * v[1] + m[14] * v[2] + m[15]; if (std::fabs(cw) < 1e-6f) continue;
            const float x = (m[0] * v[0] + m[1] * v[1] + m[2] * v[2] + m[3]) / cw, y = (m[4] * v[0] + m[5] * v[1] + m[6] * v[2] + m[7]) / cw;
            lo[0] = std::fmin(lo[0], x); lo[1] = std::fmin(lo[1], y); hi[0] = std::fmax(hi[0], x); hi[1] = std::fmax(hi[1], y);
            if (i == 0 || i == 2) { e += sprintf_s(ex + e, sizeof ex - e, " v%d[", i); for (unsigned j = 3; j < stride / 4 && j < 8; ++j) e += sprintf_s(ex + e, sizeof ex - e, "%s%.4g", j > 3 ? "," : "", v[j]); e += sprintf_s(ex + e, sizeof ex - e, "]"); } }
        BVR_LOG("[ac4 census]   q%u box %.3f,%.3f - %.3f,%.3f (c %.3f,%.3f w %.3f h %.3f) stride %u%s", k, lo[0], lo[1], hi[0], hi[1], (lo[0] + hi[0]) * .5f, (lo[1] + hi[1]) * .5f, hi[0] - lo[0], hi[1] - lo[1], stride, ex); }
    t_subOff = 0;
}
void census_post(bool taken) { if (t_census) { BVR_LOG("[ac4 census]   -> %s (marker_draw exit %d)", taken ? "TAKEN by the mod (not drawn by the game)" : "drawn by the GAME onto its target", t_mkWhy); t_census = false; } }
bool draw_skip_inner(ID3D11DeviceContext* ctx, unsigned n) { ::bvr::acb::perf::d3d_call(); refl_vp(ctx); refl_sharp(ctx); if (bvr::ac4::occ::query_open()) bvr::ac4::occ::on_draw(n, cur_ph(ctx), cur_vh(ctx)); mvwatch_draw(ctx, n); mvblock_draw(ctx, n); bvr::ac4::hud::note_ui_draw(); menu_draw(ctx); count_menu_text(ctx); if (census.load(std::memory_order_relaxed)) census_draw(ctx, n); if (drop(ctx)) return true; eagle_fix(ctx, n); draw_cache_dirty(); twin_bind(ctx); light_fixup(ctx); cb_probe(ctx); trace_draw(ctx, n); ui_trace(ctx, n); sheet_watch(ctx); float wx = 0, wy = 0; const bool why = mkWhyLeft.load(std::memory_order_relaxed) > 0 && bvr::ac4::hud::ui_bound() && mk_why_in_box(ctx, &wx, &wy); t_mkWhy = 0; auto whylog = [&](const char* by) { if (why && mkWhyLeft.fetch_sub(1) > 0) BVR_LOG("[ac4 mkwhy] eye %d ps %08X at %.3f,%.3f n %u: %s (marker_draw: %s)", ::bvr::aa::native::render_eye(), cur_ph(ctx), wx, wy, n, by, mk_why_name(t_mkWhy)); }; if (mkFirst.load(std::memory_order_relaxed) && marker_draw_split(ctx, n)) { whylog("drawn by marker_draw"); return true; } if (map_fog(ctx, n)) { whylog("taken by map_fog"); return true; } if (map_edges(ctx, n)) { whylog("taken by map_edges"); return true; } if (cursor_skip(ctx, n)) { whylog("taken by cursor_skip"); return true; } if (menu_loose(ctx, n)) { whylog("taken by menu_loose"); return true; } if (menu_clip(ctx, n)) { whylog("taken by menu_clip"); return true; } t1_track(ctx); if (redz_draw(ctx, n)) { whylog("taken by redz_draw"); return true; } if (tagbias_draw(ctx, n)) { whylog("taken by tagbias_draw"); return true; } if (tagbones_draw(ctx, n)) { whylog("taken by tagbones_draw"); return true; } if (tagkeep_draw(ctx, n)) { whylog("taken by tagkeep_draw"); return true; } if (shellmv_draw(ctx, n)) { whylog("taken by shellmv_draw"); return true; } if (tagmark_draw(ctx, n)) { whylog("taken by tagmark_draw"); return true; } if (tagdepth_draw(ctx, n)) { whylog("taken by tagdepth_draw"); return true; } if (mvkeep_draw(ctx, n)) { whylog("taken by mvkeep_draw"); return true; } if (tag_tint(ctx, n)) { whylog("taken by tag_tint"); return true; } if (matcap_draw(ctx, n)) { whylog("taken by matcap_draw"); return true; } if (!mkFirst.load(std::memory_order_relaxed) && marker_draw_split(ctx, n)) { whylog("drawn by marker_draw"); return true; } if (godrays_draw(ctx, n)) { whylog("taken by godrays_draw"); return true; } if (tag_dejitter(ctx, n)) { whylog("taken by tag_dejitter"); return true; } if (objmv_draw(ctx, n)) { whylog("taken by objmv_draw"); return true; } if (n > 6) objmv_mask(ctx); whylog("drawn to the sheet"); bvr::ac4::hud::pre_draw(ctx); return false; }
bool draw_skip(ID3D11DeviceContext* ctx, unsigned n) { ArgsLock argsLock; draw_cache_begin(); census_pre(ctx, n, false); const bool r = draw_skip_inner(ctx, n); census_post(r); draw_cache_end(); return r; }
bool draw_indexed_skip_inner(ID3D11DeviceContext* ctx, unsigned n) { ::bvr::acb::perf::d3d_call(); refl_vp(ctx); refl_sharp(ctx); if (bvr::ac4::occ::query_open()) bvr::ac4::occ::on_draw(n, cur_ph(ctx), cur_vh(ctx)); mvwatch_draw(ctx, n); mvblock_draw(ctx, n); bvr::ac4::hud::note_ui_draw(); menu_draw(ctx); count_menu_text(ctx); if (census.load(std::memory_order_relaxed)) census_draw(ctx, n); if (drop(ctx)) return true; eagle_fix(ctx, n); draw_cache_dirty(); twin_bind(ctx); light_fixup(ctx); cb_probe(ctx); trace_draw(ctx, n); ui_trace(ctx, n); sheet_watch(ctx); float wx = 0, wy = 0; const bool why = mkWhyLeft.load(std::memory_order_relaxed) > 0 && bvr::ac4::hud::ui_bound() && mk_why_in_box(ctx, &wx, &wy); t_mkWhy = 0; auto whylog = [&](const char* by) { if (why && mkWhyLeft.fetch_sub(1) > 0) BVR_LOG("[ac4 mkwhy] eye %d ps %08X at %.3f,%.3f n %u: %s (marker_draw: %s)", ::bvr::aa::native::render_eye(), cur_ph(ctx), wx, wy, n, by, mk_why_name(t_mkWhy)); }; if (mkFirst.load(std::memory_order_relaxed) && marker_draw_split(ctx, n)) { whylog("drawn by marker_draw"); return true; } if (map_fog(ctx, n)) { whylog("taken by map_fog"); return true; } if (map_edges(ctx, n)) { whylog("taken by map_edges"); return true; } if (cursor_skip(ctx, n)) { whylog("taken by cursor_skip"); return true; } if (menu_loose(ctx, n)) { whylog("taken by menu_loose"); return true; } if (menu_clip(ctx, n)) { whylog("taken by menu_clip"); return true; } t1_track(ctx); if (redz_draw(ctx, n)) { whylog("taken by redz_draw"); return true; } if (tagbias_draw(ctx, n)) { whylog("taken by tagbias_draw"); return true; } if (tagbones_draw(ctx, n)) { whylog("taken by tagbones_draw"); return true; } if (tagkeep_draw(ctx, n)) { whylog("taken by tagkeep_draw"); return true; } if (shellmv_draw(ctx, n)) { whylog("taken by shellmv_draw"); return true; } if (tagmark_draw(ctx, n)) { whylog("taken by tagmark_draw"); return true; } if (tagdepth_draw(ctx, n)) { whylog("taken by tagdepth_draw"); return true; } if (mvkeep_draw(ctx, n)) { whylog("taken by mvkeep_draw"); return true; } if (tag_tint(ctx, n)) { whylog("taken by tag_tint"); return true; } if (matcap_draw(ctx, n)) { whylog("taken by matcap_draw"); return true; } if (!mkFirst.load(std::memory_order_relaxed) && marker_draw_split(ctx, n)) { whylog("drawn by marker_draw"); return true; } if (godrays_draw(ctx, n)) { whylog("taken by godrays_draw"); return true; } if (tag_dejitter(ctx, n)) { whylog("taken by tag_dejitter"); return true; } if (objmv_draw(ctx, n)) { whylog("taken by objmv_draw"); return true; } if (n > 6) objmv_mask(ctx); whylog("drawn to the sheet"); bvr::ac4::hud::pre_draw(ctx); return false; }
bool draw_indexed_skip(ID3D11DeviceContext* ctx, unsigned n) { ArgsLock argsLock; draw_cache_begin(); census_pre(ctx, n, false); const bool r = draw_indexed_skip_inner(ctx, n); census_post(r); draw_cache_end(); return r; }
} // namespace

unsigned take_menu_text_draws() { return menuTextDraws.exchange(0, std::memory_order_relaxed); }
bool aim_seen(unsigned ms) { return aim_seen_impl(ms); }   // AIMMARK / HEADAIM
bool auto_capture_due() { if (!mkAutoDue || GetTickCount64() < mkAutoDue) return false; mkAutoDue = 0; return true; }   // MKAUTO v2
void dump_hud_pieces(const wchar_t* dir) { dump_hud_pieces_impl(dir); }
bool redz_dlss_depth(ID3D11DeviceContext* ctx, ID3D11Texture2D* dst) {   // REDZ 2: DLSS's depth copy <- the corrected depth of this eye frame
    if (redZ.load(std::memory_order_relaxed) < 2 || !dst) return false; const int eye = ::bvr::aa::native::render_eye() > 0 ? 1 : 0; RedZ& z = redz[eye];
    if (!z.fixReady || !z.fix || GetTickCount64() - z.fixMs > 100) return false; D3D11_TEXTURE2D_DESC a{}, b{}; dst->GetDesc(&a); z.fix->GetDesc(&b); if (a.Width != b.Width || a.Height != b.Height || a.Format != b.Format) return false;
    ctx->CopyResource(dst, z.fix); return true; }
bool tag_jitter_hold() { return tagJit.load(std::memory_order_relaxed) == 2 && GetTickCount64() - tagSeenMs.load(std::memory_order_relaxed) < 500; }   // TAGJIT mode 2
unsigned take_menu_panel_draws() { return menuPanelDraws.exchange(0, std::memory_order_relaxed); }
int objmv_mode() { return objMv.load(std::memory_order_relaxed); }
int objmv_gate() { return objMvGate.load(std::memory_order_relaxed); }
int objmv_dilate() { return objMvDilate.load(std::memory_order_relaxed); }   // OBJDILATE
ID3D11ShaderResourceView* objmv_srv(int eye) {   // OBJMV: this eye's object motion (NDC, cur - prev) if written in the last 250 ms
    if (eye < 0 || eye > 1 || objMv.load(std::memory_order_relaxed) <= 0) return nullptr;
    const ObjEye& e = objEye[eye]; return e.objSrv && GetTickCount64() - e.writtenMs < 250 ? e.objSrv : nullptr; }
bool install() {
    swprintf_s(settings, L"%s\\ac4vr.ini", log::data_dir());
    for (int k = 0; k < kKinds; ++k) removeKind[k] = GetPrivateProfileIntW(L"AC4VR", kKey[k], 1, settings) != 0;
    markerEyes = GetPrivateProfileIntW(L"AC4VR", L"MarkerEyes", 1, settings) != 0; menuParticlesOff = GetPrivateProfileIntW(L"AC4VR", L"MenuParticlesOff", 1, settings) != 0; loadParticlesOff = GetPrivateProfileIntW(L"AC4VR", L"LoadParticlesOff", 1, settings) != 0; noCursor = GetPrivateProfileIntW(L"AC4VR", L"NoCursor", 1, settings) != 0; markerCard = GetPrivateProfileIntW(L"AC4VR", L"MarkerCard", 1, settings) != 0; mkHold = GetPrivateProfileIntW(L"AC4VR", L"MarkerHold", 1, settings) != 0; godRaysEye = GetPrivateProfileIntW(L"AC4VR", L"GodRaysEye", 0, settings) != 0; lightFix = std::clamp(int(GetPrivateProfileIntW(L"AC4VR", L"LightFix", 0, settings)), 0, 2); noDof = GetPrivateProfileIntW(L"AC4VR", L"NoDof", 1, settings) != 0; bvr::frame_inspector::map_ptr_want(true);   /* MAPSCOPE: armed only inside the UI step */
    moonNoise = GetPrivateProfileIntW(L"AC4VR", L"MoonNoise", 1, settings) != 0;
    { const int tj = int(GetPrivateProfileIntW(L"AC4VR", L"TagJitter", 1, settings)); tagJit = tj >= 0 && tj <= 3 ? tj : 1; }   // TAGJIT
    { wchar_t b[64]{}; GetPrivateProfileStringW(L"AC4VR", L"MarkerReach", L"", b, 64, settings); float x, u, d; if (swscanf_s(b, L"%f %f %f", &x, &u, &d) == 3) { mkReachX = x; mkUp = u; mkDown = d; }
      GetPrivateProfileStringW(L"AC4VR", L"MarkerBig", L"", b, 64, settings); float w, h; if (swscanf_s(b, L"%f %f", &w, &h) == 2) { mkBigW = w; mkBigH = h; }
      mkGroup = GetPrivateProfileIntW(L"AC4VR", L"MarkerGroup", 0, settings) != 0; mkAuto = GetPrivateProfileIntW(L"AC4VR", L"MarkerAutoCapture", 1, settings) != 0; mkInst = GetPrivateProfileIntW(L"AC4VR", L"MarkerInstanced", 1, settings) != 0; mkFirst = GetPrivateProfileIntW(L"AC4VR", L"MarkerFirst", 0, settings) != 0;
      GetPrivateProfileStringW(L"AC4VR", L"MarkerGroupNear", L"0.03", b, 64, settings); mkGroupNear = std::clamp(float(_wtof(b)), 0.f, .5f);
      GetPrivateProfileStringW(L"AC4VR", L"MarkerGroupMaxArea", L"60", b, 64, settings); mkGroupMaxArea = std::clamp(float(_wtof(b)), 1.f, 500.f); mkBadBox = GetPrivateProfileIntW(L"AC4VR", L"MarkerBadBox", 1, settings) != 0; mkPin = GetPrivateProfileIntW(L"AC4VR", L"MarkerPin", 0, settings) != 0; mkSplit = GetPrivateProfileIntW(L"AC4VR", L"MarkerSplit", 1, settings) != 0;
      GetPrivateProfileStringW(L"AC4VR", L"MarkerSplitMax", L"0.12", b, 64, settings); mkSplitMax = std::clamp(float(_wtof(b)), .02f, 1.f);   /* 2026-12-01: was parsed AFTER b was reused for MarkerExpectDy -> 0.054 (JJ: "h" of reach + dot glow flat) */
      GetPrivateProfileStringW(L"AC4VR", L"MarkerExpectDy", L"0.0435", b, 64, settings); mkExpectDy = std::clamp(float(_wtof(b)), -.3f, .3f); mkLabelHide = GetPrivateProfileIntW(L"AC4VR", L"MarkerLabelHide", 0, settings) != 0; reflLens = GetPrivateProfileIntW(L"AC4VR", L"ReflLens", 1, settings) != 0; reflSharp = GetPrivateProfileIntW(L"AC4VR", L"ReflSharp", 0, settings) != 0; GetPrivateProfileStringW(L"AC4VR", L"MarkerStick", L"0.02", b, 64, settings); mkStickMargin = std::clamp(float(_wtof(b)), 0.f, .2f); mkSplitIcon = GetPrivateProfileIntW(L"AC4VR", L"MarkerSplitIcon", 1, settings) != 0; }   // LOOTMK settings
    { const int rz = int(GetPrivateProfileIntW(L"AC4VR", L"RedDepth", 4, settings)); redZ = rz >= 0 && rz <= 4 ? rz : 4; BVR_LOG("[ac4 redz] RedDepth %d from settings (4 = tagged red overlay depth offset added back, JJ HEADSET 2026-11-30)", redZ.load()); }   // REDZ
    objMvDilate = std::clamp(int(GetPrivateProfileIntW(L"AC4VR", L"ObjMvDilate", 1, settings)), 0, 4); objMvGate = std::clamp(int(GetPrivateProfileIntW(L"AC4VR", L"ObjMvGate", 0, settings)), 0, 2000);   // OBJDILATE
    { const int g = int(GetPrivateProfileIntW(L"AC4VR", L"GlowSmooth", 1, settings)); glowSmooth = g >= 0 && g <= 2 ? g : 1; }   // GLOWSMOOTH
    zoomOff = GetPrivateProfileIntW(L"AC4VR", L"EagleZoomOff", 1, settings) != 0; warpOff = GetPrivateProfileIntW(L"AC4VR", L"EagleWarpOff", 1, settings) != 0;
    dumpShaders = GetPrivateProfileIntW(L"AC4VR", L"DumpShaders", 0, settings) != 0;
    {   // NOBOKEH (2026-11-24, JJ: loading hologram "dirt on the lens" = bokeh depth-of-field circles; LOADREC): passes hidden from the
        // start, by pixel-shader hash; ini RemovePasses (comma list, default the bokeh composite B365D147; "" = none). `aa fx skip off` clears live.
        wchar_t t[256]{}; GetPrivateProfileStringW(L"AC4VR", L"RemovePasses", L"B365D147,096E2BB5", t, 256, settings);   /* + 096E2BB5 = lens water drops (LENSDROPS 2026-12-01, JJ "gone ... sky looks normal") */
        int n = 0; for (const wchar_t* q = t; *q && n < 8;) { while (*q == L' ' || *q == L',') ++q; if (!*q) break; skipPs[n++] = uint32_t(wcstoul(q, nullptr, 16)); while (*q && *q != L' ' && *q != L',') ++q; }
        skipPsN = n; BVR_LOG("[ac4 fx] RemovePasses: %d pass(es) hidden (%ls)", n, t);
    }
    menuClip = GetPrivateProfileIntW(L"AC4VR", L"MenuClip", 0, settings) != 0;   // MENUCLIP (default off until JJ's headset check)
    matcapGame = GetPrivateProfileIntW(L"AC4VR", L"MatCapGame", 1, settings) != 0;
    aimMode = std::clamp(int(GetPrivateProfileIntW(L"AC4VR", L"AimMark", 1, settings)), 0, 2);   // AIMMARK   // MATCAP (cb shadow armed only until the row layout is learned) if (dumpShaders) BVR_LOG("[ac4 fx] DUMPSHADERS on: captures\\shaders");
    // The device vtable is shared by every device of this D3D11 runtime: hook it on a throw-away device (no geo-11 here).
    ID3D11Device* dev = nullptr; D3D_FEATURE_LEVEL fl{};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, nullptr)) || !dev) { BVR_LOG("[ac4 fx] probe device FAILED"); return false; }
    void** v = *reinterpret_cast<void***>(dev);
    const bool ok = MH_CreateHook(v[12], reinterpret_cast<void*>(&createVS), reinterpret_cast<void**>(&createVSO)) == MH_OK &&
                    MH_CreateHook(v[15], reinterpret_cast<void*>(&createPS), reinterpret_cast<void**>(&createPSO)) == MH_OK;
    const bool okStages = MH_CreateHook(v[13], reinterpret_cast<void*>(&createGS), reinterpret_cast<void**>(&createGSO)) == MH_OK &&
                          MH_CreateHook(v[16], reinterpret_cast<void*>(&createHS), reinterpret_cast<void**>(&createHSO)) == MH_OK &&
                          MH_CreateHook(v[17], reinterpret_cast<void*>(&createDS), reinterpret_cast<void**>(&createDSO)) == MH_OK;
    objMv = std::clamp(int(GetPrivateProfileIntW(L"AC4VR", L"ObjMv", 1, settings)), 0, 3); objMvPrec = GetPrivateProfileIntW(L"AC4VR", L"ObjMvPrec", 1, settings) != 0; objMvScale = objMv > 0 && GetPrivateProfileIntW(L"AC4VR", L"ObjMvScale", 1, settings) != 0;   // OBJMV
    const bool okTex = MH_CreateHook(v[5], reinterpret_cast<void*>(&createTex), reinterpret_cast<void**>(&createTexO)) == MH_OK &&
                       MH_CreateHook(v[7], reinterpret_cast<void*>(&createSrv), reinterpret_cast<void**>(&createSrvO)) == MH_OK &&
                       MH_CreateHook(v[9], reinterpret_cast<void*>(&createRtv), reinterpret_cast<void**>(&createRtvO)) == MH_OK;
    if (okTex) { MH_QueueEnableHook(v[5]); MH_QueueEnableHook(v[7]); MH_QueueEnableHook(v[9]); }
    objMvMask = GetPrivateProfileIntW(L"AC4VR", L"ObjMvMask", 0, settings) != 0;   // OBJMASK
    objMvUnk = std::clamp(int(GetPrivateProfileIntW(L"AC4VR", L"ObjMvUnknown", 1, settings)), 0, 2);   // OBJUNK
    if (MH_CreateHook(v[20], reinterpret_cast<void*>(&createBlend), reinterpret_cast<void**>(&createBlendO)) == MH_OK) MH_QueueEnableHook(v[20]); else BVR_LOG("[ac4 objmv] OBJMASK: blend-state hook FAILED");
    BVR_LOG("[ac4 objmv] OBJMV mode %d, 16-bit motion target %s, creation hooks %s", objMv.load(), objMvPrec.load() ? "on" : "off", okTex ? "on" : "FAILED");
    if (ok) { MH_QueueEnableHook(v[12]); MH_QueueEnableHook(v[15]); if (okStages) { MH_QueueEnableHook(v[13]); MH_QueueEnableHook(v[16]); MH_QueueEnableHook(v[17]); } MH_ApplyQueued(); }
    BVR_LOG("[ac4 fx] HSDSDUMP: hull / domain / geometry shader hooks %s", okStages ? "on" : "FAILED");
    dev->Release();
    bvr::frame_inspector::set_draw_skip(&draw_skip);
    bvr::frame_inspector::set_draw_indexed_hook(&draw_indexed_skip);
    bvr::frame_inspector::set_draw_instanced_tap(&census_inst);
    bvr::frame_inspector::set_draw_instanced_skip(&mk_inst_skip);   // MKINST
    bvr::frame_inspector::set_copy_redirect(&copy_redirect);
    bvr::frame_inspector::set_clear_rtv_redirect(&clear_redirect);
    BVR_LOG("[ac4 fx] shader marking %s; lens flare %s, lens raindrops %s", ok ? "on" : "FAILED", removeKind[kFlare] ? "removed" : "kept", removeKind[kDrops] ? "removed" : "kept");
    return ok;
}
void census_report();
bool command(const char* a) {
    if (!_strnicmp(a, "objmv", 5)) { const char* x = a + 5; while (*x == ' ') ++x;   // OBJMV
        if (!_stricmp(x, "stats")) { objMvStatsNow = true; return true; }
        if (!_stricmp(x, "mask on") || !_stricmp(x, "mask off")) { objMvMask = !_stricmp(x, "mask on"); WritePrivateProfileStringW(L"AC4VR", L"ObjMvMask", objMvMask.load() ? L"1" : L"0", settings);   // OBJMASK
            BVR_LOG("[ac4 objmv] mask %s | masked states %u, draws onto the motion target with them %u, swapped %u", objMvMask.load() ? "on (motion written)" : "off (as the game)", maskStates.load(), maskDraws.load(), maskSwaps.load()); return true; }
        if (!_strnicmp(x, "unknown ", 8) && x[8] >= '0' && x[8] <= '4') { objMvUnk = x[8] - '0'; wchar_t t[4]; swprintf_s(t, L"%d", objMvUnk.load()); WritePrivateProfileStringW(L"AC4VR", L"ObjMvUnknown", t, settings);   // OBJUNK
            BVR_LOG("[ac4 objmv] unknown %d (%s)", objMvUnk.load(), objMvUnk == 1 ? "no-motion pixels: camera motion only" : objMvUnk == 2 ? "no-motion pixels: DLSS history dropped cleanly" : "as before"); return true; }
        if (!_strnicmp(x, "gate ", 5)) { objMvGate = std::clamp(atoi(x + 5), 0, 2000); wchar_t t[8]; swprintf_s(t, L"%d", objMvGate.load()); WritePrivateProfileStringW(L"AC4VR", L"ObjMvGate", t, settings);   // OBJGATE
            BVR_LOG("[ac4 objmv] gate %d px (object motion larger than this is ignored; 0 = off)", objMvGate.load()); return true; }
        if (!_strnicmp(x, "dilate ", 7)) { objMvDilate = std::clamp(atoi(x + 7), 0, 4); wchar_t t[4]; swprintf_s(t, L"%d", objMvDilate.load()); WritePrivateProfileStringW(L"AC4VR", L"ObjMvDilate", t, settings);   // OBJDILATE
            BVR_LOG("[ac4 objmv] dilate %d px (largest object motion nearby; 0 = off)", objMvDilate.load()); return true; }
        if (!_strnicmp(x, "dbg ", 4)) { objMvDbg = std::clamp(atoi(x + 4), 0, 3); objMvStatsNow = true; BVR_LOG("[ac4 objmv] debug output %d (0 object, 1 game target, 2 game camera part, 3 prev w + view z)", objMvDbg.load()); return true; } if (!_stricmp(x, "dump")) { objMvDump = true; return true; }
        if (!_stricmp(x, "prec on") || !_stricmp(x, "prec off")) { const bool on = !_stricmp(x, "prec on"); WritePrivateProfileStringW(L"AC4VR", L"ObjMvPrec", on ? L"1" : L"0", settings);
            BVR_LOG("[ac4 objmv] 16-bit motion target %s at the NEXT start", on ? "on" : "off"); return true; }
        if (*x >= '0' && *x <= '3' && !x[1]) { objMv = *x - '0'; wchar_t t[4]; swprintf_s(t, L"%d", objMv.load()); WritePrivateProfileStringW(L"AC4VR", L"ObjMv", t, settings);
            BVR_LOG("[ac4 objmv] mode %d (%s)", objMv.load(), objMv == 0 ? "off: DLSS camera motion only" : objMv == 1 ? "each eye its own object motion" : objMv == 2 ? "right eye's object motion for both, reprojected into the left" : "own + the other eye's latest (the game's previous frame is the other eye)"); return true; }
        BVR_LOG("[ac4 objmv] usage: aa fx objmv 0|1|2|3|stats|dump|prec on|off (mode %d)", objMv.load()); return true; }
    if (!_strnicmp(a, "glow ", 5) && a[5] >= '0' && a[5] <= '2' && !a[6]) { glowSmooth = a[5] - '0'; wchar_t t[4]; swprintf_s(t, L"%d", glowSmooth.load()); WritePrivateProfileStringW(L"AC4VR", L"GlowSmooth", t, settings);   // GLOWSMOOTH
        BVR_LOG("[ac4 glow] mode %d (%s) | swaps so far %u", glowSmooth.load(), glowSmooth == 1 ? "bloom stretched smoothly" : glowSmooth == 2 ? "bloom left out (test)" : "as the game", glowSwaps.load()); return true; }
    if (!_stricmp(a, "moonnoise on") || !_stricmp(a, "moonnoise off")) { moonNoise = !_stricmp(a, "moonnoise on"); WritePrivateProfileStringW(L"AC4VR", L"MoonNoise", moonNoise.load() ? L"1" : L"0", settings);
        BVR_LOG("[ac4 moonnoise] %s (mask swaps %u)", moonNoise.load() ? "on" : "off", moonNoiseSwaps.load()); return true; }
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
    if (!_stricmp(a, "markerface pos") || !_stricmp(a, "markerface heading")) { ::bvr::aa::native::set_marker_face_pos(!_stricmp(a, "markerface pos")); BVR_LOG("[ac4 markers] MARKERFACEPOS: cards face the game camera %s (saved)", ::bvr::aa::native::marker_face_pos() ? "POSITION" : "HEADING"); return true; }
    if (!_strnicmp(a, "markertilt ", 11)) { ::bvr::aa::native::set_marker_tilt(float(atof(a + 11))); BVR_LOG("[ac4 markers] MARKERTILT %.2f (0 = upright card, 1 = faces the game camera incl. pitch; saved)", ::bvr::aa::native::marker_tilt()); return true; }
    if (!_stricmp(a, "mkgroup on") || !_stricmp(a, "mkgroup off")) { mkGroup = !_stricmp(a, "mkgroup on"); WritePrivateProfileStringW(L"AC4VR", L"MarkerGroup", mkGroup.load() ? L"1" : L"0", settings); BVR_LOG("[ac4 markers] MKGROUP %s (pieces moved with an overlapping marker %u)", mkGroup.load() ? "on" : "off", mkGrouped.load()); return true; }
    if (!_strnicmp(a, "mkgroupmax ", 11)) { sscanf_s(a + 11, "%f %f", &mkGroupMaxW, &mkGroupMaxArea); { wchar_t t[16]; swprintf_s(t, L"%.1f", mkGroupMaxArea); WritePrivateProfileStringW(L"AC4VR", L"MarkerGroupMaxArea", t, settings); } BVR_LOG("[ac4 markers] MKGROUP joins pieces up to %.2f wide and %.1fx the marker's area (refused so far %u)", mkGroupMaxW, mkGroupMaxArea, mkGroupTooBig.load()); return true; }
    if (!_stricmp(a, "mkpin on") || !_stricmp(a, "mkpin off")) { mkPin = !_stricmp(a, "mkpin on"); WritePrivateProfileStringW(L"AC4VR", L"MarkerPin", mkPin.load() ? L"1" : L"0", settings); BVR_LOG("[ac4 markers] MKPIN %s (pinned so far %u, edge pieces with no free anchor %u)", mkPin.load() ? "on" : "off", mkPinned.load(), mkPinNone.load()); return true; }
    if (!_strnicmp(a, "mkpinlog ", 9)) { mkPinLog = std::clamp(atoi(a + 9), 0, 2000); BVR_LOG("[ac4 mkpin] logging the next %d edge pieces", mkPinLog.load()); return true; }
    if (!_stricmp(a, "mksplit on") || !_stricmp(a, "mksplit off")) { mkSplit = !_stricmp(a, "mksplit on"); WritePrivateProfileStringW(L"AC4VR", L"MarkerSplit", mkSplit.load() ? L"1" : L"0", settings); BVR_LOG("[ac4 markers] MKSPLIT %s (batched draws split %u, with a quad in 3D %u)", mkSplit.load() ? "on" : "off", mkSplitDraws.load(), mkSplitMoved.load()); return true; }
    if (!_stricmp(a, "mkspliticon on") || !_stricmp(a, "mkspliticon off")) { mkSplitIcon = !_stricmp(a, "mkspliticon on"); WritePrivateProfileStringW(L"AC4VR", L"MarkerSplitIcon", mkSplitIcon.load() ? L"1" : L"0", settings); BVR_LOG("[ac4 markers] MKSPLITICON %s (new markers cut at a repeated leading icon %u)", mkSplitIcon.load() ? "on" : "off", mkSplitIconCuts.load()); return true; }
    if (!_strnicmp(a, "mksplitmax ", 11)) { mkSplitMax = float(atof(a + 11)); { wchar_t w[32]; swprintf_s(w, L"%.3f", mkSplitMax); WritePrivateProfileStringW(L"AC4VR", L"MarkerSplitMax", w, settings); } BVR_LOG("[ac4 markers] MKSPLIT: groups larger than %.3f stay on the sheet (kept so far %u, quads with no box %u)", mkSplitMax, mkSplitBig.load(), mkSplitNoBox.load()); return true; }
    if (!_stricmp(a, "mklabel hide") || !_stricmp(a, "mklabel show")) { mkLabelHide = !_stricmp(a, "mklabel hide"); WritePrivateProfileStringW(L"AC4VR", L"MarkerLabelHide", mkLabelHide.load() ? L"1" : L"0", settings); BVR_LOG("[ac4 markers] MKLABEL %s (hidden so far %u)", mkLabelHide.load() ? "hide" : "show", mkLabelsHidden.load()); return true; }
    if (!_strnicmp(a, "mkstick ", 8)) { mkStickMargin = std::clamp(float(atof(a + 8)), 0.f, .2f); { wchar_t w[32]; swprintf_s(w, L"%.3f", mkStickMargin); WritePrivateProfileStringW(L"AC4VR", L"MarkerStick", w, settings); } BVR_LOG("[ac4 markers] MKSTICK margin %.3f (used %u)", mkStickMargin, mkStickUsed.load()); return true; }
    if (!_strnicmp(a, "oceantex", 8)) {   // OCEANTEX: `aa fx oceantex <slot> black|white|grey|flat|off` / `aa fx oceantex off`
        int sl = -1; char m[8]{}; if (sscanf_s(a + 8, "%d %7s", &sl, m, unsigned(sizeof m)) == 2 && sl >= 0 && sl < 16)
            otMode[sl] = !_stricmp(m, "black") ? 1 : !_stricmp(m, "white") ? 2 : !_stricmp(m, "grey") ? 3 : !_stricmp(m, "flat") ? 4 : 0;
        else if (!_stricmp(a + 8, " off")) for (auto& x : otMode) x = 0;
        char t[200]{}; int u = 0; for (int k = 0; k < 16; ++k) if (otMode[k].load()) u += sprintf_s(t + u, sizeof t - u, " t%d=%s", k, otMode[k] == 1 ? "black" : otMode[k] == 2 ? "white" : otMode[k] == 3 ? "grey" : "flat");
        BVR_LOG("[ac4 oceantex] ocean ps slots replaced:%s (ocean draws so far %u)", u ? t : " none", otDraws.load()); return true; }
    if (!_strnicmp(a, "waterhold ", 10) && a[10] && a[10] != 'o') { unsigned m = 0; sscanf_s(a + 10, "%x", &m); whMask = m; waterHoldReset = true; waterHold = m != 0;   // v2: `waterhold <hex mask>`
        BVR_LOG("[ac4 waterhold] mask %05X (vs slots %04X, scrolling %u): %s", m, m & 0xFFFF, (m >> 16) & 1, m ? "held parts frozen at the next ocean draw" : "off"); return true; }
    if (!_strnicmp(a, "aim ", 4) && a[4] >= '0' && a[4] <= '2' && !a[5]) { aimMode = a[4] - '0'; const wchar_t v[2] = {wchar_t(L'0' + aimMode.load()), 0}; WritePrivateProfileStringW(L"AC4VR", L"AimMark", v, settings);
        BVR_LOG("[ac4 aim] mode %d (%s)", aimMode.load(), aimMode == 0 ? "game: reticle on the flat HUD" : aimMode == 1 ? "3D, on the game camera's centre line" : "3D, on the head's look line"); return true; }
    if (!_strnicmp(a, "aimmin ", 7)) { aimMin = std::clamp(float(atof(a + 7)), .1f, 50.f); BVR_LOG("[ac4 aim] nearer than %.1f m skipped", aimMin.load()); return true; }
    if (!_strnicmp(a, "aimfar ", 7)) { aimFar = std::clamp(float(atof(a + 7)), 2.f, 2000.f); BVR_LOG("[ac4 aim] no hit -> %.1f m", aimFar.load()); return true; }
    if (!_stricmp(a, "aimrev on") || !_stricmp(a, "aimrev off")) { aimRev = !_stricmp(a, "aimrev on"); BVR_LOG("[ac4 aim] depth %s", aimRev.load() ? "REVERSED (near = 1)" : "standard (near = 0)"); return true; }
    if (!_strnicmp(a, "aimlog ", 7)) { aimLog = std::clamp(atoi(a + 7), 0, 2000); bvr::frame_inspector::set_cb_shadow(true); BVR_LOG("[ac4 aimlog] next %d C8795E41 pieces", aimLog.load()); return true; }
    if (!_stricmp(a, "aim status")) { BVR_LOG("[ac4 aim] mode %d | reticle pieces %u, drawn in 3D %u, failed %u | marches %u: hits %u, no hit %u, no depth %u | distance L %.1f R %.1f", aimMode.load(), aimPieces.load(), aimDrawn.load(), aimFail.load(), aimMarches.load(), aimHits.load(), aimMiss.load(), aimNoDepth.load(), aimDist[0], aimDist[1]); return true; }
    if (!_stricmp(a, "waterhold on") || !_stricmp(a, "waterhold off")) { const bool on = !_stricmp(a, "waterhold on"); if (on) { waterHoldReset = true; whMask = 0x1FFFFu; } waterHold = on;
        BVR_LOG("[ac4 waterhold] %s (ocean draws held %u, snapshots %u, not snapshotted %u)", on ? "on: ocean waves frozen at the next ocean draw" : "off: water moves again", whDraws.load(), whTex.load(), whFail.load()); return true; }
    if (!_strnicmp(a, "reflsign ", 9)) { float x = 1, y = 1, i = 1; sscanf_s(a + 9, "%f %f %f", &x, &y, &i); reflSign[0] = x; reflSign[1] = y; reflSign[2] = i; BVR_LOG("[ac4 refllens] REFLSIGN shift x %+.0f y %+.0f, %s map", x, y, i < 0 ? "INVERSE" : "forward"); return true; }
    if (!_stricmp(a, "reflsharp on") || !_stricmp(a, "reflsharp off")) { reflSharp = !_stricmp(a, "reflsharp on"); WritePrivateProfileStringW(L"AC4VR", L"ReflSharp", reflSharp.load() ? L"1" : L"0", settings); BVR_LOG("[ac4 reflsharp] %s (ocean draws given the sharp reflection %u, view held %d)", reflSharp.load() ? "on: ocean reads the sharp reflection" : "off: as the game (blurred)", reflSharpDraws.load(), reflSharpSrv ? 1 : 0); return true; }
    if (!_stricmp(a, "refllens on") || !_stricmp(a, "refllens off")) { reflLens = !_stricmp(a, "refllens on"); WritePrivateProfileStringW(L"AC4VR", L"ReflLens", reflLens.load() ? L"1" : L"0", settings); BVR_LOG("[ac4 refllens] %s (reflection draws seen %u, viewports moved %u, leaks restored %u)", reflLens.load() ? "on" : "off", reflSeen.load(), reflMoved.load(), reflRestored.load()); return true; }
    if (!_strnicmp(a, "mkexpect ", 9)) { mkExpectDy = std::clamp(float(atof(a + 9)), -.3f, .3f); { wchar_t w[32]; swprintf_s(w, L"%.3f", mkExpectDy); WritePrivateProfileStringW(L"AC4VR", L"MarkerExpectDy", w, settings); } BVR_LOG("[ac4 markers] MKEXPECT: anchors scored from %.3f above them", mkExpectDy); return true; }
    if (!_strnicmp(a, "mksplitgap ", 11)) { mkSplitGap = float(atof(a + 11)); BVR_LOG("[ac4 markers] MKSPLIT groups quads closer than %.3f", mkSplitGap); return true; }
    if (!_strnicmp(a, "hudcensus ", 10)) { censusNo = 0; censusLeft = std::clamp(atoi(a + 10), 0, 5000); bvr::frame_inspector::set_cb_shadow(true); bvr::frame_inspector::set_map_ptr_tracking(true); BVR_LOG("[ac4 census] next %d UI draws", censusLeft.load()); return true; }
    if (!_strnicmp(a, "mkwhy ", 6)) { float b[4]{}; int nn = 0; if (sscanf_s(a + 6, "%f %f %f %f %d", &b[0], &b[1], &b[2], &b[3], &nn) != 5) return false; memcpy(mkWhyBox, b, sizeof b); mkWhyLeft = nn; BVR_LOG("[ac4 mkwhy] next %d UI draws in stage box %.2f,%.2f - %.2f,%.2f", nn, b[0], b[1], b[2], b[3]); return true; }
    if (!_strnicmp(a, "mkpinlast ", 10)) { mkPinLastMs = std::clamp(atoi(a + 10), 0, 30000); BVR_LOG("[ac4 mkpin] MKPINLAST %d ms (used %u, pinned %u, none %u)", mkPinLastMs.load(), mkPinFromLast.load(), mkPinned.load(), mkPinNone.load()); return true; }
    if (!_strnicmp(a, "mkpinmind ", 10)) { mkPinMinD = float(atof(a + 10)); BVR_LOG("[ac4 mkpin] minimum anchor distance %.1f m", mkPinMinD); return true; }
    if (!_strnicmp(a, "mkpinat ", 8)) { float e = mkPinEdge, d = mkPinDy, g = mkPinAng; if (sscanf_s(a + 8, "%f %f %f", &e, &d, &g) < 1) return false; mkPinEdge = e; mkPinDy = d; mkPinAng = g; BVR_LOG("[ac4 markers] MKPIN edge %.2f dy %.3f max angle %.2f rad", e, d, g); return true; }
    if (!_stricmp(a, "mkbadbox on") || !_stricmp(a, "mkbadbox off")) { mkBadBox = !_stricmp(a, "mkbadbox on"); WritePrivateProfileStringW(L"AC4VR", L"MarkerBadBox", mkBadBox.load() ? L"1" : L"0", settings); BVR_LOG("[ac4 markers] MKBADBOX %s (pieces with off-stage corners so far %u)", mkBadBox.load() ? "on" : "off", mkBadBoxes.load()); return true; }
    if (!_stricmp(a, "mkauto on") || !_stricmp(a, "mkauto off")) { mkAuto = !_stricmp(a, "mkauto on"); WritePrivateProfileStringW(L"AC4VR", L"MarkerAutoCapture", mkAuto.load() ? L"1" : L"0", settings); BVR_LOG("[ac4 mkauto] %s", mkAuto.load() ? "on" : "off"); return true; }
    if (!_stricmp(a, "mkbest on") || !_stricmp(a, "mkbest off")) { mkBest = !_stricmp(a, "mkbest on"); BVR_LOG("[ac4 markers] MKBEST %s", mkBest.load() ? "on (inside / nearest of this + previous frame)" : "off (first match)"); return true; }
    if (!_strnicmp(a, "mkgroupnear ", 12)) { mkGroupNear = std::clamp(float(atof(a + 12)), 0.f, .5f); wchar_t t[16]; swprintf_s(t, L"%.3f", mkGroupNear); WritePrivateProfileStringW(L"AC4VR", L"MarkerGroupNear", t, settings); BVR_LOG("[ac4 markers] MKGROUP joins pieces within %.3f (stage NDC) of a moved marker piece", mkGroupNear); return true; }
    if (!_stricmp(a, "mkinst on") || !_stricmp(a, "mkinst off")) { mkInst = !_stricmp(a, "mkinst on"); WritePrivateProfileStringW(L"AC4VR", L"MarkerInstanced", mkInst.load() ? L"1" : L"0", settings); BVR_LOG("[ac4 mkinst] %s (instanced UI draws seen %u, moved %u)", mkInst.load() ? "on" : "off", mkInstSeen.load(), mkInstMoved.load()); return true; }
    if (!_stricmp(a, "mkfirst on") || !_stricmp(a, "mkfirst off")) { mkFirst = !_stricmp(a, "mkfirst on"); WritePrivateProfileStringW(L"AC4VR", L"MarkerFirst", mkFirst.load() ? L"1" : L"0", settings); BVR_LOG("[ac4 markers] MKFIRST %s", mkFirst.load() ? "on: marker matching before the other HUD handlers" : "off"); return true; }
    if (!_stricmp(a, "mkoutside on") || !_stricmp(a, "mkoutside off")) { mkOutside = !_stricmp(a, "mkoutside on"); BVR_LOG("[ac4 markers] MKOUTSIDE %s", mkOutside.load() ? "on: draws onto the HUD sheet outside the HUD step are matched too" : "off"); return true; }
    if (!_stricmp(a, "sheetwatch on") || !_stricmp(a, "sheetwatch off")) { sheetWatch = !_stricmp(a, "sheetwatch on"); sheetSeen.clear(); BVR_LOG("[ac4 sheetwatch] %s (outside draws so far %u)", sheetWatch.load() ? "on" : "off", sheetOutside.load()); return true; }
    if (!_strnicmp(a, "mkinstreach ", 12)) { mkInstReach = std::clamp(atoi(a + 12), 1, 40); BVR_LOG("[ac4 mkinst] an instanced UI draw joins a marker piece within %d UI draws", mkInstReach.load()); return true; }
    if (!_strnicmp(a, "mkinstlog ", 10)) { mkInstLog = std::clamp(atoi(a + 10), 0, 2000); BVR_LOG("[ac4 mkinst] logging the next %d instanced UI draws (seen so far %u, moved %u)", mkInstLog.load(), mkInstSeen.load(), mkInstMoved.load()); return true; }
    if (!_strnicmp(a, "mkholdms ", 9)) { mkHoldMs = std::clamp(atoi(a + 9), 0, 5000); BVR_LOG("[ac4 markers] anchors held for %d ms when a frame has none", mkHoldMs.load()); return true; }
    if (!_strnicmp(a, "mkbig ", 6)) { float w = .3f, h = .4f; if (sscanf_s(a + 6, "%f %f", &w, &h) != 2) return false; mkBigW = w; mkBigH = h; wchar_t t[48]; swprintf_s(t, L"%.3f %.3f", w, h); WritePrivateProfileStringW(L"AC4VR", L"MarkerBig", t, settings); BVR_LOG("[ac4 markers] MKBIG marker parts up to %.3f x %.3f", w, h); return true; }
    if (!_strnicmp(a, "markers reach ", 14)) { float x = .08f, u = .3f, d = .06f; if (sscanf_s(a + 14, "%f %f %f", &x, &u, &d) == 3) { wchar_t t[64]; swprintf_s(t, L"%.3f %.3f %.3f", x, u, d); WritePrivateProfileStringW(L"AC4VR", L"MarkerReach", t, settings); } }
    if (!_strnicmp(a, "mklog ", 6)) { mkLog = std::clamp(atoi(a + 6), 0, 2000); BVR_LOG("[ac4 mklog] next %d marker candidates", mkLog.load()); return true; }   // LOOTMK
    if (!_strnicmp(a, "mkexclude ", 10)) { const char* x = a + 10; unsigned long long v = 0;   // LOOTMK
        if (!_stricmp(x, "off")) { for (auto& e : mkExPs) e = 0; for (auto& e : mkExTex) e = 0; }
        else if (!_strnicmp(x, "ps ", 3) && sscanf_s(x + 3, "%llx", &v) == 1) { for (auto& e : mkExPs) if (!e.load()) { e = uint32_t(v); break; } }
        else if (!_strnicmp(x, "tex ", 4) && sscanf_s(x + 4, "%llx", &v) == 1) { for (auto& e : mkExTex) if (!e.load()) { e = uintptr_t(v); break; } }
        else return false;
        BVR_LOG("[ac4 mkexclude] ps %08X %08X %08X %08X tex %p %p %p %p | excluded so far %u", mkExPs[0].load(), mkExPs[1].load(), mkExPs[2].load(), mkExPs[3].load(), (void*)mkExTex[0].load(), (void*)mkExTex[1].load(), (void*)mkExTex[2].load(), (void*)mkExTex[3].load(), mkExcluded.load()); return true; }
    if (!_strnicmp(a, "markers reach ", 14)) { sscanf_s(a + 14, "%f %f %f", &mkReachX, &mkUp, &mkDown); BVR_LOG("[ac4 markers] reach x %.3f up %.3f down %.3f", mkReachX, mkUp, mkDown); return true; }
    if (!_stricmp(a, "godrays on") || !_stricmp(a, "godrays off")) { godRaysEye = !_stricmp(a, "godrays on"); WritePrivateProfileStringW(L"AC4VR", L"GodRaysEye", godRaysEye ? L"1" : L"0", settings);
        BVR_LOG("[ac4 godrays] %s (drawn %u, skipped %u)", godRaysEye.load() ? "on: light shafts from each eye's own camera" : "off: as the game (one camera)", grDraws.load(), grSkipped.load()); return true; }
    if (!_stricmp(a, "mkhold on") || !_stricmp(a, "mkhold off")) { mkHold = !_stricmp(a, "mkhold on"); WritePrivateProfileStringW(L"AC4VR", L"MarkerHold", mkHold ? L"1" : L"0", settings);
        BVR_LOG("[ac4 markers] MKHOLD %s", mkHold.load() ? "on: markers never left on the flat sheet while VR runs" : "off: as before"); return true; }
    if (!_strnicmp(a, "tagjit ", 7)) { const int v = atoi(a + 7); if (v < 0 || v > 3) return false; tagJit = v;
        wchar_t t[8]; swprintf_s(t, L"%d", v); WritePrivateProfileStringW(L"AC4VR", L"TagJitter", t, settings);
        BVR_LOG("[ac4 tagjit] mode %d (%s) | glow passes seen %u, drawn without the nudge %u", v, v == 1 ? "glow pass nudge removed" : v == 3 ? "opposite sign (test)" : v == 2 ? "no nudge while the glow runs" : "off", tagSeen.load(), tagDejits.load()); return true; }
    if (!_stricmp(a, "mkstat")) { BVR_LOG("[ac4 markers] MKSTAT pieces %u matched %u drawn %u | no eye frame %u, menu %u, no target %u, dropped %u | anchors held %u, no anchor %u | no cb %u, no verts %u", mkPieces.load(), mkMatched.load(), mkDrawn.load(), mkFlat.load(), mkMenu.load(), mkNoRtv.load(), mkDropped.load(), mkHeldAnchors.load(), mkNoAnchor.load(), mkNoShadow.load(), mkNoVerts.load()); return true; }
    if (!_stricmp(a, "markercard on") || !_stricmp(a, "markercard off")) { markerCard = !_stricmp(a, "markercard on"); WritePrivateProfileStringW(L"AC4VR", L"MarkerCard", markerCard ? L"1" : L"0", settings);
        BVR_LOG("[ac4 markers] MARKERCARD %s (card draws %u, fallbacks %u, UI pieces with no fresh anchor %u)", markerCard.load() ? "on: upright card facing the game camera's heading" : "off: per-eye viewport move", mkCard.load(), mkCardFail.load(), mkNoAnchor.load()); return true; }
    if (!_strnicmp(a, "mvblock ", 8)) { const char e = a[8]; mbEye = (e == 'R' || e == 'r') ? 1 : 0; int x = -1, y = -1; sscanf_s(a + 9, "%d %d", &x, &y);
        mbX = std::clamp(x >= 0 ? x : int(probeX[mbEye]), kMbS / 2, 1522 - kMbS / 2); mbY = std::clamp(y >= 0 ? y : int(probeY[mbEye]), kMbS / 2, 1632 - kMbS / 2); mbSeen = false; mbState = 1;
        BVR_LOG("[ac4 mvblock] armed: eye %c around %d,%d", mbEye ? 'R' : 'L', mbX, mbY); return true; }   // TAGPOST-5
    if (!_strnicmp(a, "mvwatch ", 8)) { const char e = a[8]; mvwEye = (e == 'R' || e == 'r') ? 1 : 0; int x = -1, y = -1; sscanf_s(a + 9, "%d %d", &x, &y);
        mvwX = x >= 0 ? x : int(probeX[mvwEye]); mvwY = y >= 0 ? y : int(probeY[mvwEye]); mvwSeen = false; mvwState = 1;
        BVR_LOG("[ac4 mvwatch] armed: eye %c pixel %d,%d (motion target %s)", mvwEye ? 'R' : 'L', mvwX, mvwY, motionTexE[mvwEye] ? "known" : "NOT YET SEEN"); return true; }   // TAGPOST-4
    if (!_stricmp(a, "dssinfo")) { dssLogged.clear(); dssInfoMs = GetTickCount64(); dssInfo = 1; BVR_LOG("[ac4 dssinfo] on for 2 s"); return true; }   // TAGPOST-6
    if (!_strnicmp(a, "tagdepth ", 9) && a[9] >= '0' && a[9] <= '8' && !a[10]) { tagDepth = a[9] - '0'; if (tagDepth.load() == 8) bvr::frame_inspector::set_cb_shadow(true);
        BVR_LOG("[ac4 tagdepth] mode %d (draws so far %u, no depth target %u, untagged state %s) | tagz learned %d (z = %.5f w + %.5f), depth redraws %u", tagDepth.load(), tagDepthDraws.load(), tagDepthNoDsv.load(), dssNormalSeen ? "learned" : "not seen yet", int(tagZLearned.load()), tagZA.load(), tagZB.load(), tagZDraws.load()); return true; }   // TAGPOST-6
    if (!_strnicmp(a, "tagkeep ", 8)) { int w = 0, t = 0; if (sscanf_s(a + 8, "%d %d", &w, &t) != 2) return false; tagKeepWhich = std::clamp(w, 0, 2); tagKeepWhat = std::clamp(t, 0, 3);   // TAGPOST-13b
        BVR_LOG("[ac4 tagkeep] which %d what %d (draws so far %u)", tagKeepWhich.load(), tagKeepWhat.load(), tagKeepDraws.load()); return true; }
    if (!_strnicmp(a, "redz ", 5) && a[5] >= '0' && a[5] <= '4' && !a[6]) { redZ = a[5] - '0'; { wchar_t t[4]; swprintf_s(t, L"%d", redZ.load()); WritePrivateProfileStringW(L"AC4VR", L"RedDepth", t, settings); } BVR_LOG("[ac4 redz] %d (%s) | corrected frames %u, red draws seen %u marked %u (no depth view %u, no textures %u), motion passes without a saved depth %u, without the guards' view %u, failures %u", redZ.load(), redZ == 0 ? "off" : redZ == 1 ? "object motion reads the corrected depth" : redZ == 2 ? "object motion + DLSS read the corrected depth" : redZ == 3 ? "own depth of the red overlay WITHOUT offset -> object motion + DLSS" : "depth < 0.5 gets the offset (+0.5) back -> object motion + DLSS", redZFrames.load(), redZSeen.load(), redZMarked.load(), redZNoDsv.load(), redZNoRes.load(), redZNoPre.load(), redZFixSkip.load(), redZFail.load()); return true; }   // REDZ
    if (!_stricmp(a, "rsprobe")) { rsSeen.clear(); rsProbe = 1; BVR_LOG("[ac4 rsprobe] on (tagged passes, once each; `aa fx rsprobe off`)"); return true; }   // TAGPOST-14
    if (!_stricmp(a, "rsprobe off")) { rsProbe = 0; return true; }
    if (!_strnicmp(a, "tagbias ", 8) && a[8] >= '0' && a[8] <= '2' && !a[9]) { tagBias = a[8] - '0'; BVR_LOG("[ac4 tagbias] %d (draws so far %u)", tagBias.load(), tagBiasDraws.load()); return true; }
    if (!_stricmp(a, "bonesprobe")) { bvr::frame_inspector::set_cb_shadow(true); bonesProbeT = 6; bonesProbeU = 6; BVR_LOG("[ac4 bonesprobe] armed (6 tagged + 6 untagged skinned draws)"); return true; }   // TAGPOST-13
    if (!_strnicmp(a, "tagbones ", 9) && a[9] >= '0' && a[9] <= '2' && !a[10]) { tagBones = a[9] - '0'; BVR_LOG("[ac4 tagbones] %d (draws so far %u, previous bones missing %u)", tagBones.load(), tagBonesDraws.load(), tagBonesMissing.load()); return true; }
    if (!_stricmp(a, "t1probe")) { t1Probe = 1; objDepthWant = true; BVR_LOG("[ac4 t1probe] armed (needs objmv on)"); return true; }   // TAGPOST-11
    if (!_strnicmp(a, "objdepth ", 9) && a[9] >= '0' && a[9] <= '2' && !a[10]) { objDepth = a[9] - '0'; if (objDepth.load()) objDepthWant = true; BVR_LOG("[ac4 objdepth] %d (copies %u, own-view draws %u, failed %u)", objDepth.load(), objDepthCopies.load(), objDepthViews.load(), objDepthFail.load()); return true; }
    if (!_strnicmp(a, "shellmv ", 8) && a[8] >= '0' && a[8] <= '6' && !a[9]) { shellMv = a[8] - '0'; BVR_LOG("[ac4 shellmv] %d (draws so far %u)", shellMv.load(), shellMvDraws.load()); return true; }
    if (!_stricmp(a, "stencilreaders")) { stSeen.clear(); stReadersMs = GetTickCount64(); stReaders = 1; BVR_LOG("[ac4 stencilreaders] on for ~1 s"); return true; }   // TAGPOST-10
    if (!_strnicmp(a, "tagmark ", 8)) { const char* x = a + 8; unsigned u = 0, v = 0;   // TAGPOST-10, all live
        if (!_stricmp(x, "on")) tagMark = true; else if (!_stricmp(x, "off")) tagMark = false;
        else if (!_stricmp(x, "mode mesh")) tagMarkMode = 0; else if (!_stricmp(x, "mode pass")) tagMarkMode = 1;
        else if (!_strnicmp(x, "ps ", 3) && sscanf_s(x + 3, "%x", &u) == 1) tagMarkPs = u;
        else if (!_strnicmp(x, "set ", 4) && sscanf_s(x + 4, "%x %x", &u, &v) == 2) { tagMarkRef = u & 0xFF; tagMarkWm = v & 0xFF; }
        else if (!_strnicmp(x, "sel ", 4) && sscanf_s(x + 4, "%x %x", &u, &v) == 2) { tagMarkRm = u & 0xFF; tagMarkVal = v & 0xFF; }
        else return false;
        BVR_LOG("[ac4 tagmark] %s mode %s, pass mode before ps %08X | select stencil & %02X == %02X, write ref %02X mask %02X | marked %u, no depth-stencil %u, guards' view %p",
            tagMark.load() ? "ON" : "off", tagMarkMode.load() ? "pass" : "mesh", tagMarkPs.load(), tagMarkRm.load(), tagMarkVal.load(), tagMarkRef.load(), tagMarkWm.load(), tagMarkDraws.load(), tagMarkNoDsv.load(), tagDsv); return true; }
    if (!_strnicmp(a, "tagz ", 5)) { const char* x = a + 5; bvr::frame_inspector::set_cb_shadow(true);   // TAGPOST-9 redundancy, all live
        if (!_stricmp(x, "which all")) tagZWhich = 0; else if (!_stricmp(x, "which body")) tagZWhich = 1; else if (!_stricmp(x, "which shell")) tagZWhich = 2;
        else if (!_stricmp(x, "stencil on")) tagZStencil = 1; else if (!_stricmp(x, "stencil off")) tagZStencil = 0;
        else if (!_stricmp(x, "func always")) tagZFunc = 0; else if (!_stricmp(x, "func lequal")) tagZFunc = 1;
        else if (!_stricmp(x, "source any")) tagZSource = 0; else if (!_stricmp(x, "source untagged")) tagZSource = 3; else if (!_stricmp(x, "source prev")) tagZSource = 2;
        else if (!_stricmp(x, "learn")) tagZLearned = false;
        else if (!_stricmp(x, "dump")) tagZDump = 3;
        else if (!_strnicmp(x, "set ", 4)) { float A = 0, B = 0; if (sscanf_s(x + 4, "%f %f", &A, &B) == 2) { tagZA = A; tagZB = B; tagZLearned = true; tagZSource = 1; } }
        else return false;
        BVR_LOG("[ac4 tagz] which %d stencil %d func %s source %d | learned %d z = %.6f w + %.6f | redraws %u, no-copy %u", tagZWhich.load(), tagZStencil.load(), tagZFunc.load() ? "lequal" : "always",
            tagZSource.load(), int(tagZLearned.load()), tagZA.load(), tagZB.load(), tagZDraws.load(), tagZFail.load()); return true; }
    if (!_strnicmp(a, "mvkeep ", 7)) { if (!_stricmp(a + 7, "off")) mvKeepN = 0; else { const int k = mvKeepN.load(); if (k < 4) { char* e = nullptr; mvKeep[k] = uint32_t(strtoul(a + 7, &e, 16)); mvKeepDss[k] = e ? uintptr_t(strtoul(e, nullptr, 16)) : 0; mvKeepN = k + 1; } }
        BVR_LOG("[ac4 mvkeep] %d shader(s) kept off the motion target (draws so far %u)", mvKeepN.load(), mvKeepDraws.load()); return true; }   // TAGPOST-4
    if (!_strnicmp(a, "evprobe ", 8)) { bvr::frame_inspector::set_cb_shadow(true); evProbeLines = 0; evProbeEye = 9; evProbeLeft = std::clamp(atoi(a + 8), 0, 20) + 1; BVR_LOG("[ac4 evprobe] next %d eye frames (eagle-colour shaders %u)", evProbeLeft.load() - 1, evShaders.load()); return true; }   // TAGPOST 1
    if (!_strnicmp(a, "tagtint ", 8) && a[8] >= '0' && a[8] <= '3' && !a[9]) { tagTint = a[8] - '0'; BVR_LOG("[ac4 tagtint] mode %d (0 game, 1 no tag, 2 no red emissive, 3 no darkening) | EV draws %u patched %u matcap-skipped %u", tagTint.load(), evDraws.load(), evPatched.load(), evMatcapSkip.load()); return true; }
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
    BVR_LOG("[ac4 glow] mode %d: composite found %u, swaps %u", glowSmooth.load(), unsigned(psBloomComp.load() != nullptr), glowSwaps.load());
    BVR_LOG("[ac4 matcap] %u: shaders %u, draws %u, no cb copy %u", unsigned(matcapGame.load()), mcShaders.load(), mcDraws.load(), mcNoShadow.load());
    BVR_LOG("[ac4 aim] mode %d | reticle pieces %u, drawn in 3D %u, failed %u | marches %u: hits %u, no hit %u, no depth %u | distance L %.1f R %.1f", aimMode.load(), aimPieces.load(), aimDrawn.load(), aimFail.load(), aimMarches.load(), aimHits.load(), aimMiss.load(), aimNoDepth.load(), aimDist[0], aimDist[1]);
    BVR_LOG("[ac4 tagtint] mode %d: eagle-colour shaders %u, draws %u, patched %u, tinted seen %u, matcap-skipped %u", tagTint.load(), evShaders.load(), evDraws.load(), evPatched.load(), evTinted.load(), evMatcapSkip.load());
    BVR_LOG("[ac4 menushift] scene menu draws shifted %u (on %u)", menuDrawsShifted.load(), unsigned(menuDrawShift.load()));
    BVR_LOG("[ac4 menuclip] %u: menu draws moved %u, no shadow %u, unknown vs %u", unsigned(menuClip.load()), mclDraws.load(), mclNoShadow.load(), mclOther.load());
    census_report(); BVR_LOG("[ac4 fx] lens flare: %u shaders, %u draws skipped (remove %u) | lens raindrops: %u shaders, %u draws skipped (remove %u)",
    marked[kFlare].load(), skipped[kFlare].load(), unsigned(removeKind[kFlare].load()), marked[kDrops].load(), skipped[kDrops].load(), unsigned(removeKind[kDrops].load())); }
bool removed(int kind) { return kind >= 0 && kind < kKinds && removeKind[kind].load(); }
void set_removed(int kind, bool on) { if (kind < 0 || kind >= kKinds) return; removeKind[kind] = on; WritePrivateProfileStringW(L"AC4VR", kKey[kind], on ? L"1" : L"0", settings); }
}
