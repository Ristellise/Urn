#pragma once

#include "runtime/runtime.hpp"

namespace urn::audio {

void register_xaudio2_apis(win32::Runtime& rt);
void register_wow32_x3daudio();
bool try_create_xaudio27_com64(const void* clsid, void** ppv);
uint32_t create_xaudio27_instance32(uint32_t ppv32);
uint32_t create_xaudio27_fx32(bool is_reverb, uint32_t ppv32);

} // namespace urn::audio
