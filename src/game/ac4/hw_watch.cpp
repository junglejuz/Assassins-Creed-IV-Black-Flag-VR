#include "hw_watch.h"
#include "core/util/log.h"
#include <cstdio>
#define probe_log(...) BVR_LOG(__VA_ARGS__)
#include <windows.h>
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

namespace hw_watch {
namespace {
std::atomic<uintptr_t> g_address{}, g_address2{}, g_moduleBase{}, g_moduleSize{};
std::atomic<bool> g_writeOnly{};
std::mutex g_lock;
std::vector<uintptr_t> g_sites;
char g_label[48]{};
PVOID g_handler{};
bool safe_read(const uintptr_t* p, uintptr_t& out) {
    __try { out = *p; return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

LONG CALLBACK handler(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(ep->ContextRecord->Dr6 & 3))
        return EXCEPTION_CONTINUE_SEARCH;
    const unsigned which = (ep->ContextRecord->Dr6 & 1) ? 0 : 1;
    ep->ContextRecord->Dr6 = 0;
    const CONTEXT& c = *ep->ContextRecord;
    const uintptr_t eip = c.Eip; // the instruction AFTER the access
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_sites.size() >= 160 || std::find(g_sites.begin(), g_sites.end(), eip) != g_sites.end())
        return EXCEPTION_CONTINUE_EXECUTION;
    g_sites.push_back(eip);
    const uintptr_t base = g_moduleBase.load(), size = g_moduleSize.load();
    // Never read the watched field here: that would re-trigger the watch inside the handler.
    char returns[200]{}; int used = 0, found = 0;
    const uintptr_t* stack = reinterpret_cast<const uintptr_t*>(c.Esp);
    for (int i = 0; i < 160 && found < 8; ++i) {
        uintptr_t v{};
        if (!safe_read(stack + i, v)) break;
        if (base && v > base + 0x1000 && v < base + size) {
            used += sprintf_s(returns + used, sizeof(returns) - used, " %X", static_cast<unsigned>(v - base));
            ++found;
        }
    }
    const bool inModule = base && eip > base && eip < base + size;
    probe_log("[hwwatch %s] copy %u site after %08X (%s%X) tid %lu | eax %X ebx %X ecx %X edx %X esi %X edi %X ebp %X esp %X | stack:%s",
            g_label, which, static_cast<unsigned>(eip), inModule ? "exe+" : "abs ", static_cast<unsigned>(inModule ? eip - base : eip),
            GetCurrentThreadId(), c.Eax, c.Ebx, c.Ecx, c.Edx, c.Esi, c.Edi, c.Ebp, c.Esp, returns);
    return EXCEPTION_CONTINUE_EXECUTION;
}

int arm_all(uintptr_t address, uintptr_t address2) {
    const DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 te{sizeof te};
    int armed = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
        HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!t) continue;
        if (SuspendThread(t) != static_cast<DWORD>(-1)) {
            CONTEXT c{}; c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(t, &c)) {
                c.Dr0 = address; c.Dr1 = address2;
                // L0/L1 + RW/LEN: read-write 4 bytes (11/11) or write-only 4 bytes (01/11); 0 disarms.
                const DWORD rw = g_writeOnly.load() ? 1u : 3u;
                DWORD dr7 = c.Dr7 & ~0xFF000Fu;
                if (address) dr7 |= 1u | (rw << 16) | (3u << 18);
                if (address2) dr7 |= 4u | (rw << 20) | (3u << 22);
                c.Dr7 = dr7;
                if (SetThreadContext(t, &c)) ++armed;
            }
            ResumeThread(t);
        }
        CloseHandle(t);
    }
    CloseHandle(snap);
    return armed;
}
} // namespace

void set_module(uintptr_t base, uintptr_t size) { g_moduleBase.store(base); g_moduleSize.store(size); }

int arm(uintptr_t address, bool writeOnly, const char* label, uintptr_t address2) {
    if (!g_handler) g_handler = AddVectoredExceptionHandler(1, handler);
    address &= ~uintptr_t(3); address2 &= ~uintptr_t(3);
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_sites.clear();
        strncpy_s(g_label, label ? label : "", _TRUNCATE);
    }
    g_writeOnly.store(writeOnly);
    g_address.store(address); g_address2.store(address2);
    const int n = arm_all(address, address2);
    probe_log("[hwwatch %s] %s watch on %08X / %08X armed on %d threads", g_label, writeOnly ? "write" : "read/write",
            static_cast<unsigned>(address), static_cast<unsigned>(address2), n);
    return n;
}

int disarm() {
    g_address.store(0); g_address2.store(0);
    const int n = arm_all(0, 0);
    std::lock_guard<std::mutex> lock(g_lock);
    probe_log("[hwwatch %s] off (%d threads, %u sites)", g_label, n, static_cast<unsigned>(g_sites.size()));
    return n;
}

// ---- guard-page watch: every access to [start, start+length) by any thread, one site per (instruction, offset) ----
namespace {
std::atomic<uintptr_t> g_gStart{}, g_gLength{}, g_gStart2{};
std::atomic<bool> g_gArmed{};
thread_local bool t_rearm{};
std::vector<uint64_t> g_gSites;
char g_gLabel[48]{};
PVOID g_gHandler{};
void guard_pages(uintptr_t start, uintptr_t length, bool on) {
    if (!start) return;
    const uintptr_t first = start & ~uintptr_t(0xfff), last = (start + length - 1) & ~uintptr_t(0xfff);
    for (uintptr_t page = first; page <= last; page += 0x1000) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<void*>(page), &mbi, sizeof mbi)) continue;
        DWORD old{}, prot = mbi.Protect & ~PAGE_GUARD;
        VirtualProtect(reinterpret_cast<void*>(page), 1, on ? (prot | PAGE_GUARD) : prot, &old);
    }
}
bool in_range(uintptr_t a, uintptr_t s, uintptr_t l) { return s && a >= s && a < s + l; }
LONG CALLBACK guard_handler(EXCEPTION_POINTERS* ep) {
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == STATUS_GUARD_PAGE_VIOLATION && g_gArmed.load()) {
        const uintptr_t addr = ep->ExceptionRecord->ExceptionInformation[1];
        const uintptr_t s = g_gStart.load(), s2 = g_gStart2.load(), l = g_gLength.load();
        const bool page1 = s && (addr & ~uintptr_t(0xfff)) >= (s & ~uintptr_t(0xfff)) && addr < ((s + l + 0xfff) & ~uintptr_t(0xfff));
        const bool page2 = s2 && (addr & ~uintptr_t(0xfff)) >= (s2 & ~uintptr_t(0xfff)) && addr < ((s2 + l + 0xfff) & ~uintptr_t(0xfff));
        if (!page1 && !page2) return EXCEPTION_CONTINUE_SEARCH;
        const bool hit = in_range(addr, s, l) || in_range(addr, s2, l);
        if (hit) {
            const unsigned copy = in_range(addr, s, l) ? 0 : 1;
            const uintptr_t off = addr - (copy ? s2 : s);
            const CONTEXT& c = *ep->ContextRecord;
            const uint64_t key = (uint64_t(c.Eip) << 16) | off;
            std::lock_guard<std::mutex> lock(g_lock);
            if (g_gSites.size() < 400 && std::find(g_gSites.begin(), g_gSites.end(), key) == g_gSites.end()) {
                g_gSites.push_back(key);
                const uintptr_t base = g_moduleBase.load(), size = g_moduleSize.load();
                char returns[120]{}; int used = 0, found = 0;
                const uintptr_t* stack = reinterpret_cast<const uintptr_t*>(c.Esp);
                for (int i = 0; i < 96 && found < 5; ++i) {
                    uintptr_t v{}; if (!safe_read(stack + i, v)) break;
                    if (base && v > base + 0x1000 && v < base + size) {
                        used += sprintf_s(returns + used, sizeof(returns) - used, " %X", static_cast<unsigned>(v - base)); ++found;
                    }
                }
                const bool inModule = base && c.Eip > base && c.Eip < base + size;
                probe_log("[guard %s] +%03X copy %u %s by %s%X tid %lu | stack:%s", g_gLabel, static_cast<unsigned>(off), copy,
                        ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read", inModule ? "exe+" : "abs ",
                        static_cast<unsigned>(inModule ? c.Eip - base : c.Eip), GetCurrentThreadId(), returns);
            }
        }
        ep->ContextRecord->EFlags |= 0x100; // single-step this access, then put the guard back
        t_rearm = true;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP && t_rearm) {
        t_rearm = false;
        if (g_gArmed.load()) { guard_pages(g_gStart.load(), g_gLength.load(), true); guard_pages(g_gStart2.load(), g_gLength.load(), true); }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
} // namespace

int guard_arm(uintptr_t start, uintptr_t length, const char* label, uintptr_t start2) {
    if (!g_gHandler) g_gHandler = AddVectoredExceptionHandler(1, guard_handler);
    guard_disarm(false);
    { std::lock_guard<std::mutex> lock(g_lock); g_gSites.clear(); strncpy_s(g_gLabel, label ? label : "", _TRUNCATE); }
    g_gStart.store(start); g_gStart2.store(start2); g_gLength.store(length); g_gArmed.store(true);
    guard_pages(start, length, true); guard_pages(start2, length, true);
    probe_log("[guard %s] watching %08X / %08X (+%X bytes)", g_gLabel, static_cast<unsigned>(start), static_cast<unsigned>(start2), static_cast<unsigned>(length));
    return 1;
}
void guard_disarm(bool log) {
    if (!g_gArmed.exchange(false)) return;
    guard_pages(g_gStart.load(), g_gLength.load(), false); guard_pages(g_gStart2.load(), g_gLength.load(), false);
    if (log) { std::lock_guard<std::mutex> lock(g_lock); probe_log("[guard %s] off (%u sites)", g_gLabel, static_cast<unsigned>(g_gSites.size())); }
}
} // namespace hw_watch


