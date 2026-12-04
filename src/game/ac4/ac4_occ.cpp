// AC4VR OCCVIS (2026-11-21, JJ in the headset: "people in the distance are missing in the right eye, and there were birds flying
// overhead that were getting frozen in the right eye"). Port of ACBVR OCCVIS (ACB_PLAN R25, JJ "T-POSES ARE GONE"; playbook
// FAIL-STR-025, DS3 BOXVIS): with WORLDHOLD the world is updated on the LEFT frame and held for the right one, so visibility
// answers from GPU occlusion queries / predicates issued on the left frame (= what the left eye's picture shows) decide what the
// right eye gets: anything only the right eye sees reads "0 pixels" = hidden. D3D11 version: queries / predicates are labelled by
// the eye frame that ENDED them; their zero answers are read as visible and their predication is dropped.
// `aa occ 0|1|2`: 0 = as the game (default since 2026-11-24: mode 1 let lamp glows show through buildings in the RIGHT eye at night, JJ; and cost ~3 pairs/s, PERF1), 1 = left-frame answers, 2 = any stereo frame, 3 = OCCUNION (left-frame zero takes the same query's right-frame answer). Saved (ac4vr.ini OccVis).
// `aa occ value N` = the pixel count modes 1 / 2 answer (saved OccValue). Default since TPOSE4 (2026-11-27, JJ): mode 1, value 1 = edge
// T-poses gone; value 1 is meant to keep query-gated lamp glows dark (their fade likely scales with the count) - night check pending.
#include "core/gfx/ctx_twin.h"
#include "game/ac4/ac4_occ.h"
#include "game/ac4/native_stereo.h"
#include "game/ac4/afw.h"
#include "core/util/log.h"
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <MinHook.h>
#include <algorithm>
#include <atomic>
#include <unordered_map>
#include <vector>
#include <cstdlib>
#include <cstring>
#include <cwchar>

namespace bvr::ac4::occ {
namespace {
struct Info { unsigned char kind; signed char eye; UINT64 last[2]{}; bool has[2]{}; unsigned count = 0, ph = 0, vh = 0; bool deferred = false; };   // count/ph/vh: OCCGLOW shape of the first draw inside   // last answer of this query object on the L [0] / R [1] frame (OCCUNION)   // kind 1 occlusion (UINT64), 2 occlusion predicate (BOOL); eye -1 L, 0 flat, 1 R
SRWLOCK lock = SRWLOCK_INIT; std::unordered_map<void*, Info> queries;
std::atomic<int> mode{1}; wchar_t settings[MAX_PATH]{};
// OCCVALUE (2026-11-27 TPOSE3: occ 1/2 fix the edge T-poses, JJ "much better"; mode 1 also lit lamp glows through walls): the forced
// answer in pixels. Characters likely test "> 0"; a glow's fade likely scales with the pixel count, so 1 should keep it dark.
// OCCUNION (mode 3): a held-frame zero answer takes the SAME query object's last answer from the other stereo frame = visible if
// either eye sees it; lamps behind walls stay zero in both. Valid only if the engine keeps one query object per object.
std::atomic<UINT64> forcedValue{1}; std::atomic<unsigned> unionHit{}, unionMiss{}, unionNoPair{}, nzBucket[2][4]{};
std::atomic<unsigned> created[3]{}, ended[3]{}, zero[3]{}, forced{}, predSet[3]{}, predDropped{};
int slot(int eye) { return eye < 0 ? 0 : eye > 0 ? 2 : 1; }
// OCCGLOW (2026-11-30, JJ HEADSET: RIGHT eye only, a lamp glow at a fixed offset + an identical glow ON the lamp through walls; both gone
// with `occ 0`): lamp glows are query-gated like characters, and mode 1 forces them visible too. Each query remembers the first draw
// between its Begin / End (index or vertex count + shaders); `aa occ census` lists the shapes with their zero answers; `aa occ nops <hex>`
// / `aa occ minverts N` / `aa occ kind 1|2|3` keep the matching queries as the game answered them (ini OccNoPs / OccMinVerts / OccKind).
thread_local void* t_open = nullptr; thread_local bool t_named = false;
struct Shape { unsigned queries = 0, zeroL = 0, zeroR = 0, forced = 0, kept = 0; unsigned char kind = 0; bool deferred = false; };
SRWLOCK censusLock = SRWLOCK_INIT; std::unordered_map<unsigned long long, Shape> census;
std::atomic<unsigned> noPs[4]{}; std::atomic<int> minVerts{0}, forceKind{3}; std::atomic<unsigned> kept{};
unsigned long long shape_key(const Info& in) { return (static_cast<unsigned long long>(in.vh ^ in.ph) << 20) ^ (in.count & 0xFFFFF) ^ (in.deferred ? 1ull << 63 : 0); }
bool exempt(const Info& in) {   // OCCGLOW: this query keeps the game's own answer
    if (!(forceKind.load() & in.kind)) return true;
    const int mv = minVerts.load(); if (mv > 0 && in.count && int(in.count) < mv) return true;
    for (auto& p : noPs) { const unsigned v = p.load(); if (v && v == in.ph) return true; }
    return false;
}
void tally(const Info& in, int what) {   // what 0 zero answer, 1 forced, 2 kept
    AcquireSRWLockExclusive(&censusLock); Shape& sh = census[shape_key(in)]; sh.kind = in.kind; sh.deferred = in.deferred;
    if (what == 0) { if (in.eye < 0) ++sh.zeroL; else if (in.eye > 0) ++sh.zeroR; } else if (what == 1) ++sh.forced; else ++sh.kept;
    ReleaseSRWLockExclusive(&censusLock); }
bool lookup(void* q, Info& out) { AcquireSRWLockShared(&lock); auto it = queries.find(q); const bool ok = it != queries.end(); if (ok) out = it->second; ReleaseSRWLockShared(&lock); return ok; }
// AFWOCC (JJ HEADSET 2026-11-23 23:37, run_afwmarker: markers behind buildings missing in the RIGHT eye under AFW; only phase 2 =
// both eyes' zero answers visible showed them in both eyes, no fps cost 75-82 pairs/s): AFW updates the world every frame, so mode 1
// behaves as mode 2 while AFW is on. Native (WORLDHOLD) keeps mode 1.
bool override_for(int eye) {   // modes 1 / 2 only (mode 3 is OCCUNION in getData)
    int m = mode.load(); if (m == 1 && ::bvr::aa::afw::on()) m = 2; return (m == 1 && eye < 0) || (m == 2 && eye != 0); }

using CreateQuery_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_QUERY_DESC*, ID3D11Query**);
using CreatePred_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_QUERY_DESC*, ID3D11Predicate**);
using End_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Asynchronous*);
using GetData_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Asynchronous*, void*, UINT, UINT);
using SetPred_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Predicate*, BOOL);
CreateQuery_t createQueryO{}; CreatePred_t createPredO{};
End_t endO[2]{}; SetPred_t setPredO[2]{}; GetData_t getDataO{};

void note_created(void* q, const D3D11_QUERY_DESC* d) {
    if (!q || !d) return; unsigned char k = d->Query == D3D11_QUERY_OCCLUSION ? 1 : d->Query == D3D11_QUERY_OCCLUSION_PREDICATE ? 2 : 0;
    AcquireSRWLockExclusive(&lock); if (k) queries[q] = Info{k, 0}; else queries.erase(q); ReleaseSRWLockExclusive(&lock);   // pointer reuse
    if (k) ++created[k];
}
HRESULT STDMETHODCALLTYPE createQuery(ID3D11Device* d, const D3D11_QUERY_DESC* desc, ID3D11Query** out) {
    const HRESULT h = createQueryO(d, desc, out); if (SUCCEEDED(h) && out) note_created(*out, desc); return h;
}
HRESULT STDMETHODCALLTYPE createPred(ID3D11Device* d, const D3D11_QUERY_DESC* desc, ID3D11Predicate** out) {
    const HRESULT h = createPredO(d, desc, out); if (SUCCEEDED(h) && out) note_created(*out, desc); return h;
}
void on_end(ID3D11Asynchronous* a) {
    if (!a) return; if (t_open == a) t_open = nullptr; const int eye = ::bvr::aa::native::render_eye();
    AcquireSRWLockExclusive(&lock); auto it = queries.find(a); if (it != queries.end()) { it->second.eye = signed char(eye); ++ended[slot(eye)]; } ReleaseSRWLockExclusive(&lock);
}
using Begin_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Asynchronous*); Begin_t beginO[2]{};
void on_begin(ID3D11Asynchronous* a, bool deferred) {
    Info in{}; if (!a || !lookup(a, in)) return; t_open = a; t_named = false;
    AcquireSRWLockExclusive(&lock); auto it = queries.find(a); if (it != queries.end()) { it->second.count = 0; it->second.ph = 0; it->second.vh = 0; it->second.deferred = deferred; } ReleaseSRWLockExclusive(&lock); }
void STDMETHODCALLTYPE begin0(ID3D11DeviceContext* c, ID3D11Asynchronous* a) { on_begin(a, false); beginO[0](c, a); }
void STDMETHODCALLTYPE begin1(ID3D11DeviceContext* c, ID3D11Asynchronous* a) { on_begin(a, true); beginO[1](c, a); }
void name_open(unsigned count, unsigned ph, unsigned vh) {
    if (!t_open || t_named) return; t_named = true; void* q = t_open;
    AcquireSRWLockExclusive(&lock); auto it = queries.find(q); if (it != queries.end()) { it->second.count = count; it->second.ph = ph; it->second.vh = vh; } ReleaseSRWLockExclusive(&lock);
    Info in{}; if (lookup(q, in)) { AcquireSRWLockExclusive(&censusLock); Shape& sh = census[shape_key(in)]; ++sh.queries; sh.kind = in.kind; sh.deferred = in.deferred; ReleaseSRWLockExclusive(&censusLock); } }
void STDMETHODCALLTYPE end0(ID3D11DeviceContext* c, ID3D11Asynchronous* a) { on_end(a); endO[0](c, a); }
void STDMETHODCALLTYPE end1(ID3D11DeviceContext* c, ID3D11Asynchronous* a) { on_end(a); endO[1](c, a); }
HRESULT STDMETHODCALLTYPE getData(ID3D11DeviceContext* c, ID3D11Asynchronous* a, void* data, UINT size, UINT flags) {
    const HRESULT h = getDataO(c, a, data, size, flags);
    Info in{}; if (h != S_OK || !data || !lookup(a, in)) return h;
    UINT64 val = 0;
    if (in.kind == 1 && size >= sizeof(UINT64)) val = *static_cast<UINT64*>(data);
    else if (in.kind == 2 && size >= sizeof(BOOL)) val = *static_cast<BOOL*>(data) ? 1 : 0;
    else return h;
    const int m = mode.load();
    if (in.eye != 0) {   // remember this answer for the other frame's union (mode 3), and the answer sizes (diagnostic)
        const int e = in.eye > 0; AcquireSRWLockExclusive(&lock); auto it = queries.find(a); if (it != queries.end()) { it->second.last[e] = val; it->second.has[e] = true; } ReleaseSRWLockExclusive(&lock);
        if (in.kind == 1 && val) ++nzBucket[in.eye > 0][val < 16 ? 0 : val < 256 ? 1 : val < 4096 ? 2 : 3];
    }
    if (val) return h;
    ++zero[slot(in.eye)]; tally(in, 0);
    if (m != 0 && exempt(in)) { ++kept; tally(in, 2); return h; }   // OCCGLOW
    if (m == 3) {
        // a LEFT-frame zero (the frame mode 1 frees): take this query object's last RIGHT-frame answer
        if (in.eye >= 0) return h;
        if (!in.has[1]) { ++unionNoPair; return h; }
        if (in.last[1]) { if (in.kind == 1) *static_cast<UINT64*>(data) = in.last[1]; else *static_cast<BOOL*>(data) = TRUE; ++forced; ++unionHit; }
        else ++unionMiss;
        return h;
    }
    if (override_for(in.eye)) { if (in.kind == 1) *static_cast<UINT64*>(data) = forcedValue.load(); else *static_cast<BOOL*>(data) = TRUE; ++forced; tally(in, 1); }
    return h;
}
void set_pred(int i, ID3D11DeviceContext* c, ID3D11Predicate* p, BOOL v) {
    Info in{}; if (p && lookup(p, in)) { ++predSet[slot(in.eye)]; if (override_for(in.eye) && !exempt(in)) { ++predDropped; setPredO[i](c, nullptr, FALSE); return; } }
    setPredO[i](c, p, v);
}
void STDMETHODCALLTYPE setPred0(ID3D11DeviceContext* c, ID3D11Predicate* p, BOOL v) { set_pred(0, c, p, v); }
void STDMETHODCALLTYPE setPred1(ID3D11DeviceContext* c, ID3D11Predicate* p, BOOL v) { set_pred(1, c, p, v); }
std::atomic<bool> ctxHooked{};
} // namespace

bool install() {
    swprintf_s(settings, L"%s\\ac4vr.ini", log::data_dir());
    mode = std::clamp(int(GetPrivateProfileIntW(L"AC4VR", L"OccVis", 1, settings)), 0, 3);   // TPOSE4: mode 1 + value 1 = JJ's T-pose fix
    forcedValue = UINT64(std::max(1, int(GetPrivateProfileIntW(L"AC4VR", L"OccValue", 1, settings))));
    minVerts = int(GetPrivateProfileIntW(L"AC4VR", L"OccMinVerts", 7, settings));   // LAMPMK-1: JJ "the glows are gone" with 7 forceKind = std::clamp(int(GetPrivateProfileIntW(L"AC4VR", L"OccKind", 3, settings)), 1, 3);
    { wchar_t b[128]{}; GetPrivateProfileStringW(L"AC4VR", L"OccNoPs", L"", b, 128, settings); unsigned v[4]{}; const int n = swscanf_s(b, L"%x %x %x %x", &v[0], &v[1], &v[2], &v[3]); for (int i = 0; i < 4; ++i) noPs[i] = i < n ? v[i] : 0u; }
    ID3D11Device* dev = nullptr; D3D_FEATURE_LEVEL fl{};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, nullptr)) || !dev) { BVR_LOG("[ac4 occ] probe device FAILED"); return false; }
    void** v = *reinterpret_cast<void***>(dev);
    const bool ok = MH_CreateHook(v[24], reinterpret_cast<void*>(&createQuery), reinterpret_cast<void**>(&createQueryO)) == MH_OK &&
                    MH_CreateHook(v[25], reinterpret_cast<void*>(&createPred), reinterpret_cast<void**>(&createPredO)) == MH_OK;
    if (ok) { MH_QueueEnableHook(v[24]); MH_QueueEnableHook(v[25]); MH_ApplyQueued(); }
    dev->Release();
    BVR_LOG("[ac4 occ] query creation hooks %s; OCCVIS mode %d", ok ? "on" : "FAILED", mode.load());
    return ok;
}
// B8 (2026-11-23): draws on DEFERRED contexts (their DrawIndexed / Draw are other functions than the immediate context's, which
// is all the frame inspector hooks): counted per frame kind, "[ac4 occ] deferred draws".
using DrawIdx_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT); using Draw_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
DrawIdx_t dDrawIdxO{}; Draw_t dDrawO{}; std::atomic<unsigned> dDraws{}, dDrawsIdx{};
void STDMETHODCALLTYPE dDrawIdx(ID3D11DeviceContext* c, UINT n, UINT s, INT b) { ++dDrawsIdx; if (t_open) name_open(n, 0, 0); dDrawIdxO(c, n, s, b); }
void STDMETHODCALLTYPE dDraw(ID3D11DeviceContext* c, UINT n, UINT s) { ++dDraws; if (t_open) name_open(n, 0, 0); dDrawO(c, n, s); }
void on_present(IDXGISwapChain* sc) {
    if (ctxHooked.exchange(true) || !sc) return;
    ID3D11Device* dev = nullptr; if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) || !dev) return;
    ID3D11DeviceContext* ctx[2]{}; dev->GetImmediateContext(&ctx[0]); dev->CreateDeferredContext(0, &ctx[1]);
    void* endF[2]{nullptr, nullptr}; void* predF[2]{nullptr, nullptr};
    int hooks = 0;
    for (int i = 0; i < 2; ++i) {
        if (!ctx[i]) continue; void** v = *reinterpret_cast<void***>(ctx[i]);
        endF[i] = v[28]; predF[i] = v[30];
        { void* bF = v[27]; if (!(i == 1 && bF == (*reinterpret_cast<void***>(ctx[0]))[27]) && MH_CreateHook(bF, reinterpret_cast<void*>(i ? &begin1 : &begin0), reinterpret_cast<void**>(&beginO[i])) == MH_OK) { MH_QueueEnableHook(bF); ++hooks; } }
        if (i == 1 && endF[1] == endF[0]) endF[1] = nullptr;
        if (i == 1 && predF[1] == predF[0]) predF[1] = nullptr;
        if (endF[i] && MH_CreateHook(endF[i], reinterpret_cast<void*>(i ? &end1 : &end0), reinterpret_cast<void**>(&endO[i])) == MH_OK) { MH_QueueEnableHook(endF[i]); ++hooks; }
        if (predF[i] && MH_CreateHook(predF[i], reinterpret_cast<void*>(i ? &setPred1 : &setPred0), reinterpret_cast<void**>(&setPredO[i])) == MH_OK) { MH_QueueEnableHook(predF[i]); ++hooks; }
        if (i == 0 && MH_CreateHook(v[29], reinterpret_cast<void*>(&getData), reinterpret_cast<void**>(&getDataO)) == MH_OK) { MH_QueueEnableHook(v[29]); ++hooks; }
        if (i == 0) { bvr::gfx::ctxtwin::track<&begin0>(27, v[27], "Begin"); bvr::gfx::ctxtwin::track<&end0>(28, v[28], "End"); bvr::gfx::ctxtwin::track<&getData>(29, v[29], "GetData"); bvr::gfx::ctxtwin::track<&setPred0>(30, v[30], "SetPredication"); }   // CTXTWIN
    }
    if (ctx[0] && ctx[1]) { void** v0 = *reinterpret_cast<void***>(ctx[0]); void** v1 = *reinterpret_cast<void***>(ctx[1]);
        BVR_LOG("[ac4 occ] deferred context: DrawIndexed %s, Draw %s the immediate context's", v1[12] == v0[12] ? "SAME as" : "DIFFERENT from", v1[13] == v0[13] ? "SAME as" : "DIFFERENT from");
        if (v1[12] != v0[12] && MH_CreateHook(v1[12], reinterpret_cast<void*>(&dDrawIdx), reinterpret_cast<void**>(&dDrawIdxO)) == MH_OK) MH_QueueEnableHook(v1[12]);
        if (v1[13] != v0[13] && MH_CreateHook(v1[13], reinterpret_cast<void*>(&dDraw), reinterpret_cast<void**>(&dDrawO)) == MH_OK) MH_QueueEnableHook(v1[13]); }
    MH_ApplyQueued();
    for (auto* c : ctx) if (c) c->Release();
    dev->Release();
    BVR_LOG("[ac4 occ] context hooks %d (End / SetPredication on immediate + deferred, GetData)", hooks);
}
bool command(const char* a) {
    if (!a) return false;
    if (!_strnicmp(a, "value ", 6)) { const long long v = atoll(a + 6); if (v < 1) return false; forcedValue = UINT64(v);
        { wchar_t t[24]; swprintf_s(t, L"%lld", v); WritePrivateProfileStringW(L"AC4VR", L"OccValue", t, settings); }
        BVR_LOG("[ac4 occ] OCCVALUE forced answer %llu pixels", forcedValue.load()); return true; }
    if (!_stricmp(a, "census")) {   // OCCGLOW
        std::vector<std::pair<unsigned long long, Shape>> v; AcquireSRWLockShared(&censusLock); for (auto& e : census) v.push_back(e); ReleaseSRWLockShared(&censusLock);
        std::sort(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.second.zeroL + x.second.zeroR > y.second.zeroL + y.second.zeroR; });
        AcquireSRWLockShared(&lock); std::unordered_map<unsigned long long, Info> ex; for (auto& q : queries) ex[shape_key(q.second)] = q.second; ReleaseSRWLockShared(&lock);
        BVR_LOG("[ac4 occ] CENSUS %zu shapes; minverts %d kind %d nops %X %X %X %X", v.size(), minVerts.load(), forceKind.load(), noPs[0].load(), noPs[1].load(), noPs[2].load(), noPs[3].load());
        int k = 0; for (auto& e : v) { if (k++ >= 30) break; auto it = ex.find(e.first); const Info* in = it != ex.end() ? &it->second : nullptr;
            BVR_LOG("[ac4 occ]   kind %u %s count %u ps %08X vs %08X | queries %u zero L/R %u/%u forced %u kept %u", unsigned(e.second.kind), e.second.deferred ? "deferred" : "immediate",
                in ? in->count : 0u, in ? in->ph : 0u, in ? in->vh : 0u, e.second.queries, e.second.zeroL, e.second.zeroR, e.second.forced, e.second.kept); }
        return true; }
    if (!_stricmp(a, "census reset")) { AcquireSRWLockExclusive(&censusLock); census.clear(); ReleaseSRWLockExclusive(&censusLock); BVR_LOG("[ac4 occ] census cleared"); return true; }
    if (!_strnicmp(a, "nops", 4)) { unsigned v[4]{}; int n = sscanf_s(a + 4, "%x %x %x %x", &v[0], &v[1], &v[2], &v[3]); if (n < 0) n = 0; for (int i = 0; i < 4; ++i) noPs[i] = i < n ? v[i] : 0u;
        wchar_t t[64]; swprintf_s(t, L"%X %X %X %X", noPs[0].load(), noPs[1].load(), noPs[2].load(), noPs[3].load()); WritePrivateProfileStringW(L"AC4VR", L"OccNoPs", n > 0 ? t : L"", settings);
        BVR_LOG("[ac4 occ] OCCGLOW queries drawn with ps %X %X %X %X keep the game's answer", noPs[0].load(), noPs[1].load(), noPs[2].load(), noPs[3].load()); return true; }
    if (!_strnicmp(a, "minverts ", 9)) { minVerts = std::max(0, atoi(a + 9)); wchar_t t[16]; swprintf_s(t, L"%d", minVerts.load()); WritePrivateProfileStringW(L"AC4VR", L"OccMinVerts", t, settings);
        BVR_LOG("[ac4 occ] OCCGLOW queries whose shape has fewer than %d indices/vertices keep the game's answer (kept so far %u)", minVerts.load(), kept.load()); return true; }
    if (!_strnicmp(a, "kind ", 5)) { forceKind = std::clamp(atoi(a + 5), 1, 3); wchar_t t[8]; swprintf_s(t, L"%d", forceKind.load()); WritePrivateProfileStringW(L"AC4VR", L"OccKind", t, settings);
        BVR_LOG("[ac4 occ] OCCGLOW forced kinds %d (1 occlusion counts, 2 predicates, 3 both)", forceKind.load()); return true; }
    const int m = atoi(a); if (m < 0 || m > 3 || (a[0] < '0' || a[0] > '9')) return false;
    mode = m; wchar_t t[4]; swprintf_s(t, L"%d", m); WritePrivateProfileStringW(L"AC4VR", L"OccVis", t, settings);
    BVR_LOG("[ac4 occ] OCCVIS mode %d (%s)", m, m == 0 ? "as the game" : m == 1 ? "left-frame zero answers read as visible" : m == 2 ? "any stereo frame" : "OCCUNION: left-frame zero takes the object's right-frame answer");
    return true;
}
void status() {
    BVR_LOG("[ac4 occ] deferred draws: DrawIndexed %u Draw %u", dDrawsIdx.load(), dDraws.load());
    BVR_LOG("[ac4 occ] mode %d | created occlusion %u predicate %u | ended L/flat/R %u/%u/%u | zero answers L/flat/R %u/%u/%u | forced visible %u | predication L/flat/R %u/%u/%u dropped %u",
        mode.load(), created[1].load(), created[2].load(), ended[0].load(), ended[1].load(), ended[2].load(), zero[0].load(), zero[1].load(), zero[2].load(),
        forced.load(), predSet[0].load(), predSet[1].load(), predSet[2].load(), predDropped.load());
    BVR_LOG("[ac4 occ] value %llu | OCCUNION hit %u miss %u no-pair %u | non-zero answers L <16/<256/<4096/more %u/%u/%u/%u R %u/%u/%u/%u",
        forcedValue.load(), unionHit.load(), unionMiss.load(), unionNoPair.load(), nzBucket[0][0].load(), nzBucket[0][1].load(), nzBucket[0][2].load(), nzBucket[0][3].load(),
        nzBucket[1][0].load(), nzBucket[1][1].load(), nzBucket[1][2].load(), nzBucket[1][3].load());
}
bool query_open() { return t_open != nullptr; }
void on_draw(unsigned count, unsigned ph, unsigned vh) { if (t_open) name_open(count, ph, vh); }
}
