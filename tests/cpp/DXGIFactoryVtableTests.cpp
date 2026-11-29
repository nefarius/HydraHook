// Use the SDK's C interface to verify both factory hook slots at build time.
#define CINTERFACE
#include <dxgi1_2.h>

#include <cstddef>
#include "Game/Hook/DXGI.h"

static_assert(offsetof(IDXGIFactory2Vtbl, CreateSwapChain) ==
    DXGIHooking::Factory::CreateSwapChain * sizeof(void*));
static_assert(offsetof(IDXGIFactory2Vtbl, CreateSwapChainForHwnd) ==
    DXGIHooking::Factory::CreateSwapChainForHwnd * sizeof(void*));
