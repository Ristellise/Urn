#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "runtime/win32_types.hpp"
#include "ashes/kernel/object_table.hpp"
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
  std::mutex mtx;
  std::atomic<bool> playing_fast{false};
  bool registered = false;
  bool playing = false;
  bool looping = false;
  int32_t volume_mb = 0; // hundredths of dB (0 = 100%, -10000 = silent)
  int32_t pan = 0;
  float gain_l = 1.0f;
  float gain_r = 1.0f;
  uint32_t freq = 44100;
  uint32_t play_cursor = 0;
  double play_frame_f = 0.0;
  std::vector<DSoundNotifyPos> notifies;
};

struct DSoundObj {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
};

constexpr int kMixerRate = 48000;

void update_buf_gains_locked(DSoundBufObj* b) {
  float g = (b->volume_mb <= -9900) ? 0.0f : static_cast<float>(std::pow(10.0, b->volume_mb / 2000.0));
  float lg = (b->pan > 0) ? static_cast<float>(std::pow(10.0, -b->pan / 2000.0)) : 1.0f;
  float rg = (b->pan < 0) ? static_cast<float>(std::pow(10.0,  b->pan / 2000.0)) : 1.0f;
  b->gain_l = g * lg;
  b->gain_r = g * rg;
}

inline void read_sample_lr(const uint8_t* ring, uint32_t frame_idx, uint32_t total_frames,
                           const WAVEFORMATEX32& wfx, uint32_t align, float& out_l, float& out_r) {
  if (total_frames == 0) { out_l = out_r = 0.0f; return; }
  uint32_t fi = frame_idx % total_frames;
  const uint8_t* p = ring + static_cast<size_t>(fi) * align;
  uint16_t ch = wfx.nChannels ? wfx.nChannels : 1;
  uint16_t bits = wfx.wBitsPerSample ? wfx.wBitsPerSample : 16;
  if (wfx.wFormatTag == 3 && bits == 32) {
    float l = 0.0f, r = 0.0f;
    std::memcpy(&l, p, 4);
    if (ch >= 2) std::memcpy(&r, p + 4, 4); else r = l;
    out_l = l; out_r = r;
  } else if (bits == 16) {
    int16_t l = 0, r = 0;
    std::memcpy(&l, p, 2);
    if (ch >= 2) std::memcpy(&r, p + 2, 2); else r = l;
    constexpr float kInv16 = 1.0f / 32768.0f;
    out_l = l * kInv16; out_r = r * kInv16;
  } else if (bits == 8) {
    constexpr float kInv8 = 1.0f / 128.0f;
    out_l = (static_cast<int>(p[0]) - 128) * kInv8;
    out_r = (ch >= 2) ? ((static_cast<int>(p[1]) - 128) * kInv8) : out_l;
  } else if (bits == 32) {
    int32_t l = 0, r = 0;
    std::memcpy(&l, p, 4);
    if (ch >= 2) std::memcpy(&r, p + 4, 4); else r = l;
    constexpr float kInv32 = 1.0f / 2147483648.0f;
    out_l = static_cast<float>(l * kInv32);
    out_r = static_cast<float>(r * kInv32);
  } else {
    out_l = out_r = 0.0f;
  }
}

std::mutex g_mixer_mtx;
std::vector<DSoundBufObj*> g_mixer_bufs;

// Single persistent zero-stall 48 kHz stereo float32 software mixer!
// Never requires SDL_BindAudioStream / SDL_UnbindAudioStream on Play/Stop/Release,
// eliminating 18ms+ main-thread AAudio lock stalls on Android.
void SDLCALL dsound_mixer_callback(void* /*userdata*/, SDL_AudioStream* stream,
                                   int additional_amount, int /*total_amount*/) {
  if (additional_amount <= 0) return;
  uint32_t out_frames = static_cast<uint32_t>(additional_amount) / (2u * sizeof(float));
  if (out_frames == 0) return;

  static thread_local std::vector<float> s_mix;
  static thread_local std::vector<void*> s_to_signal;
  size_t need_floats = static_cast<size_t>(out_frames) * 2u;
  if (s_mix.size() < need_floats) s_mix.resize(need_floats);
  std::memset(s_mix.data(), 0, need_floats * sizeof(float));
  s_to_signal.clear();

  bool any_audio = false;
  {
    std::lock_guard<std::mutex> mlk(g_mixer_mtx);
    for (DSoundBufObj* b : g_mixer_bufs) {
      if (!b || !b->playing_fast.load(std::memory_order_acquire)) continue;
      std::lock_guard<std::mutex> lock(b->mtx);
      if (!b->playing || !b->ring || b->buf_bytes == 0) continue;

      uint32_t align = std::max<uint16_t>(1, b->wfx.nBlockAlign ? b->wfx.nBlockAlign
          : static_cast<uint16_t>((b->wfx.nChannels ? b->wfx.nChannels : 2) *
                                  ((b->wfx.wBitsPerSample ? b->wfx.wBitsPerSample : 16) / 8)));
      uint32_t total_frames = b->buf_bytes / align;
      if (total_frames == 0) continue;

      uint32_t freq = std::clamp<uint32_t>(b->freq ? b->freq : 44100u, 1000u, 192000u);
      double step = static_cast<double>(freq) / static_cast<double>(kMixerRate);
      float gl = b->gain_l;
      float gr = b->gain_r;
      double pos_f = b->play_frame_f;
      uint32_t old_byte_pos = b->play_cursor;
      bool stopped_now = false;
      bool wrapped = false;

      for (uint32_t i = 0; i < out_frames; ++i) {
        if (pos_f >= static_cast<double>(total_frames)) {
          if (b->looping) {
            pos_f = std::fmod(pos_f, static_cast<double>(total_frames));
            wrapped = true;
          } else {
            b->playing = false;
            b->playing_fast.store(false, std::memory_order_release);
            pos_f = 0.0;
            stopped_now = true;
            break;
          }
        }
        uint32_t idx0 = static_cast<uint32_t>(pos_f);
        float frac = static_cast<float>(pos_f - static_cast<double>(idx0));
        float l0 = 0.0f, r0 = 0.0f;
        read_sample_lr(b->ring, idx0, total_frames, b->wfx, align, l0, r0);
        if (frac > 1e-4f && (b->looping || idx0 + 1 < total_frames)) {
          float l1 = 0.0f, r1 = 0.0f;
          read_sample_lr(b->ring, idx0 + 1, total_frames, b->wfx, align, l1, r1);
          l0 += (l1 - l0) * frac;
          r0 += (r1 - r0) * frac;
        }
        s_mix[i * 2 + 0] += l0 * gl;
        s_mix[i * 2 + 1] += r0 * gr;
        pos_f += step;
      }
      any_audio = true;

      if (!stopped_now && pos_f >= static_cast<double>(total_frames)) {
        if (b->looping) {
          pos_f = std::fmod(pos_f, static_cast<double>(total_frames));
          wrapped = true;
        } else {
          b->playing = false;
          b->playing_fast.store(false, std::memory_order_release);
          pos_f = 0.0;
          stopped_now = true;
        }
      }
      b->play_frame_f = pos_f;
      uint32_t new_byte_pos = stopped_now ? 0u : (static_cast<uint32_t>(pos_f) * align) % b->buf_bytes;
      b->play_cursor = new_byte_pos;

      for (const auto& np : b->notifies) {
        if (!np.event) continue;
        if (np.offset == 0xFFFFFFFFu /*DSBPN_OFFSETSTOP*/) {
          if (stopped_now) s_to_signal.push_back(np.event);
        } else if (stopped_now) {
          if (np.offset >= old_byte_pos) s_to_signal.push_back(np.event);
        } else if (!wrapped && new_byte_pos >= old_byte_pos) {
          if (np.offset >= old_byte_pos && np.offset < new_byte_pos) s_to_signal.push_back(np.event);
        } else {
          if (np.offset >= old_byte_pos || np.offset < new_byte_pos) s_to_signal.push_back(np.event);
        }
      }
    }
  }

  if (any_audio) {
    for (size_t i = 0; i < need_floats; ++i) {
      s_mix[i] = std::clamp(s_mix[i], -1.0f, 1.0f);
    }
  }
  SDL_PutAudioStreamData(stream, s_mix.data(), static_cast<int>(need_floats * sizeof(float)));

  // Signal DirectSound streaming notification events OUTSIDE all locks!
  for (void* ev : s_to_signal) {
    kernel::set_event(ev);
  }
}

std::mutex g_ds_dev_mtx;
SDL_AudioStream* g_ds_mixer_stream = nullptr;

void ensure_dsound_mixer_started() {
  std::lock_guard<std::mutex> lk(g_ds_dev_mtx);
  if (g_ds_mixer_stream != nullptr) return;
  if (!SDL_WasInit(SDL_INIT_AUDIO)) {
    SDL_InitSubSystem(SDL_INIT_AUDIO);
  }
  SDL_AudioSpec spec{};
  spec.format   = SDL_AUDIO_F32LE;
  spec.channels = 2;
  spec.freq     = kMixerRate;
  g_ds_mixer_stream = SDL_OpenAudioDeviceStream(
      SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, dsound_mixer_callback, nullptr);
  if (g_ds_mixer_stream) {
    SDL_ResumeAudioStreamDevice(g_ds_mixer_stream);
  }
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
    {
      std::lock_guard<std::mutex> mlk(g_mixer_mtx);
      g_mixer_bufs.erase(std::remove(g_mixer_bufs.begin(), g_mixer_bufs.end(), b), g_mixer_bufs.end());
    }
    {
      std::lock_guard<std::mutex> lock(b->mtx);
      b->playing = false;
      b->playing_fast.store(false, std::memory_order_release);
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
  if (b->is_primary) {
    ensure_dsound_mixer_started();
    return 0;
  }
  ensure_dsound_mixer_started();
  bool need_reg = false;
  {
    std::lock_guard<std::mutex> lock(b->mtx);
    b->looping = (a[3] & 1u) != 0;
    b->playing = true;
    update_buf_gains_locked(b);
    b->playing_fast.store(true, std::memory_order_release);
    if (!b->registered) {
      b->registered = true;
      need_reg = true;
    }
  }
  if (need_reg) {
    std::lock_guard<std::mutex> mlk(g_mixer_mtx);
    g_mixer_bufs.push_back(b);
  }
  return 0;
}

uint32_t dsb_Stop(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  std::vector<void*> stop_evs;
  {
    std::lock_guard<std::mutex> lock(b->mtx);
    b->playing = false;
    b->playing_fast.store(false, std::memory_order_release);
    for (const auto& np : b->notifies) {
      if (np.offset == 0xFFFFFFFFu && np.event) stop_evs.push_back(np.event);
    }
  }
  for (void* ev : stop_evs) kernel::set_event(ev);
  return 0;
}

uint32_t dsb_SetCurrentPosition(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(b->mtx);
  uint32_t align = std::max<uint16_t>(1, b->wfx.nBlockAlign);
  b->play_cursor = b->buf_bytes ? (a[1] % b->buf_bytes) : 0;
  b->play_frame_f = static_cast<double>(b->play_cursor / align);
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
  update_buf_gains_locked(b);
  return 0;
}
uint32_t dsb_SetPan(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(b->mtx);
  b->pan = std::clamp<int32_t>(static_cast<int32_t>(a[1]), -10000, 10000);
  update_buf_gains_locked(b);
  return 0;
}
uint32_t dsb_SetFrequency(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<DSoundBufObj*>(p32(a[0]));
  if (a[1] > 0) {
    std::lock_guard<std::mutex> lock(b->mtx);
    b->freq = a[1];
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
