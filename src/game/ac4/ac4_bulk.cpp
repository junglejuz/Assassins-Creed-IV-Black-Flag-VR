// AC4VR BULK (2026-11-22, B7): the per-view bulk traversal 0x914020 (task Graphic::Render::BulkTraversal 0x84A620) walks the bulk
// managers ([this+0x88]+0x28, count word +0x2E) and calls each one's vfunc +0x60(view). Birds (BulkAIBird) are bulk objects:
// `aa bulk list` logs every manager (object, vtable, draw method) and per-eye-frame call counts.
#include "game/ac4/ac4_bulk.h"
#include "game/ac4/native_stereo.h"
#include "core/util/log.h"
#include <windows.h>
#include <MinHook.h>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace bvr::ac4::bulk {
namespace {
constexpr uintptr_t kTraverse = 0x914020;
uintptr_t base{};
uintptr_t va(uintptr_t s) { return base + s - 0x400000; }
uintptr_t sva(uintptr_t a) { return a ? a - base + 0x400000 : 0; }
bool rd(const void* p, void* o, size_t n) { __try { memcpy(o, p, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
using Trav_t = void(__fastcall*)(void* self, void* edx, void* view);
Trav_t travO{};
struct Mgr { void* obj; uintptr_t vt, draw; unsigned calls[2]; };
Mgr mgrs[64]{}; unsigned mgrCount{}; SRWLOCK lock = SRWLOCK_INIT;
std::atomic<unsigned> travCalls[2]{};
void note(void* self) {
    const int eye = bvr::aa::native::render_eye(); const int e = eye < 0 ? 0 : 1; if (!eye) return;
    ++travCalls[e];
    char* list = nullptr; if (!rd(static_cast<char*>(self) + 0x88, &list, 4) || !list) return;
    void** arr = nullptr; unsigned short n = 0; if (!rd(list + 0x28, &arr, 4) || !rd(list + 0x2E, &n, 2) || !arr) return;
    AcquireSRWLockExclusive(&lock);
    for (unsigned i = 0; i < n && i < 64; ++i) {
        void* o = nullptr; if (!rd(arr + i, &o, 4) || !o) continue;
        unsigned k = 0; for (; k < mgrCount; ++k) if (mgrs[k].obj == o) break;
        if (k == mgrCount && mgrCount < 64) { uintptr_t vt = 0, d = 0; rd(o, &vt, 4); if (vt) rd(reinterpret_cast<void*>(vt + 0x60), &d, 4);
            mgrs[mgrCount] = Mgr{o, vt, d, {0, 0}}; ++mgrCount; }
        if (k < 64) ++mgrs[k].calls[e];
    }
    ReleaseSRWLockExclusive(&lock);
}
void __fastcall trav_h(void* self, void* edx, void* view) { note(self); travO(self, edx, view); }
} // namespace

bool install() {
    base = uintptr_t(GetModuleHandleW(nullptr));
    unsigned char b[10]{}; const unsigned char want[10] = {0x55, 0x8b, 0xec, 0x56, 0x8b, 0xb1, 0x88, 0, 0, 0};
    if (!rd(reinterpret_cast<void*>(va(kTraverse)), b, 10) || memcmp(b, want, 10)) { BVR_LOG("[ac4 bulk] traversal signature mismatch"); return false; }
    bool ok = MH_CreateHook((void*)va(kTraverse), (void*)trav_h, (void**)&travO) == MH_OK && MH_EnableHook((void*)va(kTraverse)) == MH_OK;
    BVR_LOG("[ac4 bulk] bulk traversal hook %s", ok ? "on" : "FAILED");
    return ok;
}
bool command(const char* a) {
    if (!_stricmp(a, "list")) {
        AcquireSRWLockShared(&lock);
        BVR_LOG("[ac4 bulk] traversals L %u R %u; %u managers:", travCalls[0].load(), travCalls[1].load(), mgrCount);
        for (unsigned k = 0; k < mgrCount; ++k) BVR_LOG("[ac4 bulk]   %p vtable %08X draw %08X calls L %u R %u", mgrs[k].obj, unsigned(sva(mgrs[k].vt)), unsigned(sva(mgrs[k].draw)), mgrs[k].calls[0], mgrs[k].calls[1]);
        ReleaseSRWLockShared(&lock); return true;
    }
    return false;
}
} // namespace bvr::ac4::bulk
