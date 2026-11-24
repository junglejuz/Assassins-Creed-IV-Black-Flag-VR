// AC4VR BOOTWATCH (2026-11-23, JJ: "sometimes I see a black screen for quite a long time on launch that says the game is loading";
// "sometimes that black screen appears, and other times it doesn't. So how do you explain that?"). 95 saved launch logs: the wait
// from the game window to the first picture is either ~1 s or ~22-26 s, before and after the logo-video removal; during the slow
// wait neither the game nor our mod logs anything (the game sets no camera) = the game blocks on something outside itself.
// This recorder answers WHAT: if no Present has happened 8 s after our start, every 4 s (until the first Present, max 40 s) each
// thread is suspended only long enough to copy its registers + the top 16 KB of its stack into a preallocated buffer (no locks, no
// allocation while suspended: a suspended thread may hold the heap or loader lock), then resumed; the copy is scanned afterwards for
// return addresses (a dword pointing just behind a CALL in a loaded module) and logged as module+offset, innermost first.
#include "game/ac4/ac4_bootwatch.h"
#include "core/util/log.h"
#include <windows.h>
#include <tlhelp32.h>
#include <dxgi.h>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace bvr::ac4::bootwatch {
namespace {
std::atomic<bool> presented{false};
constexpr unsigned kStackBytes = 16 * 1024;
unsigned char g_stack[kStackBytes];

bool code_addr(uintptr_t a, wchar_t* mod, unsigned n, uintptr_t* off) {
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(a), &m) || !m) return false;
    MEMORY_BASIC_INFORMATION mb{}; if (!VirtualQuery(reinterpret_cast<void*>(a), &mb, sizeof mb)) return false;
    if (!(mb.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) return false;
    // a return address follows a CALL: E8 rel32 (5 bytes) or FF /2 (2, 3, 6 or 7 bytes)
    const unsigned char* p = reinterpret_cast<const unsigned char*>(a);
    bool call = false;
    __try { call = p[-5] == 0xE8 || p[-6] == 0xFF || p[-2] == 0xFF || p[-3] == 0xFF || p[-7] == 0xFF; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (!call) return false;
    wchar_t path[MAX_PATH]{}; GetModuleFileNameW(m, path, MAX_PATH); const wchar_t* s = wcsrchr(path, L'\\');
    wcsncpy_s(mod, n, s ? s + 1 : path, _TRUNCATE); *off = a - reinterpret_cast<uintptr_t>(m); return true;
}

void sample(int round) {
    const DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te{sizeof te}; unsigned threads = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID); if (!h) continue;
        CONTEXT c{}; c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER; SIZE_T got = 0; bool have = false;
        if (SuspendThread(h) != DWORD(-1)) {
            if (GetThreadContext(h, &c)) {   // copy only: ReadProcessMemory on our own process takes no user-mode lock
                MEMORY_BASIC_INFORMATION mb{}; uintptr_t sp = c.Esp, end = sp + kStackBytes;
                if (VirtualQuery(reinterpret_cast<void*>(sp), &mb, sizeof mb)) { const uintptr_t top = uintptr_t(mb.BaseAddress) + mb.RegionSize; if (end > top) end = top; }
                ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(sp), g_stack, end > sp ? end - sp : 0, &got); have = true;
            }
            ResumeThread(h);
        }
        CloseHandle(h);
        if (!have) continue;
        ++threads;
        char line[3000]; int o = sprintf_s(line, "[ac4 boot] round %d thread %lu eip ", round, te.th32ThreadID);
        wchar_t mod[64]; uintptr_t off = 0;
        {   HMODULE m = nullptr; wchar_t p[MAX_PATH]{};   // where the thread is right now
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(uintptr_t(c.Eip)), &m) && m) {
                GetModuleFileNameW(m, p, MAX_PATH); const wchar_t* s = wcsrchr(p, L'\\'); o += sprintf_s(line + o, sizeof line - o, "%ls+%X", s ? s + 1 : p, unsigned(c.Eip - uintptr_t(m))); }
            else o += sprintf_s(line + o, sizeof line - o, "%08X", unsigned(c.Eip)); }
        o += sprintf_s(line + o, sizeof line - o, " | calls:");
        unsigned found = 0;
        for (SIZE_T i = 0; i + 4 <= got && found < 40 && o < 2900; i += 4) {   // run 1 (23:44) cut the main thread's loader chain at 14
            uintptr_t a; memcpy(&a, g_stack + i, 4);
            if (a < 0x10000 || !code_addr(a, mod, 64, &off)) continue;
            o += sprintf_s(line + o, sizeof line - o, " %ls+%X", mod, unsigned(off)); ++found;
        }
        BVR_LOG("%s", line);
    }
    CloseHandle(snap);
    BVR_LOG("[ac4 boot] round %d: %u threads sampled (no picture yet)", round, threads);
}

// Run 1 (23:44, slow): the main thread sat in the Windows library loader (LoadLibraryExW via the Steam overlay's hook) for the
// whole wait. Log every library that appears (with the time) so the one whose load ends the wait is named.
HMODULE g_seen[1024]; unsigned g_nSeen = 0;
void modules_diff(const ULONGLONG t0, bool quiet) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId()); if (snap == INVALID_HANDLE_VALUE) return;
    MODULEENTRY32W me{sizeof me}; unsigned fresh = 0;
    for (BOOL ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me)) {
        bool known = false; for (unsigned i = 0; i < g_nSeen; ++i) if (g_seen[i] == me.hModule) { known = true; break; }
        if (known) continue;
        if (g_nSeen < 1024) g_seen[g_nSeen++] = me.hModule;
        if (!quiet) { ++fresh; BVR_LOG("[ac4 boot] +%.1f s new library %ls", (GetTickCount64() - t0) / 1000.0, me.szExePath); }
    }
    CloseHandle(snap);
    if (!quiet && !fresh) BVR_LOG("[ac4 boot] +%.1f s no new library", (GetTickCount64() - t0) / 1000.0);
}
DWORD WINAPI watch(void*) {
    const ULONGLONG t0 = GetTickCount64();
    modules_diff(t0, true);   // what is loaded at our start
    for (int i = 0; i < 80 && !presented.load(); ++i) { Sleep(100); if (i % 10 == 9) modules_diff(t0, false); }   // first 8 s: every second
    for (int round = 1; !presented.load() && GetTickCount64() - t0 < 40000; ++round) {
        BVR_LOG("[ac4 boot] BOOTWATCH: still no picture %.0f s after start - recording what every thread waits in", (GetTickCount64() - t0) / 1000.0);
        sample(round);
        for (int i = 0; i < 40 && !presented.load(); ++i) { Sleep(100); if (i % 10 == 9) modules_diff(t0, false); }
    }
    modules_diff(t0, false);
    if (presented.load()) BVR_LOG("[ac4 boot] first picture %.1f s after our start", (GetTickCount64() - t0) / 1000.0);
    // VRRESET (2026-11-24, JJ: a plain Steam launch went into VR): the launcher resets launch.ini VR=0 only if its window stays open
    // 10 s after the game closes. The game has read the flag long before its first picture (the Ubisoft restart happens earlier), so
    // the mod switches it off here: the next plain Steam launch is flat; the VR launcher sets VR=1 again for its own launches.
    if (presented.load()) {
        wchar_t exe[MAX_PATH]{}; GetModuleFileNameW(nullptr, exe, MAX_PATH); wchar_t* slash = wcsrchr(exe, L'\\'); if (slash) *slash = 0;
        wchar_t ini[MAX_PATH]{}; swprintf_s(ini, L"%s\\ac4vr\\launch.ini", exe);
        if (GetPrivateProfileIntW(L"AC4VR", L"VR", 0, ini) == 1) { WritePrivateProfileStringW(L"AC4VR", L"VR", L"0", ini); BVR_LOG("[ac4 boot] VRRESET: launch.ini VR=1 -> 0 (next plain Steam launch is flat)"); }
    }
    return 0;
}

// AMDLIB (2026-11-24, LIVE slow launch re/ac4vr_2026-11-24_0004_tpose2.log vs fast re/ac4vr_2026-11-23_2357_tpose_fastboot.log):
// the ONLY difference between a ~1 s and a ~26 s start is that the slow one loads AMD's display library atiadlxx.dll (+ its
// WTSAPI32 / pdh) at +3.1 s, after which the main thread sits in the loader for ~22 s. JJ's PC has an AMD integrated GPU next to
// the RTX 4070 Ti, so the library exists; the game asks AMD's driver library about the GPU on some launches only. The game loads it
// through its own LoadLibraryA import (exe IAT 0x1E3A2D4) at 0x8660F5 / 0x866588 / 0xF415ED, and all three sites handle a failed
// load (fall back to atiadlxy.dll, then return 0 / -2). AMDLIB answers "not found" for those two names only. ini AmdLib=0 disables.
using LoadLibraryA_t = HMODULE(WINAPI*)(LPCSTR);
LoadLibraryA_t g_loadA{};
std::atomic<unsigned> g_amdRefused{};
// Only when an NVIDIA graphics card is present (JJ: "what happens if someone has an AMD GPU card?"): then the AMD chip is a CPU's
// integrated GPU the game does not render on. A PC with no NVIDIA adapter keeps the game's AMD query. Decided at the first request
// (the game's own thread, outside the loader lock), from DXGI's adapter list.
int g_nvidia = -1;   // -1 not asked yet
bool nvidia_present() {
    if (g_nvidia >= 0) return g_nvidia == 1;
    g_nvidia = 0;
    HMODULE dx = LoadLibraryW(L"dxgi.dll");
    using Create_t = HRESULT(WINAPI*)(REFIID, void**);
    auto create = dx ? reinterpret_cast<Create_t>(GetProcAddress(dx, "CreateDXGIFactory1")) : nullptr;
    IDXGIFactory1* f = nullptr;
    if (create && SUCCEEDED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&f))) && f) {
        IDXGIAdapter1* a = nullptr;
        for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 d{}; if (SUCCEEDED(a->GetDesc1(&d))) {
                BVR_LOG("[ac4 boot] AMDLIB: adapter %u vendor %04X %ls (%u MB)", i, d.VendorId, d.Description, unsigned(d.DedicatedVideoMemory >> 20));
                if (d.VendorId == 0x10DE) g_nvidia = 1; }
            a->Release();
        }
        f->Release();
    }
    if (!g_nvidia) BVR_LOG("[ac4 boot] AMDLIB: no NVIDIA graphics card - the game keeps its AMD driver query");
    return g_nvidia == 1;
}
HMODULE WINAPI loadlib_a(LPCSTR name) {
    if (name) { const char* b = strrchr(name, '\\'); b = b ? b + 1 : name;
        if ((!_stricmp(b, "atiadlxx.dll") || !_stricmp(b, "atiadlxy.dll")) && nvidia_present()) {
            BVR_LOG("[ac4 boot] AMDLIB: refused %s (NVIDIA card present; the AMD chip is integrated - slow-start cause)", b); ++g_amdRefused;
            SetLastError(ERROR_MOD_NOT_FOUND); return nullptr; } }
    return g_loadA(name);
}
void block_amd_lib() {
    wchar_t ini[MAX_PATH]{}; wchar_t dir[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH)) { swprintf_s(ini, L"%s\\AC4VR\\ac4vr.ini", dir);
        if (GetPrivateProfileIntW(L"AC4VR", L"AmdLib", 1, ini) == 0) { BVR_LOG("[ac4 boot] AMDLIB off (ini AmdLib=0)"); return; } }
    auto* base = reinterpret_cast<unsigned char*>(GetModuleHandleW(nullptr));
    auto** slot = reinterpret_cast<void**>(base + (0x1E3A2D4 - 0x400000));
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    void* want = k32 ? reinterpret_cast<void*>(GetProcAddress(k32, "LoadLibraryA")) : nullptr;
    void* cur = nullptr; __try { cur = *slot; } __except (EXCEPTION_EXECUTE_HANDLER) { cur = nullptr; }
    if (!cur || (want && cur != want)) { BVR_LOG("[ac4 boot] AMDLIB: import slot holds %p, LoadLibraryA is %p - not patched", cur, want); return; }
    DWORD old{}; if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) { BVR_LOG("[ac4 boot] AMDLIB: VirtualProtect failed"); return; }
    g_loadA = reinterpret_cast<LoadLibraryA_t>(cur); *slot = reinterpret_cast<void*>(&loadlib_a);
    VirtualProtect(slot, sizeof(void*), old, &old);
    BVR_LOG("[ac4 boot] AMDLIB on: the game's LoadLibraryA import answers 'not found' for atiadlxx / atiadlxy");
}
} // namespace

void install() { block_amd_lib(); HANDLE h = CreateThread(nullptr, 0, &watch, nullptr, 0, nullptr); if (h) CloseHandle(h); }
void note_present() { presented.store(true, std::memory_order_relaxed); }
} // namespace bvr::ac4::bootwatch
