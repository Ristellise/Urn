#pragma once

#ifndef DXVK_NATIVE
#define DXVK_NATIVE 1
#endif
#include "d3d9.h"

namespace urn::win32::d3d9_gles3 {

// Returns true when URN_D3D9_BACKEND selects GLES 3.0 / OpenGL 3.3 Core
// (`gles3`, or `auto` on ARM Mali / non-Vulkan Android GPUs).
bool should_use_gles3();

// Creates a genuine IDirect3D9 implementation backed by OpenGL ES 3.0 (Android)
// or OpenGL 3.3 Core (Linux), sharing the exact same 32-bit COM bridge & batcher.
IDirect3D9* create_d3d9(UINT sdk_version);

} // namespace urn::win32::d3d9_gles3
