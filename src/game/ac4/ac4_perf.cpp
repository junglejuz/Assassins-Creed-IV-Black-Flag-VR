// AC4VR 2026-11-24: copied from acbvr (P1-P4 instruments) for the AC4 native-stereo frame-rate audit; the ACB job-wait hooks check the
// game bytes first and refuse here (AC4 job system differs). Wiring: present = our on_present work, frame_begin = eye camera start.
// ACBVR PERF AUDIT P1 - see acb_perf.h. Ported from ACUVR prof.cpp / perf.cpp (U19), rebuilt for a 32-bit process.
// Looked up: notes/PERF_AUDIT.md; playbook 19 "three ledgers" + #blocking-wait-floor, PERF-006 (b955f224).
#include "game/ac4/acb_perf.h"
#include "core/util/log.h"
#include "core/vr/openxr_runtime.h"
#include <dbghelp.h>
#include <MinHook.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <timeapi.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#pragma comment(lib, "winmm.lib")

namespace bvr::acb::perf {

double now_ms()
{
    static const double scale = [] { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return 1000.0 / static_cast<double>(f.QuadPart); }();
    LARGE_INTEGER c{}; QueryPerformanceCounter(&c); return static_cast<double>(c.QuadPart) * scale;
}

namespace {

std::atomic<bool> g_on{true}, g_waits{true};
std::atomic<uint64_t> g_span_us[kSpanCount]{}, g_span_n[kSpanCount]{};
const char* kSpanNames[kSpanCount] = {"lens blit", "stock copies", "DLSS input render", "DLSS hand-off (process)", "HUD compose", "finish left (DLSS)", "publish HUD", "colour hand-off", "desktop mirror", "DLSS input mutexes+copy", "DLSS motion vectors", "DLSS output copy", "desktop window Present"};
std::atomic<bool> g_jobwaiting{false}, g_prof_waitonly{false};
std::atomic<double> g_jobtime_until{0}; std::atomic<unsigned> g_pair_counter{0}; void jobtime_report();
thread_local double t_presentMs = 0;   // v3c: time this thread spent inside our Present hook (so a job can subtract it)   // P3 JOBTIME
std::atomic<int> g_jobwait_state{0};   // 0 not tried, 1 installed, -1 refused
void jobwait_install();   // P2: render thread asleep in the engine job-group wait; profiler samples only then

// ------------------------------------------------------------------------------------------------ STAGE LEDGER
struct Acc { double sum = 0, max = 0; unsigned n = 0; void add(double v) { if (v < 0 || v > 5000) return; sum += v; ++n; if (v > max) max = v; } double avg() const { return n ? sum / n : 0; } };
std::mutex g_m;
// P1 run 1 (sim): the engine's camera update for an eye (hud9::begin_eye) runs about ONE FRAME before that eye's Present, so
// spans are measured on the RENDER thread only: Present returned -> first D3D call of the next frame (idle) -> Present (submit)
// -> our Present work. lead = camera update -> Present of the same eye (pipeline depth, for reference only).
Acc g_gap[2], g_submit[2], g_present[2], g_lead[2], g_pair;
double g_begin_at[2]{}, g_enter_at = 0, g_last_exit = 0, g_last_pair = 0;
std::atomic<double> g_first_at{0};
unsigned g_pairs = 0, g_flat = 0;
std::atomic<DWORD> g_render_tid{0};
char g_mark[64] = "-";
// event trace: `perf trace` records the next 40 ledger events with their thread
struct Ev { char kind; int eye; DWORD tid; double t; };
Ev g_ev[40]; std::atomic<int> g_ev_n{-1};
void trace(char kind, int eye, double t)
{
    const int i = g_ev_n.load(std::memory_order_relaxed);
    if (i < 0 || i >= 40) return;
    g_ev[i] = {kind, eye, GetCurrentThreadId(), t};
    if (g_ev_n.fetch_add(1) + 1 == 40) {
        std::string s; char b[64];
        for (int k = 0; k < 40; ++k) { std::snprintf(b, sizeof b, " %c%+d@%lu:%.2f", g_ev[k].kind, g_ev[k].eye, g_ev[k].tid, g_ev[k].t - g_ev[0].t); s += b; }
        BVR_LOG("[acb perf trace] B=camera update(eye) F=first D3D call P=Present enter X=Present exit, eye, tid, ms:%s", s.c_str());
    }
}
double g_window_at = 0;
HANDLE g_render_h = nullptr; uint64_t g_render_cpu0 = 0;

// ------------------------------------------------------------------------------------------------ WAIT LEDGER
// [eye L, R, other][kind]; micros as integers so any thread can add without a lock
std::atomic<uint64_t> g_wait_us[3][kWaitCount]{}, g_wait_calls[3][kWaitCount]{}, g_wait_notready[3][kWaitCount]{};
const char* kWaitNames[kWaitCount] = {"occlusion GetData", "event GetData", "GetRenderTargetData", "ENGINE JOB-GROUP WAIT", "OUR colour/HUD hand-off drain", "OUR depth hand-off drain", "OUR DLSS result wait"};

uint64_t thread_cpu_100ns(HANDLE h)
{
    FILETIME c, e, k, u;
    if (!h || !GetThreadTimes(h, &c, &e, &k, &u)) return 0;
    return ((static_cast<uint64_t>(k.dwHighDateTime) << 32) | k.dwLowDateTime) + ((static_cast<uint64_t>(u.dwHighDateTime) << 32) | u.dwLowDateTime);
}

// ------------------------------------------------------------------------------------------------ PROF (x86)
struct Mod { uintptr_t base = 0, end = 0; uintptr_t code_lo[8]{}, code_hi[8]{}; int ncode = 0; char name[64]{}; bool game = false, ours = false; };
std::vector<Mod> g_mods;
std::atomic<bool> g_prof_busy{false};

void build_modules()
{
    g_mods.clear();
    HMODULE hm[512]; DWORD need = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), hm, sizeof hm, &need)) return;
    const DWORD n = std::min<DWORD>(need / sizeof(HMODULE), 512);
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&build_modules), &self);
    for (DWORD i = 0; i < n; ++i) {
        MODULEINFO mi{};
        if (!K32GetModuleInformation(GetCurrentProcess(), hm[i], &mi, sizeof mi)) continue;
        Mod m; m.base = reinterpret_cast<uintptr_t>(mi.lpBaseOfDll); m.end = m.base + mi.SizeOfImage;
        char path[MAX_PATH]{}; GetModuleFileNameA(hm[i], path, MAX_PATH);
        const char* b = std::strrchr(path, '\\'); strncpy_s(m.name, b ? b + 1 : path, _TRUNCATE);
        m.game = hm[i] == GetModuleHandleW(nullptr); m.ours = hm[i] == self;
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(m.base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(m.base + dos->e_lfanew);
        const auto* sec = IMAGE_FIRST_SECTION(nt);
        for (unsigned s = 0; s < nt->FileHeader.NumberOfSections && m.ncode < 8; ++s)
            if (sec[s].Characteristics & IMAGE_SCN_MEM_EXECUTE) { m.code_lo[m.ncode] = m.base + sec[s].VirtualAddress; m.code_hi[m.ncode] = m.code_lo[m.ncode] + std::max(sec[s].Misc.VirtualSize, sec[s].SizeOfRawData); ++m.ncode; }
        g_mods.push_back(m);
    }
    std::sort(g_mods.begin(), g_mods.end(), [](const Mod& a, const Mod& b) { return a.base < b.base; });
}

const Mod* find_mod(uintptr_t a)
{
    size_t lo = 0, hi = g_mods.size();
    while (lo < hi) { const size_t k = (lo + hi) / 2; if (g_mods[k].end <= a) lo = k + 1; else hi = k; }
    return lo < g_mods.size() && a >= g_mods[lo].base && a < g_mods[lo].end ? &g_mods[lo] : nullptr;
}
bool in_code(const Mod* m, uintptr_t a) { if (!m) return false; for (int i = 0; i < m->ncode; ++i) if (a >= m->code_lo[i] + 8 && a < m->code_hi[i]) return true; return false; }

// a return address: the bytes before it are a CALL (E8 rel32, FF /2 in its register / memory / SIB / disp forms)
bool after_call(uintptr_t a)
{
    __try {
        const auto* p = reinterpret_cast<const unsigned char*>(a);
        if (p[-5] == 0xE8) return true;
        auto ff2 = [](unsigned char modrm) { return (modrm & 0x38) == 0x10; };
        if (p[-2] == 0xFF && ff2(p[-1]) && ((p[-1] >> 6) == 3 || ((p[-1] >> 6) == 0 && (p[-1] & 7) != 4 && (p[-1] & 7) != 5))) return true;
        if (p[-3] == 0xFF && ff2(p[-2]) && (p[-2] >> 6) == 1 && (p[-2] & 7) != 4) return true;                  // [reg+disp8]
        if (p[-3] == 0xFF && ff2(p[-2]) && (p[-2] >> 6) == 0 && (p[-2] & 7) == 4) return true;                  // [SIB]
        if (p[-4] == 0xFF && ff2(p[-3]) && (p[-3] >> 6) == 1 && (p[-3] & 7) == 4) return true;                  // [SIB+disp8]
        if (p[-6] == 0xFF && ff2(p[-5]) && ((p[-5] >> 6) == 2 || ((p[-5] >> 6) == 0 && (p[-5] & 7) == 5)) && (p[-5] & 7) != 4) return true;   // [reg+disp32] / [disp32]
        if (p[-7] == 0xFF && ff2(p[-6]) && (p[-6] >> 6) == 2 && (p[-6] & 7) == 4) return true;                  // [SIB+disp32]
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return false;
}

// x86 function start without unwind tables: MSVC pads between functions with INT3 (CC) to 16 bytes. Walk back to the
// first 16-byte boundary preceded by CC; give up after 8 KB (then 256-byte bucket). Heuristic, marked "~" in the report.
uintptr_t fn_start(uintptr_t a, bool& exact)
{
    exact = false;
    const Mod* m = find_mod(a);
    if (!m) return a;
    __try {
        for (uintptr_t p = a & ~uintptr_t(15); p + 8192 > a && p > m->base + 16; p -= 16) {
            const auto* b = reinterpret_cast<const unsigned char*>(p);
            if (b[-1] == 0xCC && (b[-2] == 0xCC || b[-2] == 0xC3 || b[-4] == 0xC2)) return p;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return a & ~uintptr_t(255);
}

bool g_sym_ready = false;
std::string fmt_addr(uintptr_t a, bool fn)
{
    char out[200];
    const Mod* m = find_mod(a);
    if (!m) { std::snprintf(out, sizeof out, "%08X", static_cast<unsigned>(a)); return out; }
    if (m->ours && g_sym_ready) {
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 160]{};
        auto* s = reinterpret_cast<SYMBOL_INFO*>(buf); s->SizeOfStruct = sizeof(SYMBOL_INFO); s->MaxNameLen = 160;
        DWORD64 disp = 0;
        if (SymFromAddr(GetCurrentProcess(), a, &disp, s)) {
            if (fn) std::snprintf(out, sizeof out, "acbvr!%s", s->Name);
            else std::snprintf(out, sizeof out, "acbvr!%s+%llX", s->Name, static_cast<unsigned long long>(disp));
            return out;
        }
    }
    if (m->game) { std::snprintf(out, sizeof out, "ACB!%06X", static_cast<unsigned>(a - m->base + 0x400000)); return out; }   // static VA (Ghidra / re/ACBSP.exe.unpacked.exe)
    std::snprintf(out, sizeof out, "%s+%X", m->name, static_cast<unsigned>(a - m->base));
    return out;
}
// "self" key: our module by PDB symbol (its address = the symbol's), others by the padding heuristic
uintptr_t self_key(uintptr_t a, bool& exact)
{
    const Mod* m = find_mod(a);
    if (m && m->ours && g_sym_ready) {
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 8]{};
        auto* s = reinterpret_cast<SYMBOL_INFO*>(buf); s->SizeOfStruct = sizeof(SYMBOL_INFO); s->MaxNameLen = 1;
        DWORD64 disp = 0;
        if (SymFromAddr(GetCurrentProcess(), a, &disp, s)) { exact = true; return static_cast<uintptr_t>(s->Address); }
    }
    return fn_start(a, exact);
}

constexpr int kDepth = 16;
struct Sample { uint8_t ti, n; uint32_t cyc; uint32_t eip; uint32_t ret[kDepth]; };
struct Target { DWORD tid; HANDLE h; uintptr_t lo, hi; uint64_t last_cyc, cpu0; uintptr_t start; };

using NtQIT_t = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
NtQIT_t ntqit() { static auto f = reinterpret_cast<NtQIT_t>(GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread")); return f; }

bool stack_bounds(HANDLE h, uintptr_t& lo, uintptr_t& hi)
{
    struct TBI { LONG ExitStatus; PVOID TebBaseAddress; ULONG_PTR c1, c2; ULONG_PTR AffinityMask; LONG Priority, BasePriority; } tbi{};
    if (!ntqit() || ntqit()(h, 0, &tbi, sizeof tbi, nullptr) != 0 || !tbi.TebBaseAddress) return false;
    const auto* tib = static_cast<const NT_TIB*>(tbi.TebBaseAddress);
    hi = reinterpret_cast<uintptr_t>(tib->StackBase); lo = reinterpret_cast<uintptr_t>(tib->StackLimit);
    lo = lo > 0x100000 ? lo - 0x100000 : 0;
    return hi > lo;
}

std::vector<DWORD> busiest_threads(int count, int ms)
{
    const DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
    std::vector<std::pair<DWORD, HANDLE>> all;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return {};
    THREADENTRY32 te{sizeof te};
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
        if (te.th32OwnerProcessID == pid && te.th32ThreadID != self)
            if (HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID)) all.push_back({te.th32ThreadID, h});
    CloseHandle(snap);
    std::vector<uint64_t> t0(all.size());
    for (size_t i = 0; i < all.size(); ++i) t0[i] = thread_cpu_100ns(all[i].second);
    Sleep(ms);
    std::vector<std::pair<uint64_t, DWORD>> d;
    for (size_t i = 0; i < all.size(); ++i) { d.push_back({thread_cpu_100ns(all[i].second) - t0[i], all[i].first}); CloseHandle(all[i].second); }
    std::sort(d.begin(), d.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::string line;
    for (size_t i = 0; i < d.size() && i < 10; ++i) { char b[48]; std::snprintf(b, sizeof b, " %lu:%.0f%%", d[i].second, d[i].first * 1e-4 / ms * 100.0); line += b; }
    BVR_LOG("[acb prof] busiest threads over %d ms (tid:%% of a core):%s | render thread %lu", ms, line.c_str(), g_render_tid.load());
    std::vector<DWORD> out;
    for (int i = 0; i < count && i < static_cast<int>(d.size()); ++i) out.push_back(d[i].second);
    return out;
}

uint32_t g_stackcopy[1024];
int sample_stack(HANDLE h, uintptr_t lo, uintptr_t hi, Sample& s)
{
    CONTEXT c{}; c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    if (SuspendThread(h) == static_cast<DWORD>(-1)) return -1;
    size_t words = 0;
    if (GetThreadContext(h, &c)) {
        s.eip = c.Eip;
        const uintptr_t sp = c.Esp;
        if (sp >= lo && sp < hi) {
            words = std::min<size_t>(1024, (hi - sp) / 4);
            __try { std::memcpy(g_stackcopy, reinterpret_cast<const void*>(sp), words * 4); } __except (EXCEPTION_EXECUTE_HANDLER) { words = 0; }
        }
    } else s.eip = 0;
    ResumeThread(h);   // nothing allocated or locked while the thread was held
    s.n = 0;
    for (size_t i = 0; i < words && s.n < kDepth; ++i) {
        const uintptr_t a = g_stackcopy[i];
        const Mod* m = find_mod(a);
        if (m && in_code(m, a) && after_call(a)) s.ret[s.n++] = static_cast<uint32_t>(a);
    }
    return s.eip ? 1 : 0;
}

void prof_run(int seconds, std::vector<DWORD> tids)
{
    build_modules();
    const bool waitOnly = g_prof_waitonly.load();
    if (tids.empty()) {
        tids = busiest_threads(waitOnly ? 13 : 4, 300);
        const DWORD r = g_render_tid.load();
        if (waitOnly) tids.erase(std::remove(tids.begin(), tids.end(), r), tids.end());   // the workers, not the waiting render thread
        else if (r && std::find(tids.begin(), tids.end(), r) == tids.end()) tids.push_back(r);
    }
    std::vector<Target> tg;
    for (DWORD id : tids) {
        HANDLE h = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION, FALSE, id);
        if (!h) continue;
        Target t{id, h, 0, 0, 0, 0, 0};
        if (!stack_bounds(h, t.lo, t.hi)) { CloseHandle(h); continue; }
        ULONG64 cyc = 0; QueryThreadCycleTime(h, &cyc); t.last_cyc = cyc; t.cpu0 = thread_cpu_100ns(h);
        if (ntqit()) ntqit()(h, 9 /*ThreadQuerySetWin32StartAddress*/, &t.start, sizeof t.start, nullptr);
        tg.push_back(t);
        if (tg.size() >= (waitOnly ? 12u : 8u)) break;
    }
    if (tg.empty()) { BVR_LOG("[acb prof] no thread could be opened"); g_prof_busy = false; return; }
    const size_t cap = 300000;
    auto* buf = static_cast<Sample*>(VirtualAlloc(nullptr, cap * sizeof(Sample), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!buf) { BVR_LOG("[acb prof] no memory"); for (auto& t : tg) CloseHandle(t.h); g_prof_busy = false; return; }
    BVR_LOG("[acb prof] sampling %zu thread(s) for %d s (~1 kHz each)%s, mark %s", tg.size(), seconds, waitOnly ? " ONLY while the render thread waits for an engine job group" : "", g_mark);
    timeBeginPeriod(1);
    size_t ns = 0;
    const double t_start = now_ms(), t_end = t_start + seconds * 1000.0;
    while (now_ms() < t_end && ns + tg.size() < cap) {
        if (waitOnly && !g_jobwaiting.load(std::memory_order_relaxed)) { YieldProcessor(); continue; }   // spins one core during the test only
        for (uint32_t i = 0; i < tg.size(); ++i) {
            Target& t = tg[i];
            ULONG64 cyc = 0; QueryThreadCycleTime(t.h, &cyc);
            Sample& s = buf[ns]; s.ti = static_cast<uint8_t>(i);
            const uint64_t d = cyc - t.last_cyc; s.cyc = d > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(d); t.last_cyc = cyc;
            if (sample_stack(t.h, t.lo, t.hi, s) > 0) ++ns;
        }
        Sleep(1);
    }
    timeEndPeriod(1);
    const double secs = (now_ms() - t_start) / 1000.0;

    // ---- aggregate with every thread running again; our own module's names from its PDB
    // only our own module's PDB (never invade every module: no symbol-server look-ups from inside the game)
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS);
    g_sym_ready = SymInitialize(GetCurrentProcess(), nullptr, FALSE) != FALSE;
    if (g_sym_ready) {
        bool loaded = false;
        for (const Mod& m : g_mods) if (m.ours) {
            wchar_t p[MAX_PATH]{}; HMODULE hm = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(m.base), &hm);
            GetModuleFileNameW(hm, p, MAX_PATH);
            loaded = SymLoadModuleExW(GetCurrentProcess(), nullptr, p, nullptr, m.base, static_cast<DWORD>(m.end - m.base), nullptr, 0) != 0;
        }
        if (!loaded) { SymCleanup(GetCurrentProcess()); g_sym_ready = false; }
    }
    BVR_LOG("[acb prof] acbvr.dll symbols %s", g_sym_ready ? "loaded" : "unavailable (addresses only)");
    wchar_t dir[MAX_PATH]; swprintf_s(dir, L"%s\\captures", log::data_dir()); CreateDirectoryW(dir, nullptr);
    wchar_t path[MAX_PATH]; swprintf_s(path, L"%s\\prof_%llu.txt", dir, static_cast<unsigned long long>(GetTickCount64()));
    FILE* f = nullptr; _wfopen_s(&f, path, L"w");
    if (f && waitOnly) std::fprintf(f, "WAIT-ONLY MODE: worker threads sampled only while the render thread sleeps in the engine job-group wait = the jobs on the critical path.\n");
    if (f) std::fprintf(f, "AC4VR PROF %.1f s, %zu samples, mark %s.\nwall %% = share of samples (where the thread IS, waiting included); cpu %% = share of the CPU cycles it used.\n"
                           "ACB!<VA> = static address in re/ACBSP.exe.unpacked.exe (Ghidra). ~ = function start guessed from INT3 padding.\n"
                           "Stacks come from a scan for return addresses: a stale one can appear, so inclusive shares are upper bounds.\n", secs, ns, g_mark);
    for (uint32_t ti = 0; ti < tg.size(); ++ti) {
        Target& t = tg[ti];
        const double cpu_pct = (thread_cpu_100ns(t.h) - t.cpu0) * 1e-4 / (secs * 1000.0) * 100.0;
        struct W { double wall = 0, cpu = 0; };
        std::unordered_map<std::string, W> by_mod;
        std::unordered_map<uintptr_t, W> self, incl, sites; std::unordered_map<uintptr_t, bool> exact;
        struct St { W w; uintptr_t fn[6]{}; };
        std::unordered_map<uint64_t, St> stacks;
        double n_samp = 0, total = 0, ours_any_w = 0, ours_any_c = 0, ours_top_w = 0, ours_top_c = 0;
        for (size_t k = 0; k < ns; ++k) {
            const Sample& s = buf[k];
            if (s.ti != ti) continue;
            const double c = s.cyc; n_samp += 1; total += c;
            const Mod* m = find_mod(s.eip);
            W& bm = by_mod[m ? m->name : "(no module)"]; bm.wall += 1; bm.cpu += c;
            bool ex = false; const uintptr_t top = self_key(s.eip, ex); exact[top] = ex;
            self[top].wall += 1; self[top].cpu += c;
            bool ours = m && m->ours;
            if (ours) { ours_top_w += 1; ours_top_c += c; }
            uintptr_t seen[kDepth + 1]; int nseen = 0; seen[nseen++] = top;
            St key; key.fn[0] = top; uint64_t hsh = 1469598103934665603ull ^ top;
            incl[top].wall += 1; incl[top].cpu += c;
            for (int d = 0; d < s.n; ++d) {
                const uintptr_t ra = s.ret[d];
                const Mod* rm = find_mod(ra); if (rm && rm->ours) ours = true;
                if (d == 0) { sites[ra].wall += 1; sites[ra].cpu += c; }
                bool e2 = false; const uintptr_t fs = self_key(ra, e2); exact[fs] = e2;
                bool dup = false; for (int q = 0; q < nseen; ++q) if (seen[q] == fs) { dup = true; break; }
                if (!dup && nseen <= kDepth) { seen[nseen++] = fs; incl[fs].wall += 1; incl[fs].cpu += c; }
                if (d < 5) { key.fn[d + 1] = ra; hsh = (hsh ^ ra) * 1099511628211ull; }
            }
            if (ours) { ours_any_w += 1; ours_any_c += c; }
            St& e = stacks[hsh]; if (!e.fn[0]) std::memcpy(e.fn, key.fn, sizeof e.fn); e.w.wall += 1; e.w.cpu += c;
        }
        if (n_samp <= 0) continue;
        if (total <= 0) total = 1;
        auto sorted = [](const auto& mp, size_t n) {
            using K = typename std::decay_t<decltype(mp)>::key_type;
            std::vector<std::pair<W, K>> v; for (auto& [k, w] : mp) v.push_back({w, k});
            std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first.wall > b.first.wall; }); if (v.size() > n) v.resize(n); return v; };
        std::string modline;
        for (auto& [w, name] : sorted(by_mod, 6)) { char b[120]; std::snprintf(b, sizeof b, " %s %.0f%%/%.0f%%", name.c_str(), w.wall / n_samp * 100, w.cpu / total * 100); modline += b; }
        BVR_LOG("[acb prof] thread %lu%s: %.0f %% of a core | by module wall/cpu:%s | acbvr.dll on top %.0f%%/%.0f%%, anywhere on the stack %.0f%%/%.0f%%",
                t.tid, t.tid == g_render_tid.load() ? " (RENDER/Present)" : "", cpu_pct, modline.c_str(),
                ours_top_w / n_samp * 100, ours_top_c / total * 100, ours_any_w / n_samp * 100, ours_any_c / total * 100);
        if (!f) continue;
        std::fprintf(f, "\n==== thread %lu%s start %s | %.0f %% of a core | %.0f samples | acbvr.dll on top %.1f %% wall / %.1f %% cpu, anywhere on the stack %.1f %% / %.1f %%\n",
                     t.tid, t.tid == g_render_tid.load() ? " (RENDER thread: calls Present)" : "", fmt_addr(t.start, false).c_str(), cpu_pct, n_samp,
                     ours_top_w / n_samp * 100, ours_top_c / total * 100, ours_any_w / n_samp * 100, ours_any_c / total * 100);
        std::fprintf(f, "-- by module (wall %% | cpu %%)\n");
        for (auto& [w, name] : sorted(by_mod, 20)) std::fprintf(f, "  %6.2f | %6.2f  %s\n", w.wall / n_samp * 100, w.cpu / total * 100, name.c_str());
        std::fprintf(f, "-- self: function on top of the stack (wall %% | cpu %%)\n");
        for (auto& [w, a] : sorted(self, 40)) std::fprintf(f, "  %6.2f | %6.2f  %s%s\n", w.wall / n_samp * 100, w.cpu / total * 100, exact[a] ? "" : "~", fmt_addr(a, exact[a]).c_str());
        std::fprintf(f, "-- inclusive: function anywhere on the stack (wall %% | cpu %%)\n");
        for (auto& [w, a] : sorted(incl, 50)) std::fprintf(f, "  %6.2f | %6.2f  %s%s\n", w.wall / n_samp * 100, w.cpu / total * 100, exact[a] ? "" : "~", fmt_addr(a, exact[a]).c_str());
        std::fprintf(f, "-- nearest call site (first return address on the stack; exact address)\n");
        for (auto& [w, a] : sorted(sites, 30)) std::fprintf(f, "  %6.2f | %6.2f  %s\n", w.wall / n_samp * 100, w.cpu / total * 100, fmt_addr(a, false).c_str());
        std::fprintf(f, "-- top stacks (top function < 5 return addresses)\n");
        std::vector<std::pair<double, const St*>> sv; for (auto& [h, e] : stacks) sv.push_back({e.w.wall, &e});
        std::sort(sv.begin(), sv.end(), [](auto& a, auto& b) { return a.first > b.first; });
        for (size_t i = 0; i < sv.size() && i < 25; ++i) {
            std::fprintf(f, "  %6.2f | %6.2f  ", sv[i].second->w.wall / n_samp * 100, sv[i].second->w.cpu / total * 100);
            for (int d = 0; d < 6 && sv[i].second->fn[d]; ++d) std::fprintf(f, "%s%s", d ? " < " : "", fmt_addr(sv[i].second->fn[d], d == 0 && exact[sv[i].second->fn[0]]).c_str());
            std::fprintf(f, "\n");
        }
        // P4: only the samples taken INSIDE OUR PRESENT WORK (a stack frame resolves to bridge present_inner): where our hand-off time goes
        if (t.tid != g_render_tid.load() || !g_sym_ready) continue;
        std::unordered_map<uintptr_t, bool> isPresent;
        auto present_frame = [&](uintptr_t key) {
            auto it = isPresent.find(key); if (it != isPresent.end()) return it->second;
            const std::string nm = fmt_addr(key, true); const bool yes = nm.find("present_inner") != std::string::npos;
            isPresent[key] = yes; return yes; };
        std::unordered_map<uintptr_t, W> pIncl, pSelf; std::unordered_map<std::string, W> pMod; double pN = 0, pCyc = 0;
        for (size_t k = 0; k < ns; ++k) {
            const Sample& s = buf[k]; if (s.ti != ti) continue;
            bool inside = false; uintptr_t keys[kDepth + 1]; int nk = 0; bool ex = false;
            keys[nk++] = self_key(s.eip, ex);
            for (int d = 0; d < s.n; ++d) { bool e2 = false; keys[nk++] = self_key(s.ret[d], e2); }
            for (int q = 0; q < nk && !inside; ++q) inside = present_frame(keys[q]);
            if (!inside) continue;
            const double c = s.cyc; pN += 1; pCyc += c;
            pSelf[keys[0]].wall += 1; pSelf[keys[0]].cpu += c;
            const Mod* m = find_mod(s.eip); W& bm = pMod[m ? m->name : "(no module)"]; bm.wall += 1; bm.cpu += c;
            for (int q = 0; q < nk; ++q) { bool dup = false; for (int r = 0; r < q; ++r) if (keys[r] == keys[q]) { dup = true; break; } if (!dup) { pIncl[keys[q]].wall += 1; pIncl[keys[q]].cpu += c; } }
        }
        if (pN <= 0) continue;
        if (pCyc <= 0) pCyc = 1;
        std::fprintf(f, "\n==== INSIDE OUR PRESENT WORK (render thread): %.0f samples = %.1f %% of the thread's wall time. Shares below are of THIS subset.\n", pN, pN / n_samp * 100);
        std::fprintf(f, "-- by module (wall %% | cpu %%)\n");
        for (auto& [w, name] : sorted(pMod, 12)) std::fprintf(f, "  %6.2f | %6.2f  %s\n", w.wall / pN * 100, w.cpu / pCyc * 100, name.c_str());
        std::fprintf(f, "-- self\n");
        for (auto& [w, a] : sorted(pSelf, 40)) std::fprintf(f, "  %6.2f | %6.2f  %s\n", w.wall / pN * 100, w.cpu / pCyc * 100, fmt_addr(a, true).c_str());
        std::fprintf(f, "-- inclusive\n");
        for (auto& [w, a] : sorted(pIncl, 80)) std::fprintf(f, "  %6.2f | %6.2f  %s\n", w.wall / pN * 100, w.cpu / pCyc * 100, fmt_addr(a, true).c_str());
    }
    if (f) std::fclose(f);
    if (g_sym_ready) { SymCleanup(GetCurrentProcess()); g_sym_ready = false; }
    BVR_LOG("[acb prof] report written: %ls", path);
    VirtualFree(buf, 0, MEM_RELEASE);
    for (auto& t : tg) CloseHandle(t.h);
    g_prof_busy = false;
}

int slot(int eye) { return eye < 0 ? 0 : eye > 0 ? 1 : -1; }

} // namespace

bool on() { return g_on.load(std::memory_order_relaxed); }
bool waits_on() { return g_waits.load(std::memory_order_relaxed); }

void frame_begin(int eye)
{
    if (!on()) return;
    const int e = slot(eye);
    const double t = now_ms();
    trace('B', eye, t);
    if (e < 0) return;
    std::lock_guard<std::mutex> l(g_m);
    if (g_window_at <= 0) g_window_at = t;
    g_begin_at[e] = t;
}

void d3d_call()
{
    if (!on() || g_first_at.load(std::memory_order_relaxed) > 0 || GetCurrentThreadId() != g_render_tid.load(std::memory_order_relaxed)) return;
    const double t = now_ms(); g_first_at.store(t, std::memory_order_relaxed); trace('F', 0, t);
}

// waits seen on the render thread wait here until its Present says which eye the frame was
std::atomic<uint64_t> g_pend_us[kWaitCount]{}, g_pend_calls[kWaitCount]{}, g_pend_nr[kWaitCount]{};

void present_enter(int eye)
{
    if (!on()) return;
    const DWORD tid = GetCurrentThreadId();
    if (g_render_tid.load(std::memory_order_relaxed) != tid) g_render_tid = tid;
    if (g_jobwait_state.load(std::memory_order_relaxed) == 0) jobwait_install();
    const int e = slot(eye);
    const double t = now_ms();
    trace('P', eye, t);
    const double first = g_first_at.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> l(g_m);
        if (e >= 0) {
            if (first > 0) { if (g_last_exit > 0) g_gap[e].add(first - g_last_exit); g_submit[e].add(t - first); }
            if (g_begin_at[e] > 0) { g_lead[e].add(t - g_begin_at[e]); g_begin_at[e] = 0; }
        }
        g_enter_at = t;
    }
    const int b = e == 0 ? 0 : e == 1 ? 1 : 2;
    for (int k = 0; k < kWaitCount; ++k) {
        g_wait_us[b][k].fetch_add(g_pend_us[k].exchange(0), std::memory_order_relaxed);
        g_wait_calls[b][k].fetch_add(g_pend_calls[k].exchange(0), std::memory_order_relaxed);
        g_wait_notready[b][k].fetch_add(g_pend_nr[k].exchange(0), std::memory_order_relaxed);
    }
}

void present_exit(int eye)
{
    if (!on()) return;
    const int e = slot(eye);
    const double t = now_ms();
    trace('X', eye, t);
    std::lock_guard<std::mutex> l(g_m);
    if (e >= 0 && g_enter_at > 0) g_present[e].add(t - g_enter_at);
    if (g_enter_at > 0) t_presentMs += t - g_enter_at;   // v3c (render thread: present_exit runs where present_enter did)
    if (e < 0) ++g_flat;
    g_last_exit = t; g_enter_at = 0; g_first_at.store(0, std::memory_order_relaxed);
    if (e == 1) { if (g_last_pair > 0) g_pair.add(t - g_last_pair); g_last_pair = t; ++g_pairs; g_pair_counter.fetch_add(1, std::memory_order_relaxed); }

}

void span(int id, double ms)
{
    if (id < 0 || id >= kSpanCount || ms < 0) return;
    g_span_us[id].fetch_add(static_cast<uint64_t>(ms * 1000.0), std::memory_order_relaxed); g_span_n[id].fetch_add(1, std::memory_order_relaxed);
}

void wait(int kind, double ms, bool notReady)
{
    if (kind < 0 || kind >= kWaitCount || ms < 0) return;
    const uint64_t us = static_cast<uint64_t>(ms * 1000.0);
    if (GetCurrentThreadId() == g_render_tid.load(std::memory_order_relaxed)) {
        g_pend_us[kind].fetch_add(us, std::memory_order_relaxed); g_pend_calls[kind].fetch_add(1, std::memory_order_relaxed);
        if (notReady) g_pend_nr[kind].fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_wait_us[2][kind].fetch_add(us, std::memory_order_relaxed);   // another thread
    g_wait_calls[2][kind].fetch_add(1, std::memory_order_relaxed);
    if (notReady) g_wait_notready[2][kind].fetch_add(1, std::memory_order_relaxed);
}

// ------------------------------------------------------------------------------------------------ P3 JOBTIME
// Every engine job (render thread and the ~30 workers) runs at ONE site: the run-group loop 0xBECD80 calls the job's virtual Run
// (vtable +0x1C, this = job) at 0xBECE07..0xBECE0F. While `aa perf jobtime <s>` is armed, a MinHook detour there times each job,
// keyed by its Run function (static VA) with its RTTI class name, and remembers, per group (0xBECD80's [ebp-4]), the job that
// finished LAST. When the render thread wakes from a group wait (JOBWAIT), the wait is charged to that last job = the slow tail.
namespace {
std::atomic<int> g_jobtime_state{0};      // 0 not installed, 1 installed, -1 refused
uintptr_t g_job_after = 0;                // live 0xBECE10
void* g_job_tramp = nullptr;
struct JobAcc { uintptr_t fn = 0, work = 0; uint64_t n = 0, nRender = 0; double ms = 0, msRender = 0, msPresent = 0, max = 0, waitedMs = 0; uint64_t waited = 0; char name[72]{}; };
constexpr int kJobSlots = 1024;
JobAcc g_jobs[kJobSlots];
struct GroupLast { uintptr_t group = 0; uintptr_t fn = 0, work = 0; double end = 0; };
constexpr int kGroupSlots = 512;
GroupLast g_groups[kGroupSlots];
SRWLOCK g_job_lock = SRWLOCK_INIT;
std::atomic<uint64_t> g_jobs_total{0};
double g_jobtime_from = 0; unsigned g_jobtime_pairs0 = 0;

uintptr_t rd(uintptr_t a) { __try { return *reinterpret_cast<const uintptr_t*>(a); } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; } }
bool rd_str(uintptr_t a, char* out, size_t n)
{
    __try { size_t i = 0; for (; i + 1 < n; ++i) { const char c = reinterpret_cast<const char*>(a)[i]; if (!c) break; if (c < 32 || c > 126) return false; out[i] = c; } out[i] = 0; return i > 2; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// MSVC RTTI: vtable[-1] = CompleteObjectLocator, +12 = TypeDescriptor, +8 = mangled name ".?AVName@@"
void class_name(uintptr_t vtbl, char* out, size_t n)
{
    out[0] = 0;
    const uintptr_t col = rd(vtbl - 4); if (!col) return;
    const uintptr_t td = rd(col + 12); if (!td) return;
    char raw[96]; if (!rd_str(td + 8, raw, sizeof raw)) return;
    const char* b = raw; if (!std::strncmp(b, ".?AV", 4) || !std::strncmp(b, ".?AU", 4)) b += 4;
    strncpy_s(out, n, b, _TRUNCATE);
    if (char* e = std::strstr(out, "@@")) *e = 0;
}
JobAcc* job_slot(uintptr_t fn, uintptr_t work)   // caller holds g_job_lock exclusive
{
    unsigned h = static_cast<unsigned>(((fn >> 4) ^ (work >> 2)) * 2654435761u) % kJobSlots;
    for (int k = 0; k < kJobSlots; ++k, h = (h + 1) % kJobSlots) { JobAcc& a = g_jobs[h]; if (a.fn == fn && a.work == work) return &a; if (!a.fn) { a.fn = fn; a.work = work; return &a; } }
    return nullptr;
}
// v2: the generic job classes carry the real work as a function pointer inside the job (static VAs of their Run):
//  0xA31210 / 0xA312B0 call [job+0xB4](job, [job+0xB8]); 0x4496B0 calls the delegates at job+0x6C (fn +0x78) and job+0xA0 (fn +0xAC)
uintptr_t g_run_fun1 = 0, g_run_fun2 = 0, g_run_deleg = 0, g_thunk_member = 0;   // v3: 0xB4FBC0 forwards to the member function at job+0xA0
// v3b: the engine has several copies of the member-delegate forwarding thunk (0xB4FBC0, 0xA2FF90, ...): push ebp; mov ebp,esp;
// mov eax,[ebp+8]; mov ecx,[ebp+0Ch]; mov edx,[eax]; pop ebp; jmp edx -> resolve to the member function stored at job+0xA0
bool is_member_thunk(uintptr_t w)
{
    static const unsigned char k[] = {0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x08, 0x8B, 0x4D, 0x0C, 0x8B, 0x10, 0x5D, 0xFF, 0xE2};
    __try { return !std::memcmp(reinterpret_cast<const void*>(w), k, sizeof k); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
uintptr_t work_of(uintptr_t fn, uintptr_t job)
{
    if (fn == g_run_fun1 || fn == g_run_fun2) return rd(job + 0xB4);
    if (fn == g_run_deleg) { const uintptr_t w = rd(job + 0xAC); if (w && (w == g_thunk_member || is_member_thunk(w))) return rd(job + 0xA0); return w ? w : rd(job + 0x78); }
    return 0;
}
// the engine's profiler zone at job+0x94: look for a readable name among its first words (heuristic)
void zone_name(uintptr_t job, char* out, size_t n)
{
    const uintptr_t z = rd(job + 0x94); if (!z) return;
    char t[72];
    if (rd_str(z, t, sizeof t)) { strncpy_s(out, n, t, _TRUNCATE); return; }
    for (int i = 0; i < 6; ++i) { const uintptr_t q = rd(z + 4 * i); if (q > 0x10000 && rd_str(q, t, sizeof t)) { strncpy_s(out, n, t, _TRUNCATE); return; } }
}
GroupLast* group_slot(uintptr_t g, bool create)
{
    unsigned h = static_cast<unsigned>((g >> 3) * 2654435761u) % kGroupSlots;
    for (int k = 0; k < kGroupSlots; ++k, h = (h + 1) % kGroupSlots) { GroupLast& x = g_groups[h]; if (x.group == g) return &x; if (!x.group) { if (!create) return nullptr; x.group = g; return &x; } }
    return nullptr;
}
using Run_t = void(__fastcall*)(void* self, void* edx);
void __stdcall jobrun_impl(void* job, uintptr_t loopEbp)
{
    const uintptr_t vt = rd(reinterpret_cast<uintptr_t>(job));
    const uintptr_t fn = vt ? rd(vt + 0x1C) : 0;
    if (!fn) return;
    const bool armed = g_jobtime_until.load(std::memory_order_relaxed) > 0;
    if (!armed) { reinterpret_cast<Run_t>(fn)(job, nullptr); return; }
    const double t0 = now_ms(), p0 = t_presentMs;
    reinterpret_cast<Run_t>(fn)(job, nullptr);
    const double t1 = now_ms(), ms = t1 - t0, inPresent = t_presentMs - p0;
    const bool render = GetCurrentThreadId() == g_render_tid.load(std::memory_order_relaxed);
    const uintptr_t group = rd(loopEbp - 4);
    const uintptr_t work = work_of(fn, reinterpret_cast<uintptr_t>(job));
    g_jobs_total.fetch_add(1, std::memory_order_relaxed);
    AcquireSRWLockExclusive(&g_job_lock);
    if (JobAcc* a = job_slot(fn, work)) {
        if (!a->name[0] && vt) { class_name(vt, a->name, sizeof a->name); if (!a->name[0]) zone_name(reinterpret_cast<uintptr_t>(job), a->name, sizeof a->name); if (!a->name[0]) strcpy_s(a->name, "-"); }
        ++a->n; if (render) { ++a->nRender; a->msRender += ms; } a->ms += ms; a->msPresent += inPresent; if (ms > a->max) a->max = ms;
    }
    if (group) if (GroupLast* gl = group_slot(group, true)) if (t1 >= gl->end) { gl->end = t1; gl->fn = fn; gl->work = work; }
    ReleaseSRWLockExclusive(&g_job_lock);
}
// the render thread woke from a group wait: charge it to the group's last-finished job
void job_wait_done(uintptr_t group, double ms)
{
    if (g_jobtime_until.load(std::memory_order_relaxed) <= 0) return;
    AcquireSRWLockExclusive(&g_job_lock);
    if (GroupLast* gl = group_slot(group, false)) if (gl->fn) if (JobAcc* a = job_slot(gl->fn, gl->work)) { a->waitedMs += ms; ++a->waited; }
    ReleaseSRWLockExclusive(&g_job_lock);
}
__declspec(naked) void jobrun_detour()
{
    __asm {
        push ebp
        push esi
        call jobrun_impl
        jmp dword ptr [g_job_after]
    }
}
void jobtime_install()
{
    int expect = 0; if (!g_jobtime_state.compare_exchange_strong(expect, -1)) return;
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto* site = reinterpret_cast<unsigned char*>(base + 0xBECE07 - 0x400000);
    static const unsigned char kSite[] = {0x8B, 0x16, 0x8B, 0x42, 0x1C, 0x8B, 0xCE, 0xFF, 0xD0, 0x8B, 0x4D, 0xFC};
    bool ok = false; __try { ok = !std::memcmp(site, kSite, sizeof kSite); } __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
    if (!ok) { BVR_LOG("[acb jobtime] game code differs at 0xBECE07 - not installed"); return; }
    g_job_after = base + 0xBECE10 - 0x400000;
    g_run_fun1 = base + 0xA31210 - 0x400000; g_run_fun2 = base + 0xA312B0 - 0x400000; g_run_deleg = base + 0x4496B0 - 0x400000; g_thunk_member = base + 0xB4FBC0 - 0x400000;
    if (MH_CreateHook(site, reinterpret_cast<void*>(&jobrun_detour), &g_job_tramp) != MH_OK || MH_EnableHook(site) != MH_OK) { BVR_LOG("[acb jobtime] hook FAILED"); return; }
    g_jobtime_state = 1;
    BVR_LOG("[acb jobtime] every engine job's Run now passes through the timer (0xBECE07; timing only while armed)");
}
void jobtime_report()
{
    const double secs = (now_ms() - g_jobtime_from) / 1000.0;
    const unsigned pairs = g_pair_counter.load() - g_jobtime_pairs0;
    std::vector<JobAcc> v;
    AcquireSRWLockExclusive(&g_job_lock);
    for (auto& a : g_jobs) if (a.fn && a.n) v.push_back(a);
    for (auto& a : g_jobs) a = JobAcc{};
    for (auto& g : g_groups) g = GroupLast{};
    ReleaseSRWLockExclusive(&g_job_lock);
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const double pp = pairs ? double(pairs) : 1.0;
    wchar_t path[MAX_PATH]; swprintf_s(path, L"%s\\captures\\jobtime_%llu.txt", log::data_dir(), static_cast<unsigned long long>(GetTickCount64()));
    FILE* f = nullptr; _wfopen_s(&f, path, L"w");
    auto line = [&](const JobAcc& a, char* b, size_t n) {
        char wk[24] = ""; if (a.work) std::snprintf(wk, sizeof wk, " work ACB!%06X", static_cast<unsigned>(a.work - base + 0x400000));
        std::snprintf(b, n, "ACB!%06X%s %-28s runs/pair %6.1f (render thread %4.1f runs, %5.2f ms) | mean %.3f max %.2f ms | total %.2f ms/pair (inside our Present %.2f) | render waited on it %.2f ms/pair (%llu waits)",
                      static_cast<unsigned>(a.fn - base + 0x400000), wk, a.name[0] ? a.name : "?", a.n / pp, a.nRender / pp, a.msRender / pp, a.n ? a.ms / a.n : 0, a.max, a.ms / pp, a.msPresent / pp, a.waitedMs / pp,
                      static_cast<unsigned long long>(a.waited)); };
    char b[400];
    if (f) std::fprintf(f, "JOBTIME %.1f s, %u stereo pairs, %llu jobs (mark %s). Job = its virtual Run (static VA) + RTTI class.\n"
                           "'render waited on it' = time the render thread slept in a group wait, charged to the job of that group that finished last.\n",
                        secs, pairs, static_cast<unsigned long long>(g_jobs_total.exchange(0)), g_mark);
    std::sort(v.begin(), v.end(), [](const JobAcc& x, const JobAcc& y) { return x.waitedMs > y.waitedMs; });
    if (f) std::fprintf(f, "\n-- by time the RENDER THREAD WAITED for it (the slow tail)\n");
    for (size_t i = 0; i < v.size() && i < 40; ++i) { line(v[i], b, sizeof b); if (f) std::fprintf(f, "  %s\n", b); if (i < 6) BVR_LOG("[acb jobtime] waited-for #%zu %s", i + 1, b); }
    std::sort(v.begin(), v.end(), [](const JobAcc& x, const JobAcc& y) { return x.ms > y.ms; });
    if (f) std::fprintf(f, "\n-- by total CPU time of the job (all threads)\n");
    for (size_t i = 0; i < v.size() && i < 60; ++i) { line(v[i], b, sizeof b); if (f) std::fprintf(f, "  %s\n", b); if (i < 6) BVR_LOG("[acb jobtime] total #%zu %s", i + 1, b); }
    std::sort(v.begin(), v.end(), [](const JobAcc& x, const JobAcc& y) { return x.msRender > y.msRender; });
    if (f) std::fprintf(f, "\n-- by time ON THE RENDER THREAD itself (critical path work, not waits)\n");
    for (size_t i = 0; i < v.size() && i < 30; ++i) { line(v[i], b, sizeof b); if (f) std::fprintf(f, "  %s\n", b); if (i < 6) BVR_LOG("[acb jobtime] render-thread #%zu %s", i + 1, b); }
    std::sort(v.begin(), v.end(), [](const JobAcc& x, const JobAcc& y) { return x.max > y.max; });
    if (f) std::fprintf(f, "\n-- by longest single run\n");
    for (size_t i = 0; i < v.size() && i < 30; ++i) { line(v[i], b, sizeof b); if (f) std::fprintf(f, "  %s\n", b); }
    if (f) std::fclose(f);
    BVR_LOG("[acb jobtime] %.1f s, %u pairs, %zu job kinds; report %ls", secs, pairs, v.size(), path);
}
} // namespace

// ------------------------------------------------------------------------------------------------ P2 JOBWAIT
// The engine's job-group "help or wait" loop 0xBECBE0 (called only by the run-group routine 0xBECD80): while the group is not done
// it takes one of the group's jobs to run itself; when none is left it sleeps in 0x411F90 (WaitForSingleObject(group+0x174,
// INFINITE)) until another thread finishes the last one. The hook times exactly that sleep on the render thread and books it per
// eye frame and per call site of 0xBECD80 (read from 0xBECD80's EBP frame: 0xBECBE0 does not touch EBP).
namespace {
uintptr_t g_base = 0, g_ret_loop = 0;     // live address of 0xBECC28 (return address of the wait inside the loop)
void* g_orig411 = nullptr;
struct Site { uintptr_t ret = 0; uint64_t n = 0; double ms = 0, max = 0; };
std::mutex g_site_m; Site g_sites[24];
// P2 JOBSPIN: before sleeping, the render thread polls the same event for up to N microseconds (`aa perf jobspin <us>`, 0 = off).
// Identical semantics (the event state is only read), it only skips the sleep / wake-up when the job group finishes within N us.
std::atomic<int> g_jobspin_us{0}; std::atomic<uint64_t> g_spin_hits{0}, g_spin_miss{0};
using Wait411 = void(__fastcall*)(void* ecx, void* edx);
uintptr_t read_ptr(uintptr_t a) { __try { return *reinterpret_cast<const uintptr_t*>(a); } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; } }
void __stdcall jobwait_impl(void* evt, uintptr_t loopEbp)
{
    const bool render = GetCurrentThreadId() == g_render_tid.load(std::memory_order_relaxed);
    if (!render) { reinterpret_cast<Wait411>(g_orig411)(evt, nullptr); return; }
    const uintptr_t site = read_ptr(loopEbp + 4);
    g_jobwaiting.store(true, std::memory_order_relaxed);
    const double t0 = now_ms();
    bool done = false;
    if (const int spin = g_jobspin_us.load(std::memory_order_relaxed); spin > 0) {
        const HANDLE h = *static_cast<const HANDLE*>(evt);
        const double until = t0 + spin / 1000.0;
        for (unsigned k = 0; now_ms() < until; ++k) {
            if (WaitForSingleObject(h, 0) == WAIT_OBJECT_0) { done = true; break; }
            for (int y = 0; y < 16; ++y) YieldProcessor();
        }
        (done ? g_spin_hits : g_spin_miss).fetch_add(1, std::memory_order_relaxed);
    }
    if (!done) reinterpret_cast<Wait411>(g_orig411)(evt, nullptr);
    const double ms = now_ms() - t0;
    g_jobwaiting.store(false, std::memory_order_relaxed);
    wait(kJobWait, ms, false);
    job_wait_done(reinterpret_cast<uintptr_t>(evt) - 0x174, ms);
    const uintptr_t sv = site ? site - g_base + 0x400000 : 0;
    std::lock_guard<std::mutex> l(g_site_m);
    for (auto& x : g_sites) if (x.ret == sv || !x.ret) { x.ret = sv; ++x.n; x.ms += ms; if (ms > x.max) x.max = ms; break; }
}
__declspec(naked) void jobwait_detour()
{
    __asm {
        mov eax, [esp]
        cmp eax, g_ret_loop
        jne pass
        push ebp
        push ecx
        call jobwait_impl
        ret
    pass:
        jmp dword ptr [g_orig411]
    }
}
void jobwait_install()
{
    int expect = 0; if (!g_jobwait_state.compare_exchange_strong(expect, -1)) return;
    g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const auto* w = reinterpret_cast<const unsigned char*>(g_base + 0x411F90 - 0x400000);
    const auto* c = reinterpret_cast<const unsigned char*>(g_base + 0xBECC23 - 0x400000);
    static const unsigned char kWait[] = {0x8B, 0x01, 0x6A, 0xFF, 0x50, 0xFF, 0x15};
    bool ok = false;
    __try { ok = !std::memcmp(w, kWait, sizeof kWait) && c[0] == 0xE8 && (reinterpret_cast<uintptr_t>(c) + 5 + *reinterpret_cast<const int32_t*>(c + 1)) == reinterpret_cast<uintptr_t>(w); }
    __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
    if (!ok) { BVR_LOG("[acb jobwait] game code differs at 0x411F90 / 0xBECC23 - not installed"); return; }
    g_ret_loop = g_base + 0xBECC28 - 0x400000;
    if (MH_CreateHook(const_cast<unsigned char*>(w), reinterpret_cast<void*>(&jobwait_detour), &g_orig411) != MH_OK || MH_EnableHook(const_cast<unsigned char*>(w)) != MH_OK) {
        BVR_LOG("[acb jobwait] hook FAILED"); return; }
    g_jobwait_state = 1;
    BVR_LOG("[acb jobwait] engine job-group wait timed on the render thread (0x411F90 from 0xBECC28)");
}
} // namespace

void status()
{
    if (const double u = g_jobtime_until.load(); u > 0 && now_ms() > u) { g_jobtime_until = 0; jobtime_report(); }   // P3 JOBTIME window over
    if (!on()) return;
    Acc gap[2], sub[2], pre[2], lead[2], pair; unsigned pairs, flat; double window_ms;
    {
        std::lock_guard<std::mutex> l(g_m);
        std::memcpy(gap, g_gap, sizeof gap); std::memcpy(sub, g_submit, sizeof sub); std::memcpy(pre, g_present, sizeof pre); std::memcpy(lead, g_lead, sizeof lead);
        pair = g_pair; pairs = g_pairs; flat = g_flat;
        for (auto* a : {g_gap, g_submit, g_present, g_lead}) a[0] = a[1] = Acc{};
        g_pair = Acc{}; g_pairs = g_flat = 0;
        const double t = now_ms(); window_ms = g_window_at > 0 ? t - g_window_at : 0; g_window_at = t;
    }
    // render thread's own CPU use over the window (busy % of wall)
    double busy = -1;
    if (const DWORD tid = g_render_tid.load()) {
        if (!g_render_h) { g_render_h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid); g_render_cpu0 = thread_cpu_100ns(g_render_h); }
        else { const uint64_t c = thread_cpu_100ns(g_render_h); if (window_ms > 0) busy = (c - g_render_cpu0) * 1e-4 / window_ms * 100.0; g_render_cpu0 = c; }
    }
    const double pps = window_ms > 0 ? pairs * 1000.0 / window_ms : 0;
    BVR_LOG("[acb perf] mark %s | %.1f pairs/s, pair %.2f ms (max %.1f) | render thread per eye frame: LEFT idle %.2f submit %.2f ours %.2f (max %.1f/%.1f/%.1f) | RIGHT idle %.2f submit %.2f ours %.2f (max %.1f/%.1f/%.1f) | sum %.2f ms | render thread tid %lu CPU busy %.0f %% of wall | camera->Present lead L %.1f R %.1f | flat frames %u",
            g_mark, pps, pair.avg(), pair.max, gap[0].avg(), sub[0].avg(), pre[0].avg(), gap[0].max, sub[0].max, pre[0].max,
            gap[1].avg(), sub[1].avg(), pre[1].avg(), gap[1].max, sub[1].max, pre[1].max,
            gap[0].avg() + sub[0].avg() + pre[0].avg() + gap[1].avg() + sub[1].avg() + pre[1].avg(), g_render_tid.load(), busy, lead[0].avg(), lead[1].avg(), flat);
    {   // P4: our steps inside the Present work (ms per pair) + the XR core's phases (ms per present)
        std::string sp;
        for (int i = 0; i < kSpanCount; ++i) { const uint64_t us = g_span_us[i].exchange(0), n = g_span_n[i].exchange(0); if (!n) continue;
            char t[96]; std::snprintf(t, sizeof t, " | %s %.2f ms/pair (x%.1f)", kSpanNames[i], pairs ? us / 1000.0 / pairs : 0, pairs ? double(n) / pairs : 0); sp += t; }
        char ph[512]; bvr::vr::phase_stats_line(ph, sizeof ph);
        BVR_LOG("[acb perf ours] our Present steps%s", sp.empty() ? " | none" : sp.c_str());
        BVR_LOG("[acb perf xr] XR core phases per present%s", ph);
    }
    if (!waits_on()) return;
    std::string w;
    const char* en[3] = {"L", "R", "other"};
    for (int b = 0; b < 3; ++b)
        for (int k = 0; k < kWaitCount; ++k) {
            const uint64_t us = g_wait_us[b][k].exchange(0), calls = g_wait_calls[b][k].exchange(0), nr = g_wait_notready[b][k].exchange(0);
            if (!calls) continue;
            const double per = pairs ? us / 1000.0 / pairs : 0;
            char t[160]; std::snprintf(t, sizeof t, " | %s %s %.2f ms/pair (%llu calls, %llu not ready)", en[b], kWaitNames[k], per,
                                      static_cast<unsigned long long>(calls), static_cast<unsigned long long>(nr));
            w += t;
        }
    BVR_LOG("[acb perf waits] render-thread waits (D3D9 GPU waits + the engine's job-group wait)%s", w.empty() ? " | none" : w.c_str());
    {
        std::lock_guard<std::mutex> l(g_site_m); std::string t;
        for (auto& x : g_sites) if (x.ret && x.n) { char b[96]; std::snprintf(b, sizeof b, " | after ACB!%06X: %.2f ms/pair (%llu waits, max %.1f)", static_cast<unsigned>(x.ret), pairs ? x.ms / pairs : 0, static_cast<unsigned long long>(x.n), x.max); t += b; }
        for (auto& x : g_sites) x = Site{};
        if (!t.empty()) BVR_LOG("[acb jobwait] spin %d us: finished while spinning %llu, slept after the spin %llu | by caller of the run-group routine 0xBECD80 (return address):%s",
                                g_jobspin_us.load(), static_cast<unsigned long long>(g_spin_hits.exchange(0)), static_cast<unsigned long long>(g_spin_miss.exchange(0)), t.c_str());
    }
}

bool command(const char* line)
{
    if (!line) return false;
    auto starts = [&](const char* k) { return _strnicmp(line, k, std::strlen(k)) == 0; };
    if (!_stricmp(line, "perf on")) { g_on = true; BVR_LOG("[acb perf] ledger ON"); return true; }
    if (!_stricmp(line, "perf off")) { g_on = false; BVR_LOG("[acb perf] ledger OFF"); return true; }
    if (!_stricmp(line, "perf waits on")) { g_waits = true; BVR_LOG("[acb perf] wait timers ON"); return true; }
    if (!_stricmp(line, "perf waits off")) { g_waits = false; BVR_LOG("[acb perf] wait timers OFF"); return true; }
    if (!_stricmp(line, "perf status")) { status(); return true; }
    if (starts("perf jobtime")) {
        int secs = std::atoi(line + 12); if (secs <= 0) secs = 10; secs = std::min(secs, 60);
        jobtime_install(); if (g_jobtime_state.load() != 1) return true;
        g_jobtime_from = now_ms(); g_jobtime_pairs0 = g_pair_counter.load(); g_jobs_total = 0;
        g_jobtime_until = now_ms() + secs * 1000.0;
        BVR_LOG("[acb jobtime] timing every engine job for %d s", secs); return true;
    }
    if (starts("perf jobspin ")) { g_jobspin_us = std::max(0, std::min(2000, std::atoi(line + 13))); BVR_LOG("[acb jobwait] JOBSPIN %d us before sleeping", g_jobspin_us.load()); return true; }
    if (!_stricmp(line, "perf trace")) { g_ev_n = 0; BVR_LOG("[acb perf] tracing the next 40 ledger events"); return true; }
    if (starts("perf mark")) {
        const char* t = line + 9; while (*t == ' ') ++t;
        std::lock_guard<std::mutex> l(g_m); strncpy_s(g_mark, *t ? t : "-", _TRUNCATE);
        BVR_LOG("[acb perf] MARK %s", g_mark); return true;
    }
    if (starts("prof")) {
        int secs = 10; std::vector<DWORD> tids; char w[10][24]{};
        const int n = std::sscanf(line, "%*s %23s %23s %23s %23s %23s %23s %23s %23s %23s", w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8]);
        if (n >= 1) secs = std::max(1, std::min(30, std::atoi(w[0])));
        for (int i = 1; i < n; ++i) if (const DWORD t = static_cast<DWORD>(std::strtoul(w[i], nullptr, 10))) tids.push_back(t);
        if (g_prof_busy.exchange(true)) { BVR_LOG("[acb prof] already running"); return true; }
        g_prof_waitonly = n >= 2 && !_stricmp(w[1], "wait"); if (g_prof_waitonly) tids.clear();
        std::thread(prof_run, secs, tids).detach();
        return true;
    }
    return false;
}

} // namespace bvr::acb::perf
