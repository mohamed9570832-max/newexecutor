#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>

#include <cstdint>

namespace Hooks {
bool InstallAll();
void RemoveAll();
void ToggleOverlay();
bool IsOverlayVisible();
uintptr_t CapturedLuaState();
}
