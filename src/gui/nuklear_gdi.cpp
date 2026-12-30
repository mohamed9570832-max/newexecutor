// AlphaBlend() lives in gdi32.dll. Add the import library at the very top
// so the linker always resolves it regardless of link-line ordering.
#pragma comment(lib, "gdi32.lib")

// Nuklear core + GDI backend implementation for the ExoGen desktop GUI (EXE).
//
// Nuklear is a single-header immediate-mode GUI library. The core
// implementation (NK_IMPLEMENTATION) must live in exactly one translation
// unit per binary; the GDI backend implementation (NK_GDI_IMPLEMENTATION)
// provides the Win32/GDI platform layer (window, input, rendering).
//
// nuklear_gdi.h relies on nuklear.h being included first, so both are
// included here in the same TU.

#define NK_IMPLEMENTATION
#include "thirdparty/nuklear/nuklear.h"

#define NK_GDI_IMPLEMENTATION
#include "thirdparty/nuklear/nuklear_gdi.h"
