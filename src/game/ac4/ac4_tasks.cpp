// AC4VR TASKS (2026-11-22, B6): the engine's task graph, per named task, on held (left) vs update (right) frames.
// Birds / far people are missing in the RIGHT eye (JJ). The census of draws showed right-eye frames issue ~20 % fewer draws
// (B3) and `hold off` brings them back (B1 D), so the hold removes them. The engine runs one frame as a graph of named tasks:
// every node gets one signal per finished predecessor, "run" (0xA10330) or "skip" (0xA103B0); the LAST signal decides (A10330:
// schedule the node's work; A103B0: vfunc +0x30). The nine "...WorldIsPausedBranch" nodes (0xA41EF0) call the world update
// condition 0x5698C0 (our cond_h) and skip their subgraph when it says paused. Node name: char* at node +0xB0 (SetName 0xA10250).
// STATIC: ac4vr/re/ac4dis.py, AC4_PLAN.md "B6".
//  - census: per task name, run / skip signals on held vs update frames -> which named tasks the hold removes.
//  - heldrun: chosen task names are signalled RUN instead of skip on held frames (the candidate fix: let the tasks that feed
//    the renderer's next list - e.g. FakeCrowdUpdate, graphic component updates - run without the simulation branches).
#include "game/ac4/ac4_tasks.h"
#include "game/ac4/native_stereo.h"
#include "core/util/log.h"
#include <windows.h>
#include <MinHook.h>
#include <atomic>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <map>

namespace bvr::ac4::tasks {
namespace {
constexpr uintptr_t kRunSig  = 0xA10330;   // node signal "run"  (thiscall node, ctx), ret 4
constexpr uintptr_t kSkipSig = 0xA103B0;   // node signal "skip" (thiscall node, ctx), ret 4
constexpr unsigned  kName = 0xB0;
uintptr_t base{};
uintptr_t va(uintptr_t s) { return base + s - 0x400000; }
bool rd(const void* p, void* o, size_t n) { __try { memcpy(o, p, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
bool sig_ok(uintptr_t at, const char* hex) {
    unsigned char want[24]{}, have[24]{}; const size_t n = strlen(hex) / 2;
    for (size_t i = 0; i < n; ++i) { unsigned v; sscanf_s(hex + 2 * i, "%2x", &v); want[i] = (unsigned char)v; }
    return rd(reinterpret_cast<void*>(at), have, n) && !memcmp(want, have, n);
}
using Sig_t = void(__fastcall*)(void* node, void* edx, void* ctx);
Sig_t runO{}, skipO{};

struct Node { void* p; char name[56]; volatile LONG n[2][2]; };   // n[kind 0 held / 1 update][0 run / 1 skip]
constexpr unsigned kSlots = 4096;
Node table[kSlots]{}; unsigned used{}; SRWLOCK lock = SRWLOCK_INIT;
void read_name(void* node, char* out, size_t cap) {
    const char* nm = nullptr; out[0] = 0;
    if (!rd(static_cast<char*>(node) + kName, &nm, 4) || !nm) { strcpy_s(out, cap, "?"); return; }
    char tmp[56]{}; if (!rd(nm, tmp, sizeof tmp - 1)) { strcpy_s(out, cap, "?"); return; }
    size_t i = 0; for (; i < sizeof tmp - 1 && tmp[i]; ++i) if (tmp[i] < 0x20 || tmp[i] > 0x7E) { strcpy_s(out, cap, "?"); return; }
    tmp[i] = 0; strcpy_s(out, cap, tmp);
}
unsigned slot_of(void* p) { return unsigned((uintptr_t(p) >> 3) * 2654435761u) & (kSlots - 1); }
Node* find(void* p) {
    unsigned h = slot_of(p);
    AcquireSRWLockShared(&lock);
    for (unsigned i = 0; i < kSlots; ++i, h = (h + 1) & (kSlots - 1)) { if (table[h].p == p) { ReleaseSRWLockShared(&lock); return &table[h]; } if (!table[h].p) break; }
    ReleaseSRWLockShared(&lock);
    AcquireSRWLockExclusive(&lock);
    h = slot_of(p); Node* r = nullptr;
    if (used < kSlots * 3 / 4) for (unsigned i = 0; i < kSlots; ++i, h = (h + 1) & (kSlots - 1)) {
        if (table[h].p == p) { r = &table[h]; break; }
        if (!table[h].p) { read_name(p, table[h].name, sizeof table[h].name); memset((void*)table[h].n, 0, sizeof table[h].n); table[h].p = p; ++used; r = &table[h]; break; }
    }
    ReleaseSRWLockExclusive(&lock);
    return r;
}

std::atomic<bool> census{false};
SRWLOCK forceLock = SRWLOCK_INIT; std::vector<std::string> forced;   // task names (exact, case-insensitive; "Name*" = prefix)
std::atomic<bool> anyForced{false}; std::atomic<unsigned> forcedRuns{}, forcedFrames{};
bool name_forced(const char* nm) {
    AcquireSRWLockShared(&forceLock); bool hit = false;
    for (const auto& f : forced) { const size_t n = f.size();
        if (n && f[n - 1] == '*') { if (!_strnicmp(nm, f.c_str(), n - 1)) { hit = true; break; } }
        else if (!_stricmp(nm, f.c_str())) { hit = true; break; } }
    ReleaseSRWLockShared(&forceLock); return hit;
}
void note(void* node, int kind, int skip) {
    if (kind < 0) return; Node* n = find(node); if (n) InterlockedIncrement(&n->n[kind][skip]);
}
void __fastcall run_h(void* node, void* edx, void* ctx) {
    if (census.load(std::memory_order_relaxed)) note(node, bvr::aa::native::task_frame_kind(), 0);
    runO(node, edx, ctx);
}
void __fastcall skip_h(void* node, void* edx, void* ctx) {
    const bool c = census.load(std::memory_order_relaxed), f = anyForced.load(std::memory_order_relaxed);
    if (c || f) {
        const int kind = bvr::aa::native::task_frame_kind();
        if (f && kind == 0) { Node* n = find(node); if (n && name_forced(n->name)) { ++forcedRuns; if (c) InterlockedIncrement(&n->n[0][0]); runO(node, edx, ctx); return; } }
        if (c) note(node, kind, 1);
    }
    skipO(node, edx, ctx);
}

struct Sum { long n[2][2]{}; unsigned nodes{}; };
std::map<std::string, Sum> summarise() {
    std::map<std::string, Sum> m;
    AcquireSRWLockShared(&lock);
    for (const auto& t : table) if (t.p) { Sum& s = m[t.name]; ++s.nodes; for (int k = 0; k < 2; ++k) for (int j = 0; j < 2; ++j) s.n[k][j] += t.n[k][j]; }
    ReleaseSRWLockShared(&lock);
    return m;
}
void report(bool all) {
    const auto m = summarise();
    struct E { std::string nm; Sum s; long d; };
    std::vector<E> v; for (const auto& [k, s] : m) v.push_back({k, s, (s.n[1][0] - s.n[0][0])});
    BVR_LOG("[ac4 tasks] %zu task names (%u nodes); signals RUN/SKIP on held (L) vs update (R) frames%s", v.size(), used, all ? " - ALL:" : "; tasks the hold stops (R runs > L runs):");
    if (all) { for (const auto& e : v) BVR_LOG("[ac4 tasks]   %-44s x%-2u L run %6ld skip %6ld | R run %6ld skip %6ld", e.nm.c_str(), e.s.nodes, e.s.n[0][0], e.s.n[0][1], e.s.n[1][0], e.s.n[1][1]); return; }
    std::sort(v.begin(), v.end(), [](const E& a, const E& b) { return a.d > b.d; });
    unsigned shown = 0;
    for (const auto& e : v) { if (shown >= 60 || e.d <= 0 || e.s.n[1][0] < 8 || e.s.n[0][0] * 4 > e.s.n[1][0] * 3) continue; ++shown;
        BVR_LOG("[ac4 tasks]   %-44s x%-2u L run %6ld skip %6ld | R run %6ld skip %6ld", e.nm.c_str(), e.s.nodes, e.s.n[0][0], e.s.n[0][1], e.s.n[1][0], e.s.n[1][1]); }
    if (!shown) BVR_LOG("[ac4 tasks]   (none yet)");
}
} // namespace

bool install() {
    base = uintptr_t(GetModuleHandleW(nullptr));
    if (!sig_ok(va(kRunSig), "53568bf1578d7e048bcf") || !sig_ok(va(kSkipSig), "558bec51568bf18d4654")) { BVR_LOG("[ac4 tasks] signal signature mismatch - task census off"); return false; }
    bool ok = MH_CreateHook((void*)va(kRunSig), (void*)run_h, (void**)&runO) == MH_OK && MH_CreateHook((void*)va(kSkipSig), (void*)skip_h, (void**)&skipO) == MH_OK;
    if (ok) { MH_QueueEnableHook((void*)va(kRunSig)); MH_QueueEnableHook((void*)va(kSkipSig)); ok = MH_ApplyQueued() == MH_OK; }
    BVR_LOG("[ac4 tasks] task signal hooks %s (census: aa tasks census on; held-frame run: aa tasks heldrun <name>[,<name>] | off)", ok ? "installed" : "FAILED");
    return ok;
}
void status() {
    if (anyForced.load()) { std::string s; AcquireSRWLockShared(&forceLock); for (const auto& f : forced) { if (!s.empty()) s += ","; s += f; } ReleaseSRWLockShared(&forceLock);
        BVR_LOG("[ac4 tasks] HELDRUN %s: skip signals turned into run on held frames %u", s.c_str(), forcedRuns.load()); }
    if (census.load()) report(false);
}
bool command(const char* a) {
    if (!_stricmp(a, "census on")) { AcquireSRWLockExclusive(&lock); for (auto& t : table) memset((void*)t.n, 0, sizeof t.n); ReleaseSRWLockExclusive(&lock); census = true; BVR_LOG("[ac4 tasks] census on (reset)"); return true; }
    if (!_stricmp(a, "census off")) { census = false; BVR_LOG("[ac4 tasks] census off"); return true; }
    if (!_stricmp(a, "dump")) { report(true); return true; }
    if (!_stricmp(a, "report")) { report(false); return true; }
    if (!_stricmp(a, "heldrun off")) { AcquireSRWLockExclusive(&forceLock); forced.clear(); ReleaseSRWLockExclusive(&forceLock); anyForced = false; BVR_LOG("[ac4 tasks] HELDRUN off: held frames skip as the hold decides"); return true; }
    if (!_strnicmp(a, "heldrun ", 8)) {
        std::vector<std::string> list; std::string cur;
        for (const char* p = a + 8;; ++p) { if (!*p || *p == ',' || *p == ' ') { if (!cur.empty()) list.push_back(cur); cur.clear(); if (!*p) break; } else cur += *p; }
        AcquireSRWLockExclusive(&forceLock); forced = list; ReleaseSRWLockExclusive(&forceLock); anyForced = !list.empty(); forcedRuns = 0;
        BVR_LOG("[ac4 tasks] HELDRUN on: %s run on held frames (%zu names)", a + 8, list.size()); return true;
    }
    return false;
}
} // namespace bvr::ac4::tasks
