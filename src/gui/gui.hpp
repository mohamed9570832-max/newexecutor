#pragma once

#include <cstdint>
#include <string>

struct ID3D11Device;
struct ID3D11DeviceContext;

namespace GUI {

// In-game overlay (injected DLL side) backed by the Nuklear D3D11 backend.
//
// The Present hook owns the D3D11 device/context; it calls InitOverlay once
// when the device is first available, Render() every frame, and HandleEvent()
// from the WndProc hook for input.

// Initialize the Nuklear context with the D3D11 device. Must be called once
// before Render(). Returns false on failure.
bool InitOverlay(ID3D11Device* device, ID3D11DeviceContext* context,
                 int width, int height);

// Resize the overlay backing buffer when the swap chain resizes.
void ResizeOverlay(int width, int height);

// Render one frame. Called from the Present hook.
void Render();

// Forward a window message to Nuklear for input. Returns true when consumed
// by the overlay so the host WndProc can skip it.
bool HandleEvent(void* hwnd, unsigned int msg,
                 unsigned long long wparam, unsigned long long lparam);

// Tear down the overlay context.
void Shutdown();

// Append a script to the editor buffer.
void LoadScriptToEditor(const std::string& source);

}  // namespace GUI
