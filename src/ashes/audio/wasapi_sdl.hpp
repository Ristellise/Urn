#pragma once

#include "runtime/win32_types.hpp"

namespace urn::audio {

// Called by ole32::CoCreateInstance when CLSID == CLSID_MMDeviceEnumerator.
// Returns true and populates *ppv if handled.
bool try_create_wasapi_instance(const void* clsid_guid, const void* riid_guid, void** ppv);

// 32-bit COM IMMDeviceEnumerator factory (<2 GB lowmem32) sharing the same SDL3 WASAPI core.
uint32_t create_wasapi_enumerator32(uint32_t ppv32);

} // namespace urn::audio
