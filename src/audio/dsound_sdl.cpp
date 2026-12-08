#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "runtime/win32_types.hpp"
#include "kernel/object_table.hpp"
#include "common/log.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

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

struct DSoundNotifyPos {
  uint32_t offset = 0;
  void*    event = nullptr;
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
  bool bound = false;
  std::mutex mtx;
  bool playing = false;
  bool looping = false;
  int32_t volume_mb = 0; // hundredths of dB (0 = 100%, -10000 = silent)
  int32_t pan = 0;
  uint32_t freq = 44100;
  uint32_t play_cursor = 0;
  std::vector<DSoundNotifyPos> notifies;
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

// Real hardware-driven DirectSound DMA ring-buffer pull callback!
// Pulls exact bytes from `b->ring` at `b->play_cursor`, advancing `play_cursor`
// in lockstep with the real SDL3 playback device (zero gaps, zero pre-fill drops).
void SDLCALL dsound_stream_callback(void* userdata, SDL_AudioStream* stream,
                                    int additional_amount, int /*total_amount*/) {
  auto* b = static_cast<DSoundBufObj*>(userdata);
  if (!b || additional_amount <= 0) return;

  std::vector<uint8_t> tmp(static_cast<size_t>(additional_amount), 0);
  std::vector<void*> to_signal;
  {
    std::lock_guard<std::mutex> lock(b->mtx);
    if (b->playing && b->ring && b->buf_bytes > 0) {
      uint32_t align = std::max<uint16_t>(1, b->wfx.nBlockAlign);
      uint32_t want = (static_cast<uint32_t>(additional_amount) / align) * align;
      uint32_t copied = 0;
      while (copied < want) {
        uint32_t old_pos = b->play_cursor;
        uint32_t avail = b->buf_bytes - old_pos;
        uint32_t chunk = std::min(want - copied, avail);
        std::memcpy(tmp.data() + copied, b->ring + old_pos, chunk);
        copied += chunk;
        uint32_t new_pos = old_pos + chunk;
        bool hit_end = (new_pos >= b->buf_bytes);
        bool stopped_now = false;
        if (hit_end) {
          b->play_cursor = 0;
          if (!b->looping) {
            b->playing = false;
            stopped_now = true;
          }
        } else {
          b->play_cursor = new_pos;
        }
        for (const auto& np : b->notifies) {
          if (!np.event) continue;
          if (np.offset == 0xFFFFFFFFu /*DSBPN_OFFSETSTOP*/) {
            if (stopped_now) to_signal.push_back(np.event);
          } else if (np.offset >= old_pos && np.offset < new_pos) {
            to_signal.push_back(np.event);
          }
        }
        if (stopped_now) break;
      }
      // Apply DirectSound stereo pan (-10000 = full left, 0 = center, +10000 = full right)
      if (b->pan != 0 && b->wfx.nChannels == 2 && b->wfx.wBitsPerSample == 16 && copied >= 4) {
        float l_gain = (b->pan > 0) ? static_cast<float>(std::pow(10.0, -b->pan / 2000.0)) : 1.0f;
        float r_gain = (b->pan < 0) ? static_cast<float>(std::pow(10.0,  b->pan / 2000.0)) : 1.0f;
        auto* s16 = reinterpret_cast<int16_t*>(tmp.data());
        uint32_t frames = copied / 4u;
        for (uint32_t i = 0; i < frames; ++i) {
          s16[i * 2 + 0] = static_cast<int16_t>(s16[i * 2 + 0] * l_gain);
          s16[i * 2 + 1] = static_cast<int16_t>(s16[i * 2 + 1] * r_gain);
        }
      }
    }
  }
  SDL_PutAudioStreamData(stream, tmp.data(), additional_amount);
  // Signal DirectSound streaming notification events OUTSIDE b->mtx!
  for (void* ev : to_signal) {
    kernel::set_event(ev);
  }
}

std::mutex g_ds_dev_mtx;
SDL_AudioDeviceID g_ds_dev = 0;

SDL_AudioDeviceID ensure_shared_dsound_device() {
  std::lock_guard<std::mutex> lk(g_ds_dev_mtx);
  if (g_ds_dev != 0) return g_ds_dev;
  if (!SDL_WasInit(SDL_INIT_AUDIO)) {
    SDL_InitSubSystem(SDL_INIT_AUDIO);
  }
  g_ds_dev = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, nullptr);
  if (g_ds_dev != 0) {
    SDL_ResumeAudioDevice(g_ds_dev);
  }
  return g_ds_dev;
}

// ---------------------------------------------------------------------------
// IDirectSoundBuffer COM methods (21 slots)
// ---------------------------------------------------------------------------

struct DSoundNotifyObj {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  DSoundBufObj* buf = nullptr;
};
uint32_t dsb_Release(const uint32_t* a, cpu::Guest32Regs*);
uint32_t dsn_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<DSoundNotifyObj*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t dsn_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* n = static_cast<DSoundNotifyObj*>(p32(a[0]));
  uint32_t r = n->refs.fetch_sub(1) - 1;
  if (r == 0) {
    if (n->buf) {
      uint32_t ra[1] = {to32(n->buf)};
      dsb_Release(ra, nullptr);
    }
    n->~DSoundNotifyObj();
    low32_free(n);
  }
  return r;
}
uint32_t dsn_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  static_cast<DSoundNotifyObj*>(p32(a[0]))->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t dsn_SetNotificationPositions(const uint32_t* a, cpu::Guest32Regs*) {
  auto* n = static_cast<DSoundNotifyObj*>(p32(a[0]));
  if (!n || !n->buf) return 0x80070057u;
  uint32_t cnt = a[1];
  const auto* pos32 = static_cast<const uint32_t*>(p32(a[2]));
  std::lock_guard<std::mutex> lock(n->buf->mtx);
  n->buf->notifies.clear();
  if (cnt > 0 && pos32 && cnt <= 256) {
    n->buf->notifies.reserve(cnt);
    for (uint32_t i = 0; i < cnt; ++i) {
      uint32_t off = pos32[i * 2 + 0];
      void* ev = unwrap_h32(pos32[i * 2 + 1]);
      if (ev && ev != kInvalidHandle) {
        n->buf->notifies.push_back(DSoundNotifyPos{off, ev});
      }
    }
  }
  return 0;
}
uint32_t get_dsn_vtable32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    auto* v = static_cast<uint32_t*>(low32_calloc(4, sizeof(uint32_t)));
    v[0] = to32(resolve_wow32_import("dsound.dll", "__dsn_QI", 0, false, true));
    v[1] = to32(resolve_wow32_import("dsound.dll", "__dsn_AddRef", 0, false, true));
    v[2] = to32(resolve_wow32_import("dsound.dll", "__dsn_Release", 0, false, true));
    v[3] = to32(resolve_wow32_import("dsound.dll", "__dsn_SetNotify", 0, false, true));
    s_v = to32(v);
  }
  return s_v;
}

uint32_t dsb_QueryInterface(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  if (a[1] && *static_cast<const uint32_t*>(p32(a[1])) == 0xB0210783u /*IID_IDirectSoundNotify*/) {
    auto* n = new (low32_calloc(1, sizeof(DSoundNotifyObj))) DSoundNotifyObj();
    n->vtbl32 = get_dsn_vtable32();
    n->buf = b;
    b->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(n);
    return 0;
  }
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
    SDL_AudioStream* st = nullptr;
    {
      std::lock_guard<std::mutex> lock(b->mtx);
      b->playing = false;
      st = b->stream;
      b->stream = nullptr;
    }
    if (st) {
      SDL_UnbindAudioStream(st);
      SDL_DestroyAudioStream(st);
    }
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
  uint32_t pc = b->buf_bytes ? (b->play_cursor % b->buf_bytes) : 0;
  uint32_t align = std::max<uint16_t>(1, b->wfx.nBlockAlign);
  uint32_t lead = ((std::min<uint32_t>(b->buf_bytes / 16u, 2048u)) / align) * align;
  uint32_t wc = b->buf_bytes ? ((pc + lead) % b->buf_bytes) : 0;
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
  uint32_t off = (flags & 1u /*DSBLOCK_FROMWRITECURSOR*/) ? (b->play_cursor % b->buf_bytes) : (a[1] % b->buf_bytes);
  uint32_t len = (flags & 2u /*DSBLOCK_ENTIREBUFFER*/) ? b->buf_bytes : std::min<uint32_t>(a[2], b->buf_bytes);
  uint32_t len1 = std::min<uint32_t>(len, b->buf_bytes - off);
  uint32_t len2 = len - len1;
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = to32(b->ring + off);
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = len1;
  if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = len2 ? to32(b->ring) : 0u;
  if (a[6]) *static_cast<uint32_t*>(p32(a[6])) = len2;
  return 0;
}

uint32_t dsb_Unlock(const uint32_t*, cpu::Guest32Regs*) {
  // Data is already written directly into `b->ring`; the real-time SDL audio callback pulls it!
  return 0;
}

uint32_t dsb_Play(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  SDL_AudioStream* st = nullptr;
  bool need_bind = false;
  float gain = 1.0f;
  {
    std::lock_guard<std::mutex> lock(b->mtx);
    b->looping = (a[3] & 1u) != 0;
    b->playing = true;
    gain = (b->volume_mb <= -9900) ? 0.0f : static_cast<float>(std::pow(10.0, b->volume_mb / 2000.0));
    if (!b->stream && !b->is_primary) {
      SDL_AudioSpec spec{};
      spec.format   = wfx_to_sdl_fmt(b->wfx);
      spec.channels = std::clamp<int>(b->wfx.nChannels ? b->wfx.nChannels : 2, 1, 8);
      spec.freq     = static_cast<int>(b->freq ? b->freq : 44100);
      b->stream = SDL_CreateAudioStream(&spec, nullptr);
      if (b->stream) {
        SDL_SetAudioStreamGetCallback(b->stream, dsound_stream_callback, b);
      }
    }
    st = b->stream;
    if (st && !b->bound) {
      b->bound = true;
      need_bind = true;
    }
  }
  // Always call SDL device/stream functions OUTSIDE `b->mtx` (`SDL_dev_lock -> b->mtx` hierarchy)!
  if (st) {
    SDL_SetAudioStreamGain(st, gain);
    if (need_bind) {
      SDL_AudioDeviceID dev = ensure_shared_dsound_device();
      if (dev == 0 || !SDL_BindAudioStream(dev, st)) {
        std::lock_guard<std::mutex> lock(b->mtx);
        b->bound = false;
      }
    }
  }
  return 0;
}

uint32_t dsb_Stop(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  SDL_AudioStream* st = nullptr;
  bool was_bound = false;
  std::vector<void*> stop_evs;
  {
    std::lock_guard<std::mutex> lock(b->mtx);
    b->playing = false;
    st = b->stream;
    was_bound = b->bound;
    b->bound = false;
    for (const auto& np : b->notifies) {
      if (np.offset == 0xFFFFFFFFu && np.event) stop_evs.push_back(np.event);
    }
  }
  if (st) {
    if (was_bound) SDL_UnbindAudioStream(st);
    SDL_ClearAudioStream(st);
  }
  for (void* ev : stop_evs) kernel::set_event(ev);
  return 0;
}

uint32_t dsb_SetCurrentPosition(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  SDL_AudioStream* st = nullptr;
  {
    std::lock_guard<std::mutex> lock(b->mtx);
    b->play_cursor = b->buf_bytes ? (a[1] % b->buf_bytes) : 0;
    st = b->stream;
  }
  if (st) SDL_ClearAudioStream(st);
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
  SDL_AudioStream* st = nullptr;
  float gain = 1.0f;
  {
    std::lock_guard<std::mutex> lock(b->mtx);
    b->volume_mb = std::clamp<int32_t>(static_cast<int32_t>(a[1]), -10000, 0);
    gain = (b->volume_mb <= -9900) ? 0.0f : static_cast<float>(std::pow(10.0, b->volume_mb / 2000.0));
    st = b->stream;
  }
  if (st) SDL_SetAudioStreamGain(st, gain);
  return 0;
}
uint32_t dsb_SetPan(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<DSoundBufObj*>(p32(a[0]))->pan = static_cast<int32_t>(a[1]);
  return 0;
}
uint32_t dsb_SetFrequency(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  SDL_AudioStream* st = nullptr;
  SDL_AudioSpec spec{};
  if (a[1] > 0) {
    {
      std::lock_guard<std::mutex> lock(b->mtx);
      b->freq = a[1];
      spec.format = wfx_to_sdl_fmt(b->wfx);
      spec.channels = std::clamp<int>(b->wfx.nChannels ? b->wfx.nChannels : 2, 1, 8);
      spec.freq = static_cast<int>(b->freq);
      st = b->stream;
    }
    if (st) SDL_SetAudioStreamFormat(st, &spec, nullptr);
  }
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
    c[1] = 0x00000FFF;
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
  URN_INFO("dsound", "DirectSoundCreate -> SDL3 AudioStream DMA backend (0x%08x)", to32(obj));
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

uint32_t w32_GetDeviceID(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT GetDeviceID(LPCGUID pGuidSrc, LPGUID pGuidDest)
  if (!a[0] || !a[1]) return 0x80070057u;
  std::memcpy(p32(a[1]), p32(a[0]), 16);
  return 0; // DS_OK
}

} // namespace

uint32_t create_dsound_instance32(uint32_t ppv32) {
  uint32_t args[3] = {0, ppv32, 0};
  return w32_DirectSoundCreate(args, nullptr);
}

void register_wow32_dsound() {
  reg32_custom("dsound.dll", "DirectSoundCreate",        3, w32_DirectSoundCreate);
  reg32_custom("dsound.dll", "ord_1",                    3, w32_DirectSoundCreate);
  reg32_custom("dsound.dll", "DirectSoundCreate8",       3, w32_DirectSoundCreate);
  reg32_custom("dsound.dll", "ord_11",                   3, w32_DirectSoundCreate);
  reg32_custom("dsound.dll", "GetDeviceID",              2, w32_GetDeviceID);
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

  reg32_custom("dsound.dll", "__dsn_QI",                 3, dsn_QI);
  reg32_custom("dsound.dll", "__dsn_AddRef",             1, dsn_AddRef);
  reg32_custom("dsound.dll", "__dsn_Release",            1, dsn_Release);
  reg32_custom("dsound.dll", "__dsn_SetNotify",          3, dsn_SetNotificationPositions);
}

} // namespace urn::win32
