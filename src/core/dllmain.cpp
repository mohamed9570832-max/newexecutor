// RobRush.dll — DllMain.
//
// On DLL_PROCESS_ATTACH we spawn a detached thread that runs the full init
// sequence. In debug builds a MessageBox confirms that DllMain actually ran;
// in release it is suppressed to avoid an extra window.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>

#include <thread>

namespace RobRush { void Init(); }

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
#ifdef _DEBUG
        MessageBoxW(nullptr,
                    L"RobRush DllMain executed!\n\nThe DLL was successfully injected.\nIf the GUI does not appear, the problem is in the hooks.",
                    L"RobRush — DLL Loaded",
                    MB_OK | MB_ICONINFORMATION);
#endif
        std::thread(RobRush::Init).detach();
    }
    return TRUE;
}
