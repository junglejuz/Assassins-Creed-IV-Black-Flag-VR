// AC4VR loader: VERSION.dll in the game folder (AC4BFSP.exe imports GetFileVersionInfoA / SizeA / VerQueryValueA).
// Every export jumps straight into the system copy (x86 stdcall: a jump keeps the caller's stack exactly as it was, so no
// argument count is needed). VR launch only: <exe dir>\ac4vr\launch.ini [AC4VR] VR=1 (the VR launcher writes it, and sets
// it back to 0 after the game exits) -> loads <exe dir>\ac4vr.dll. Otherwise this DLL only forwards: the normal flat game.
#include <windows.h>
#include <cwchar>

namespace {
HMODULE sys{};
void exe_dir(wchar_t* out) { GetModuleFileNameW(nullptr, out, MAX_PATH); if (auto* e = wcsrchr(out, L'\\')) e[1] = 0; }
}

#define AC4_FWD(n) extern "C" void* real_##n = nullptr;                                         \
    extern "C" __declspec(naked) void p_##n() { __asm { jmp dword ptr [real_##n] } }
AC4_FWD(GetFileVersionInfoA) AC4_FWD(GetFileVersionInfoByHandle) AC4_FWD(GetFileVersionInfoExA) AC4_FWD(GetFileVersionInfoExW)
AC4_FWD(GetFileVersionInfoSizeA) AC4_FWD(GetFileVersionInfoSizeExA) AC4_FWD(GetFileVersionInfoSizeExW) AC4_FWD(GetFileVersionInfoSizeW)
AC4_FWD(GetFileVersionInfoW) AC4_FWD(VerFindFileA) AC4_FWD(VerFindFileW) AC4_FWD(VerInstallFileA) AC4_FWD(VerInstallFileW)
AC4_FWD(VerLanguageNameA) AC4_FWD(VerLanguageNameW) AC4_FWD(VerQueryValueA) AC4_FWD(VerQueryValueW)

// The installer recognises our version.dll by this text.
extern "C" __declspec(dllexport) const char AC4VR_ProxyMarker[] = "[ac4vr-proxy]";

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID) {
    if (why != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(h);
    wchar_t p[MAX_PATH]{}; GetSystemDirectoryW(p, MAX_PATH); wcscat_s(p, L"\\version.dll");   // SysWOW64 for this 32-bit process
    sys = LoadLibraryW(p);
    if (!sys) return TRUE;
#define AC4_RES(n) real_##n = reinterpret_cast<void*>(GetProcAddress(sys, #n));
    AC4_RES(GetFileVersionInfoA) AC4_RES(GetFileVersionInfoByHandle) AC4_RES(GetFileVersionInfoExA) AC4_RES(GetFileVersionInfoExW)
    AC4_RES(GetFileVersionInfoSizeA) AC4_RES(GetFileVersionInfoSizeExA) AC4_RES(GetFileVersionInfoSizeExW) AC4_RES(GetFileVersionInfoSizeW)
    AC4_RES(GetFileVersionInfoW) AC4_RES(VerFindFileA) AC4_RES(VerFindFileW) AC4_RES(VerInstallFileA) AC4_RES(VerInstallFileW)
    AC4_RES(VerLanguageNameA) AC4_RES(VerLanguageNameW) AC4_RES(VerQueryValueA) AC4_RES(VerQueryValueW)
    wchar_t ini[MAX_PATH]; exe_dir(ini); wcscat_s(ini, L"ac4vr\\launch.ini");
    if (GetPrivateProfileIntW(L"AC4VR", L"VR", 0, ini) != 0) {
        wchar_t mod[MAX_PATH]; exe_dir(mod); wcscat_s(mod, L"ac4vr.dll");
        LoadLibraryW(mod);   // its DllMain only starts a thread; the real work runs off the loader lock
    }
    return TRUE;
}
