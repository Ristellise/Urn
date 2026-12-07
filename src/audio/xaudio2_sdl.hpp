#pragma once

#include "runtime/runtime.hpp"

namespace urn::audio {

void register_xaudio2_apis(win32::Runtime& rt);
void register_wow32_x3daudio();

} // namespace urn::audio
