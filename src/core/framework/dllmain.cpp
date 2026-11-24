#include "framework.h"

#include "core/util/log.h"

#include <windows.h>
#include <atomic>
#include <string>
namespace aa { std::string HashFile(const std::wstring& path); }
namespace { std::atomic<DWORD> identity{0}; std::string exeHash; }
extern "C" __declspec(dllexport) DWORD WINAPI AA_Identity() { return identity.load(); }

namespace {

DWORD WINAPI InitThread(LPVOID) {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    auto* name = wcsrchr(path, L'\\');
    // Assassin's Creed IV Black Flag (2013), Steam AC4BFSP.exe. The engine addresses are checked by signature in the game
    // module (ac4_stereo install), so the hash is only logged; any other exe stays flat.
    if (_wcsicmp(name ? name + 1 : path, L"AC4BFSP.exe") != 0) {
        OutputDebugStringA("[AC4VR] not AC4BFSP.exe; VR not started\n");
        identity.store(2); return 0;
    }
    exeHash = aa::HashFile(path);
    identity.store(1);
    bvr::framework::init();
    BVR_LOG("[ac4 identity] game exe: AC4BFSP.exe sha256 %s", exeHash.c_str());
    return 0;
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        // All real work happens off the loader lock.
        HANDLE thread = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
        if (thread) CloseHandle(thread);
    } else if (reason == DLL_PROCESS_DETACH) {
        BVR_LOG("shutdown: DLL_PROCESS_DETACH (orderly process exit)");
    }
    return TRUE;
}
