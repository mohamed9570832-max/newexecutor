// Nuklear core + D3D11 backend implementation for the ExoGen in-game overlay
// (injected DLL).
//
// The core implementation (NK_IMPLEMENTATION) lives in this single TU for
// the DLL binary; the D3D11 backend (NK_D3D11_IMPLEMENTATION) provides the
// DirectX 11 rendering layer used by the Present hook.

#define NK_IMPLEMENTATION
#include "thirdparty/nuklear/nuklear.h"

#define NK_D3D11_IMPLEMENTATION
#include "thirdparty/nuklear/nuklear_d3d11.h"
