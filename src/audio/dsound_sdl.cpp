#include "win32/wow32_bridge.hpp"
#include "win32/lowmem32.hpp"
#include "win32/runtime.hpp"
#include "common/log.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>

namespace urn::win32 {

namespace {

struct WAVEFORMATEX32 {
  uint16_t wFormatTag;
  uint16_t nChannels;
  uint32_t nSamplesPerSec;
  uint32_t nAvgBytesPerSec;
  uint16_t nBlockAlign;
  uint16_t wBitsPerSample;
  uint16_t cbSize;
};

struct DSBUFFERDESC32 {
  uint32_t dwSize;
  uint32_t dwFlags;
  uint32_t dwBufferBytes;
  uint32_t dwReserved;
  uint32_t lpwfxFormat; // WAVEFORMATEX32*
};

struct DSoundBufObj {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  bool is_primary = false;
  uint32_t flags = 0;
  uint32_t buf_bytes = 0;
  uint8_t* ring = nullptr; // in low-4GB memory!
  WAVEFORMATEX32 wfx{};
  SDL_AudioStream* stream = nullptr;
  std::mutex mtx;
  bool playing = false;
  bool looping = false;
  int32_t volume_mb = 0; // hundredths of dB (0 = 100%, -10000 = silent)
  int32_t pan = 0;
  uint32_t freq = 44100;
  uint32_t play_base_pos = 0;
  std::chrono::steady_clock::time_point play_start{};
};

struct DSoundObj {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
};

SDL_AudioFormat wfx_to_sdl_fmt(const WAVEFORMATEX32& wfx) {
  if (wfx.wFormatTag == 3 && wfx.wBitsPerSample == 32) return SDL_AUDIO_F32LE;
  if (wfx.wBitsPerSample == 8)  return SDL_AUDIO_U8;
  if (wfx.wBitsPerSample == 32) return SDL_AUDIO_S32LE;
  return SDL_AUDIO_S16LE;
}

uint32_t compute_play_cursor_locked(DSoundBufObj* b) {
  if (!b->playing || b->buf_bytes == 0) return b->play_base_pos % std::max<uint32_t>(1, b->buf_bytes);
  auto now = std::chrono::steady_clock::now();
  double sec = std::chrono::duration<double>(now - b->play_start).count();
  uint32_t bps = b->wfx.nAvgBytesPerSec ? b->wfx.nAvgBytesPerSec : (b->freq * std::max<uint16_t>(1, b->wfx.nChannels) * 2u);
  uint64_t adv = static_cast<uint64_t>(sec * static_cast<double>(bps));
  uint32_t align = std::max<uint16_t>(1, b->wfx.nBlockAlign);
  adv = (adv / align) * align;
  if (b->looping) {
    return static_cast<uint32_t>((b->play_base_pos + adv) % b->buf_bytes);
  }
  uint64_t pos = b->play_base_pos + adv;
  if (pos >= b->buf_bytes) {
    b->playing = false;
    b->play_base_pos = 0;
    return 0;
  }
  return static_cast<uint32_t>(pos);
}

void ensure_buf_stream_locked(DSoundBufObj* b) {
  if (b->stream || b->is_primary) return;
  if (!SDL_WasInit(SDL_INIT_AUDIO)) {
    SDL_InitSubSystem(SDL_INIT_AUDIO);
  }
  SDL_AudioSpec spec{};
  spec.format   = wfx_to_sdl_fmt(b->wfx);
  spec.channels = std::clamp<int>(b->wfx.nChannels ? b->wfx.nChannels : 2, 1, 8);
  spec.freq     = static_cast<int>(b->freq ? b->freq : 44100);
  b->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
  if (b->stream) {
    float gain = (b->volume_mb <= -9900) ? 0.0f : static_cast<float>(std::pow(10.0, b->volume_mb / 2000.0));
    SDL_SetAudioStreamGain(b->stream, gain);
    SDL_ResumeAudioStreamDevice(b->stream);
  }
}

// ---------------------------------------------------------------------------
// IDirectSoundBuffer COM methods (21 slots)
// ---------------------------------------------------------------------------

uint32_t dsb_QueryInterface(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  b->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t dsb_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<DSoundBufObj*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t dsb_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  uint32_t r = b->refs.fetch_sub(1) - 1;
  if (r == 0) {
    if (b->stream) SDL_DestroyAudioStream(b->stream);
    if (b->ring) low32_free(b->ring);
    b->~DSoundBufObj();
    low32_free(b);
  }
  return r;
}
uint32_t dsb_GetCaps(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  if (a[1]) {
    auto* c = static_cast<uint32_t*>(p32(a[1]));
    c[1] = b->flags;
    c[2] = b->buf_bytes;
    c[3] = 0;
    c[4] = 0;
  }
  return 0;
}
uint32_t dsb_GetCurrentPosition(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(b->mtx);
  uint32_t pc = compute_play_cursor_locked(b);
  uint32_t wc = b->buf_bytes ? ((pc + std::min<uint32_t>(b->buf_bytes / 8u, 4096u)) % b->buf_bytes) : 0;
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = pc;
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = wc;
  return 0;
}
uint32_t dsb_GetFormat(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = sizeof(WAVEFORMATEX32);
  if (a[1] && a[2] >= sizeof(WAVEFORMATEX32)) {
    std::memcpy(p32(a[1]), &b->wfx, sizeof(WAVEFORMATEX32));
  }
  return 0;
}
uint32_t dsb_GetVolume(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  if (a[1]) *static_cast<int32_t*>(p32(a[1])) = b->volume_mb;
  return 0;
}
uint32_t dsb_GetPan(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  if (a[1]) *static_cast<int32_t*>(p32(a[1])) = b->pan;
  return 0;
}
uint32_t dsb_GetFrequency(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = b->freq;
  return 0;
}
uint32_t dsb_GetStatus(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(b->mtx);
  compute_play_cursor_locked(b);
  uint32_t st = b->playing ? (1u | (b->looping ? 4u : 0u)) : 0u;
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = st;
  return 0;
}
uint32_t dsb_Initialize(const uint32_t*, cpu::Guest32Regs*) { return 0; }

uint32_t dsb_Lock(const uint32_t* a, cpu::Guest32Regs*) {
  // Lock(this, offset, bytes, &ptr1, &len1, &ptr2, &len2, flags)
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(b->mtx);
  if (!b->ring || b->buf_bytes == 0) return 0x80070057u;
  uint32_t flags = a[7];
  uint32_t off = (flags & 1u /*DSBLOCK_FROMWRITECURSOR*/) ? compute_play_cursor_locked(b) : (a[1] % b->buf_bytes);
  uint32_t len = (flags & 2u /*DSBLOCK_ENTIREBUFFER*/) ? b->buf_bytes : std::min<uint32_t>(a[2], b->buf_bytes);
  uint32_t len1 = std::min<uint32_t>(len, b->buf_bytes - off);
  uint32_t len2 = len - len1;
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = to32(b->ring + off);
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = len1;
  if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = len2 ? to32(b->ring) : 0u;
  if (a[6]) *static_cast<uint32_t*>(p32(a[6])) = len2;
  return 0;
}

uint32_t dsb_Unlock(const uint32_t* a, cpu::Guest32Regs*) {
  // Unlock(this, ptr1, len1, ptr2, len2)
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(b->mtx);
  if (!b->is_primary) {
    ensure_buf_stream_locked(b);
    if (b->stream && b->playing) {
      if (a[1] && a[2] > 0) SDL_PutAudioStreamData(b->stream, p32(a[1]), static_cast<int>(a[2]));
      if (a[3] && a[4] > 0) SDL_PutAudioStreamData(b->stream, p32(a[3]), static_cast<int>(a[4]));
    }
  }
  return 0;
}

uint32_t dsb_Play(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(b->mtx);
  b->looping = (a[3] & 1u) != 0;
  if (!b->playing) {
    b->playing = true;
    b->play_start = std::chrono::steady_clock::now();
    ensure_buf_stream_locked(b);
    if (b->stream) SDL_ResumeAudioStreamDevice(b->stream);
  }
  return 0;
}

uint32_t dsb_Stop(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(b->mtx);
  b->play_base_pos = compute_play_cursor_locked(b);
  b->playing = false;
  if (b->stream) SDL_ClearAudioStream(b->stream);
  return 0;
}

uint32_t dsb_SetCurrentPosition(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(b->mtx);
  b->play_base_pos = b->buf_bytes ? (a[1] % b->buf_bytes) : 0;
  b->play_start = std::chrono::steady_clock::now();
  return 0;
}

uint32_t dsb_SetFormat(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  if (a[1]) {
    std::lock_guard<std::mutex> lock(b->mtx);
    std::memcpy(&b->wfx, p32(a[1]), sizeof(WAVEFORMATEX32));
    b->freq = b->wfx.nSamplesPerSec ? b->wfx.nSamplesPerSec : 44100;
  }
  return 0;
}

uint32_t dsb_SetVolume(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(b->mtx);
  b->volume_mb = std::clamp<int32_t>(static_cast<int32_t>(a[1]), -10000, 0);
  if (b->stream) {
    float gain = (b->volume_mb <= -9900) ? 0.0f : static_cast<float>(std::pow(10.0, b->volume_mb / 2000.0));
    SDL_SetAudioStreamGain(b->stream, gain);
  }
  return 0;
}
uint32_t dsb_SetPan(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<DSoundBufObj*>(p32(a[0]))->pan = static_cast<int32_t>(a[1]);
  return 0;
}
uint32_t dsb_SetFrequency(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  if (a[1] > 0) b->freq = a[1];
  return 0;
}
uint32_t dsb_Restore(const uint32_t*, cpu::Guest32Regs*) { return 0; }

uint32_t get_dsb_vtable32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    auto* v = static_cast<uint32_t*>(low32_calloc(21, sizeof(uint32_t)));
    const char* names[21] = {
      "__dsb_QI", "__dsb_AddRef", "__dsb_Release", "__dsb_GetCaps",
      "__dsb_GetCurrentPosition", "__dsb_GetFormat", "__dsb_GetVolume",
      "__dsb_GetPan", "__dsb_GetFrequency", "__dsb_GetStatus", "__dsb_Initialize",
      "__dsb_Lock", "__dsb_Play", "__dsb_SetCurrentPosition", "__dsb_SetFormat",
      "__dsb_SetVolume", "__dsb_SetPan", "__dsb_SetFrequency", "__dsb_Stop",
      "__dsb_Unlock", "__dsb_Restore"
    };
    for (int i = 0; i < 21; ++i) {
      v[i] = to32(resolve_wow32_import("dsound.dll", names[i], 0, false, true));
    }
    s_v = to32(v);
  }
  return s_v;
}

// ---------------------------------------------------------------------------
// IDirectSound COM methods (11 slots)
// ---------------------------------------------------------------------------

uint32_t ds_QueryInterface(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  static_cast<DSoundObj*>(p32(a[0]))->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t ds_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<DSoundObj*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t ds_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<DSoundObj*>(p32(a[0]));
  uint32_t r = s->refs.fetch_sub(1) - 1;
  if (r == 0) { s->~DSoundObj(); low32_free(s); }
  return r;
}

uint32_t ds_CreateSoundBuffer(const uint32_t* a, cpu::Guest32Regs*) {
  const auto* desc = static_cast<const DSBUFFERDESC32*>(p32(a[1]));
  if (!desc || !a[2]) return 0x80070057u;
  void* mem = low32_calloc(1, sizeof(DSoundBufObj));
  auto* b = new (mem) DSoundBufObj();
  b->vtbl32 = get_dsb_vtable32();
  b->flags = desc->dwFlags;
  b->is_primary = (desc->dwFlags & 1u /*DSBCAPS_PRIMARYBUFFER*/) != 0;
  b->buf_bytes = desc->dwBufferBytes ? desc->dwBufferBytes : 65536u;
  if (desc->lpwfxFormat) {
    std::memcpy(&b->wfx, p32(desc->lpwfxFormat), sizeof(WAVEFORMATEX32));
  } else {
    b->wfx = WAVEFORMATEX32{1, 2, 44100, 176400, 4, 16, 0};
  }
  b->freq = b->wfx.nSamplesPerSec ? b->wfx.nSamplesPerSec : 44100;
  if (!b->is_primary) {
    b->ring = static_cast<uint8_t*>(low32_calloc(1, b->buf_bytes));
  }
  *static_cast<uint32_t*>(p32(a[2])) = to32(b);
  URN_INFO("dsound", "CreateSoundBuffer(primary=%d, bytes=%u, %uHz %uch %ubit) -> 0x%08x",
           b->is_primary ? 1 : 0, b->buf_bytes, b->freq, b->wfx.nChannels, b->wfx.wBitsPerSample, to32(b));
  return 0;
}

uint32_t ds_GetCaps(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) {
    auto* c = static_cast<uint32_t*>(p32(a[1]));
    uint32_t sz = c[0];
    std::memset(c, 0, sz);
    c[0] = sz;
    c[1] = 0x00000FFF; // all primary/secondary PCM formats supported
    c[2] = 8000; c[3] = 192000;
    c[4] = 1; c[5] = 64;
  }
  return 0;
}
uint32_t ds_DuplicateSoundBuffer(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || !a[2]) return 0x80070057u;
  static_cast<DSoundBufObj*>(p32(a[1]))->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[1];
  return 0;
}
uint32_t ds_SetCooperativeLevel(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t ds_Compact(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t ds_GetSpeakerConfig(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0x00000004u; // DSSPEAKER_STEREO
  return 0;
}
uint32_t ds_SetSpeakerConfig(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t ds_Initialize(const uint32_t*, cpu::Guest32Regs*) { return 0; }

uint32_t get_ds_vtable32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    auto* v = static_cast<uint32_t*>(low32_calloc(11, sizeof(uint32_t)));
    const char* names[11] = {
      "__ds_QI", "__ds_AddRef", "__ds_Release", "__ds_CreateSoundBuffer",
      "__ds_GetCaps", "__ds_DuplicateSoundBuffer", "__ds_SetCooperativeLevel",
      "__ds_Compact", "__ds_GetSpeakerConfig", "__ds_SetSpeakerConfig", "__ds_Initialize"
    };
    for (int i = 0; i < 11; ++i) {
      v[i] = to32(resolve_wow32_import("dsound.dll", names[i], 0, false, true));
    }
    s_v = to32(v);
  }
  return s_v;
}

uint32_t w32_DirectSoundCreate(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  void* mem = low32_calloc(1, sizeof(DSoundObj));
  auto* obj = new (mem) DSoundObj();
  obj->vtbl32 = get_ds_vtable32();
  *static_cast<uint32_t*>(p32(a[1])) = to32(obj);
  URN_INFO("dsound", "DirectSoundCreate -> SDL3 AudioStream backend (0x%08x)", to32(obj));
  return 0; // DS_OK
}

uint32_t w32_DirectSoundEnumerateW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* desc = static_cast<char16_t*>(low32_calloc(32, sizeof(char16_t)));
  auto* mod  = static_cast<char16_t*>(low32_calloc(16, sizeof(char16_t)));
  std::memcpy(desc, u"Primary Sound Driver", 42);
  uint32_t cb_args[4] = {0, to32(desc), to32(mod), a[1]};
  cpu::call_guest32(a[0], cb_args, 4);
  low32_free(desc);
  low32_free(mod);
  return 0;
}

} // namespace

void register_wow32_dsound() {
  reg32_custom("dsound.dll", "DirectSoundCreate",        3, w32_DirectSoundCreate);
  reg32_custom("dsound.dll", "DirectSoundCreate8",       3, w32_DirectSoundCreate);
  reg32_custom("dsound.dll", "DirectSoundEnumerateW",    2, w32_DirectSoundEnumerateW);
  reg32_custom("dsound.dll", "DirectSoundEnumerateA",    2, w32_DirectSoundEnumerateW);

  reg32_custom("dsound.dll", "__ds_QI",                  3, ds_QueryInterface);
  reg32_custom("dsound.dll", "__ds_AddRef",              1, ds_AddRef);
  reg32_custom("dsound.dll", "__ds_Release",             1, ds_Release);
  reg32_custom("dsound.dll", "__ds_CreateSoundBuffer",   4, ds_CreateSoundBuffer);
  reg32_custom("dsound.dll", "__ds_GetCaps",             2, ds_GetCaps);
  reg32_custom("dsound.dll", "__ds_DuplicateSoundBuffer",3, ds_DuplicateSoundBuffer);
  reg32_custom("dsound.dll", "__ds_SetCooperativeLevel", 3, ds_SetCooperativeLevel);
  reg32_custom("dsound.dll", "__ds_Compact",             1, ds_Compact);
  reg32_custom("dsound.dll", "__ds_GetSpeakerConfig",    2, ds_GetSpeakerConfig);
  reg32_custom("dsound.dll", "__ds_SetSpeakerConfig",    2, ds_SetSpeakerConfig);
  reg32_custom("dsound.dll", "__ds_Initialize",          2, ds_Initialize);

  reg32_custom("dsound.dll", "__dsb_QI",                 3, dsb_QueryInterface);
  reg32_custom("dsound.dll", "__dsb_AddRef",             1, dsb_AddRef);
  reg32_custom("dsound.dll", "__dsb_Release",            1, dsb_Release);
  reg32_custom("dsound.dll", "__dsb_GetCaps",            2, dsb_GetCaps);
  reg32_custom("dsound.dll", "__dsb_GetCurrentPosition", 3, dsb_GetCurrentPosition);
  reg32_custom("dsound.dll", "__dsb_GetFormat",          4, dsb_GetFormat);
  reg32_custom("dsound.dll", "__dsb_GetVolume",          2, dsb_GetVolume);
  reg32_custom("dsound.dll", "__dsb_GetPan",             2, dsb_GetPan);
  reg32_custom("dsound.dll", "__dsb_GetFrequency",       2, dsb_GetFrequency);
  reg32_custom("dsound.dll", "__dsb_GetStatus",          2, dsb_GetStatus);
  reg32_custom("dsound.dll", "__dsb_Initialize",         3, dsb_Initialize);
  reg32_custom("dsound.dll", "__dsb_Lock",               8, dsb_Lock);
  reg32_custom("dsound.dll", "__dsb_Play",               4, dsb_Play);
  reg32_custom("dsound.dll", "__dsb_SetCurrentPosition", 2, dsb_SetCurrentPosition);
  reg32_custom("dsound.dll", "__dsb_SetFormat",          2, dsb_SetFormat);
  reg32_custom("dsound.dll", "__dsb_SetVolume",          2, dsb_SetVolume);
  reg32_custom("dsound.dll", "__dsb_SetPan",             2, dsb_SetPan);
  reg32_custom("dsound.dll", "__dsb_SetFrequency",       2, dsb_SetFrequency);
  reg32_custom("dsound.dll", "__dsb_Stop",               1, dsb_Stop);
  reg32_custom("dsound.dll", "__dsb_Unlock",             5, dsb_Unlock);
  reg32_custom("dsound.dll", "__dsb_Restore",            1, dsb_Restore);
}

} // namespace urn::win32
