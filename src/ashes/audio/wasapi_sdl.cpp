#include "cpu/exec_backend.hpp"
#include "ashes/audio/wasapi_sdl.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/wow32_bridge.hpp"
#include "common/log.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace urn::audio {

using namespace urn::win32;

namespace {

std::mutex g_wasapi_dev_mtx;
SDL_AudioDeviceID g_wasapi_dev = 0;
SDL_AudioSpec g_wasapi_dev_spec{SDL_AUDIO_F32, 2, 48000};

SDL_AudioDeviceID ensure_wasapi_device() {
  std::lock_guard<std::mutex> lk(g_wasapi_dev_mtx);
  if (g_wasapi_dev) return g_wasapi_dev;
  if (!SDL_WasInit(SDL_INIT_AUDIO)) SDL_InitSubSystem(SDL_INIT_AUDIO);
  SDL_AudioSpec want{SDL_AUDIO_F32, 2, 48000};
  g_wasapi_dev = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &want);
  if (g_wasapi_dev) {
    SDL_AudioSpec got{};
    if (SDL_GetAudioDeviceFormat(g_wasapi_dev, &got, nullptr) && got.freq > 0 && got.channels > 0) {
      g_wasapi_dev_spec = got;
    } else {
      g_wasapi_dev_spec = want;
    }
    SDL_ResumeAudioDevice(g_wasapi_dev);
  }
  return g_wasapi_dev;
}

struct GUID {
  uint32_t Data1;
  uint16_t Data2;
  uint16_t Data3;
  uint8_t  Data4[8];
};

struct WAVEFORMATEX {
  WORD  wFormatTag;
  WORD  nChannels;
  DWORD nSamplesPerSec;
  DWORD nAvgBytesPerSec;
  WORD  nBlockAlign;
  WORD  wBitsPerSample;
  WORD  cbSize;
};

struct WAVEFORMATEXTENSIBLE {
  WAVEFORMATEX Format;
  WORD  wValidBitsPerSample;
  DWORD dwChannelMask;
  GUID  SubFormat;
};

struct PROPVARIANT {
  WORD   vt;
  WORD   r1, r2, r3;
  void*  pwszVal;
  uint64_t pad;
};

constexpr GUID kSubFormatFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

// Forward declarations of COM wrapper structs
struct WasapiRenderClient;
struct WasapiAudioClient;
struct WasapiPropStore;
struct WasapiDevice;
struct WasapiCollection;
struct WasapiEnumerator;

// --- IAudioRenderClient ---
struct WasapiRenderClient {
  const void* vtbl;
  WasapiAudioClient* parent;
  std::atomic<ULONG> refs{1};
};

// --- IAudioClient ---
struct WasapiAudioClient {
  const void* vtbl;
  std::atomic<ULONG> refs{1};
  SDL_AudioStream* stream = nullptr;
  uint32_t sample_rate = 48000;
  uint32_t channels = 2;
  uint32_t frame_bytes = 8; // 2ch * float32
  uint32_t buffer_frames = 2048;
  std::vector<uint8_t> scratch;
  uint8_t* scratch32 = nullptr;
  size_t scratch32_cap = 0;
  float master_vol = 1.0f;
  BOOL muted = 0;
  HANDLE event_handle = nullptr;
  std::atomic<bool> running{false};
  std::atomic<bool> started{false};
  std::chrono::steady_clock::time_point start_time{};
  uint64_t total_frames_written = 0;
  std::thread event_thread;
  WasapiRenderClient* render_client = nullptr;
};

struct WasapiPropStore  { const void* vtbl; std::atomic<ULONG> refs{1}; };
struct WasapiDevice     { const void* vtbl; std::atomic<ULONG> refs{1}; };
struct WasapiCollection { const void* vtbl; std::atomic<ULONG> refs{1}; };
struct WasapiEnumerator { const void* vtbl; std::atomic<ULONG> refs{1}; };

// Generic IUnknown helpers
template <typename T>
URN_MS_ABI LONG com_qi_self(T* self, const GUID*, void** ppv) {
  if (!ppv) return static_cast<LONG>(0x80004003u);
  self->refs.fetch_add(1);
  *ppv = self;
  return 0;
}
template <typename T> URN_MS_ABI ULONG com_addref(T* self)  { return self->refs.fetch_add(1) + 1; }
template <typename T> URN_MS_ABI ULONG com_release(T* self) {
  ULONG r = self->refs.fetch_sub(1) - 1;
  return r;
}

// --- IAudioRenderClient methods ---
URN_MS_ABI LONG rc_GetBuffer(WasapiRenderClient* self, DWORD num_frames, BYTE** ppData) {
  auto* ac = self->parent;
  size_t need = static_cast<size_t>(num_frames) * ac->frame_bytes;
  if (need == 0) need = std::max<size_t>(ac->frame_bytes, 64);
  if (Runtime::instance().is_32bit_process()) {
    if (ac->scratch32_cap < need) {
      size_t cap = std::max(need, static_cast<size_t>(ac->buffer_frames) * ac->frame_bytes);
      uint8_t* nb = static_cast<uint8_t*>(low32_calloc(1, cap));
      if (!nb) return static_cast<LONG>(0x8007000Eu);
      if (ac->scratch32) low32_free(ac->scratch32);
      ac->scratch32 = nb;
      ac->scratch32_cap = cap;
    }
    if (ppData) *ppData = ac->scratch32;
    return 0;
  }
  if (ac->scratch.size() < need) ac->scratch.resize(need, 0);
  if (ppData) *ppData = ac->scratch.data();
  return 0;
}

URN_MS_ABI LONG rc_ReleaseBuffer(WasapiRenderClient* self, DWORD num_frames, DWORD flags) {
  auto* ac = self->parent;
  if (num_frames == 0) return 0;
  ac->total_frames_written += num_frames;
  if (ac->started.load() && (ac->total_frames_written % 48000) < num_frames) {
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - ac->start_time).count();
    URN_TRACE("audio", "WASAPI mixed %llu frames (%.2fs audio) in %.2fs wall time",
              static_cast<unsigned long long>(ac->total_frames_written),
              static_cast<double>(ac->total_frames_written) / ac->sample_rate,
              static_cast<double>(ms) / 1000.0);
  }
  if (!ac->stream) return 0;
  uint8_t* buf = ac->scratch32 ? ac->scratch32 : ac->scratch.data();
  size_t cap = ac->scratch32 ? ac->scratch32_cap : ac->scratch.size();
  size_t bytes = std::min(static_cast<size_t>(num_frames) * ac->frame_bytes, cap);
  if (!buf || bytes == 0) return 0;
  if ((flags & 2) || ac->muted) { // AUDCLNT_BUFFERFLAGS_SILENT
    std::memset(buf, 0, bytes);
  }
  SDL_PutAudioStreamData(ac->stream, buf, static_cast<int>(bytes));
  return 0;
}

static const void* const* get_kVtblRenderClient() {
#if defined(URN_HOST_X86_64)
  static const void* const k[] = {
  reinterpret_cast<const void*>(&com_qi_self<WasapiRenderClient>),
  reinterpret_cast<const void*>(&com_addref<WasapiRenderClient>),
  reinterpret_cast<const void*>(&com_release<WasapiRenderClient>),
  reinterpret_cast<const void*>(&rc_GetBuffer),
  reinterpret_cast<const void*>(&rc_ReleaseBuffer),
};
  return k;
#else
  static void* const k[] = {
    ::urn::cpu::wrap_com64_slot(&com_qi_self<WasapiRenderClient>),
    ::urn::cpu::wrap_com64_slot(&com_addref<WasapiRenderClient>),
    ::urn::cpu::wrap_com64_slot(&com_release<WasapiRenderClient>),
    ::urn::cpu::wrap_com64_slot(&rc_GetBuffer),
    ::urn::cpu::wrap_com64_slot(&rc_ReleaseBuffer),
  };
  return k;
#endif
}

// --- IAudioClient methods ---
URN_MS_ABI LONG ac_Initialize(WasapiAudioClient* self, DWORD /*share*/, DWORD /*flags*/,
                              int64_t /*buf_dur*/, int64_t /*period*/,
                              const WAVEFORMATEX* fmt, const GUID*) {
  if (!SDL_WasInit(SDL_INIT_AUDIO)) {
    SDL_InitSubSystem(SDL_INIT_AUDIO);
  }
  SDL_AudioSpec spec{};
  spec.format = SDL_AUDIO_F32;
  spec.channels = 2;
  spec.freq = 48000;
  if (fmt) {
    spec.freq = static_cast<int>(fmt->nSamplesPerSec ? fmt->nSamplesPerSec : 48000);
    spec.channels = static_cast<int>(fmt->nChannels ? fmt->nChannels : 2);

    bool is_float = (fmt->wFormatTag == 3); // WAVE_FORMAT_IEEE_FLOAT
    if (fmt->wFormatTag == 0xFFFE && fmt->cbSize >= 22) { // WAVE_FORMAT_EXTENSIBLE
      const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
      is_float = (ext->SubFormat.Data1 == 3); // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
    }

    if (is_float) {
      spec.format = SDL_AUDIO_F32;
    } else if (fmt->wBitsPerSample == 16) {
      spec.format = SDL_AUDIO_S16;
    } else if (fmt->wBitsPerSample == 32) {
      spec.format = SDL_AUDIO_S32;
    } else if (fmt->wBitsPerSample == 8) {
      spec.format = SDL_AUDIO_U8;
    } else {
      spec.format = SDL_AUDIO_S16;
    }
    self->frame_bytes = fmt->nBlockAlign
                            ? fmt->nBlockAlign
                            : static_cast<uint32_t>(spec.channels * (fmt->wBitsPerSample / 8));
  }
  self->sample_rate = static_cast<uint32_t>(spec.freq);
  self->channels = static_cast<uint32_t>(spec.channels);
  self->buffer_frames = std::max<uint32_t>(1024, self->sample_rate / 25); // 40ms ring
  self->scratch.resize(static_cast<size_t>(self->buffer_frames) * self->frame_bytes, 0);

  if (self->stream) {
    SDL_UnbindAudioStream(self->stream);
    SDL_DestroyAudioStream(self->stream);
    self->stream = nullptr;
  }
  SDL_AudioDeviceID dev = ensure_wasapi_device();
  if (dev) {
    self->stream = SDL_CreateAudioStream(&spec, &g_wasapi_dev_spec);
  }
  if (!self->stream) {
    URN_WARN("audio", "SDL_CreateAudioStream failed: %s", SDL_GetError());
  } else {
    const char* fname = (spec.format == SDL_AUDIO_F32) ? "F32"
                      : (spec.format == SDL_AUDIO_S16) ? "S16"
                      : (spec.format == SDL_AUDIO_S32) ? "S32" : "U8";
    URN_TRACE("audio", "WASAPI -> SDL3 AudioStream created (%u Hz, %u ch, %s, %u bytes/frame)",
              self->sample_rate, self->channels, fname, self->frame_bytes);
  }
  return 0;
}

URN_MS_ABI LONG ac_GetBufferSize(WasapiAudioClient* self, DWORD* out_frames) {
  if (out_frames) *out_frames = self->buffer_frames;
  return 0;
}

URN_MS_ABI LONG ac_GetStreamLatency(WasapiAudioClient*, int64_t* out_hns) {
  if (out_hns) *out_hns = 100000; // 10ms
  return 0;
}

URN_MS_ABI LONG ac_GetCurrentPadding(WasapiAudioClient* self, DWORD* out_padding) {
  DWORD pad = 0;
  if (self->started.load()) {
    auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
                          std::chrono::steady_clock::now() - self->start_time).count();
    uint64_t consumed = (elapsed_us > 0)
                            ? (static_cast<uint64_t>(elapsed_us) * self->sample_rate / 1000000ULL)
                            : 0ULL;
    if (self->total_frames_written > consumed) {
      uint64_t pending = self->total_frames_written - consumed;
      pad = static_cast<DWORD>(std::min<uint64_t>(pending, self->buffer_frames));
    } else {
      // Catch up after an underrun/pause so FMOD doesn't burst-mix to catch up!
      self->total_frames_written = consumed;
      pad = 0;
    }
  }
  if (self->stream && self->frame_bytes > 0) {
    int queued = SDL_GetAudioStreamQueued(self->stream);
    if (queued > 0) {
      DWORD sdl_pad = static_cast<DWORD>(static_cast<uint32_t>(queued) / self->frame_bytes);
      pad = std::max(pad, std::min(sdl_pad, self->buffer_frames));
    }
  }
  if (out_padding) *out_padding = pad;
  return 0;
}

URN_MS_ABI LONG ac_IsFormatSupported(WasapiAudioClient*, DWORD, const WAVEFORMATEX*, WAVEFORMATEX** closest) {
  if (closest) *closest = nullptr;
  return 0; // S_OK
}

URN_MS_ABI LONG ac_GetMixFormat(WasapiAudioClient*, WAVEFORMATEX** ppFmt) {
  if (!ppFmt) return static_cast<LONG>(0x80004003u);
  auto* ext = static_cast<WAVEFORMATEXTENSIBLE*>(
      Runtime::instance().is_32bit_process()
          ? low32_calloc(1, sizeof(WAVEFORMATEXTENSIBLE))
          : std::calloc(1, sizeof(WAVEFORMATEXTENSIBLE)));
  if (!ext) return static_cast<LONG>(0x8007000Eu);
  ext->Format.wFormatTag = 0xFFFE; // WAVE_FORMAT_EXTENSIBLE
  ext->Format.nChannels = 2;
  ext->Format.nSamplesPerSec = 48000;
  ext->Format.wBitsPerSample = 32;
  ext->Format.nBlockAlign = 8;
  ext->Format.nAvgBytesPerSec = 48000 * 8;
  ext->Format.cbSize = 22;
  ext->wValidBitsPerSample = 32;
  ext->dwChannelMask = 3; // SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT
  ext->SubFormat = kSubFormatFloat;
  *ppFmt = &ext->Format;
  return 0;
}

URN_MS_ABI LONG ac_GetDevicePeriod(WasapiAudioClient*, int64_t* def_p, int64_t* min_p) {
  if (def_p) *def_p = 100000; // 10ms
  if (min_p) *min_p = 100000;
  return 0;
}

URN_MS_ABI LONG ac_Start(WasapiAudioClient* self) {
  self->start_time = std::chrono::steady_clock::now();
  self->total_frames_written = 0;
  self->started.store(true);
  if (self->stream) {
    if (SDL_AudioDeviceID dev = ensure_wasapi_device()) {
      SDL_BindAudioStream(dev, self->stream);
    }
  }
  if (self->event_handle && !self->running.exchange(true)) {
    using FnSetEvent = BOOL (URN_MS_ABI *)(HANDLE);
    auto set_ev = reinterpret_cast<FnSetEvent>(Runtime::instance().get_host_proc_address("kernel32.dll", "SetEvent"));
    self->event_thread = std::thread([self, set_ev]() {
      while (self->running.load()) {
        if (set_ev && self->event_handle) set_ev(self->event_handle);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    });
    self->event_thread.detach();
  }
  return 0;
}

URN_MS_ABI LONG ac_Stop(WasapiAudioClient* self) {
  self->running.store(false);
  self->started.store(false);
  if (self->event_handle) {
    using FnSetEvent = BOOL (URN_MS_ABI *)(HANDLE);
    auto set_ev = reinterpret_cast<FnSetEvent>(Runtime::instance().get_host_proc_address("kernel32.dll", "SetEvent"));
    if (set_ev) set_ev(self->event_handle);
  }
  if (self->stream) SDL_UnbindAudioStream(self->stream);
  return 0;
}

URN_MS_ABI LONG ac_Reset(WasapiAudioClient* self) {
  self->total_frames_written = 0;
  self->start_time = std::chrono::steady_clock::now();
  if (self->stream) SDL_ClearAudioStream(self->stream);
  return 0;
}

URN_MS_ABI LONG ac_SetEventHandle(WasapiAudioClient* self, HANDLE h) {
  self->event_handle = h;
  return 0;
}

struct WasapiService64 {
  const void* vtbl;
  WasapiAudioClient* parent;
  std::atomic<ULONG> refs{1};
};

// 64-bit ISimpleAudioVolume (7 slots)
URN_MS_ABI LONG sav64_SetMasterVolume(WasapiService64* s, float level, const GUID*) {
  if (s && s->parent) {
    s->parent->master_vol = std::clamp(level, 0.0f, 1.0f);
    if (s->parent->stream) SDL_SetAudioStreamGain(s->parent->stream, s->parent->muted ? 0.0f : s->parent->master_vol);
  }
  return 0;
}
URN_MS_ABI LONG sav64_GetMasterVolume(WasapiService64* s, float* out) {
  if (out) *out = (s && s->parent) ? s->parent->master_vol : 1.0f;
  return 0;
}
URN_MS_ABI LONG sav64_SetMute(WasapiService64* s, BOOL mute, const GUID*) {
  if (s && s->parent) {
    s->parent->muted = mute ? 1 : 0;
    if (s->parent->stream) SDL_SetAudioStreamGain(s->parent->stream, s->parent->muted ? 0.0f : s->parent->master_vol);
  }
  return 0;
}
URN_MS_ABI LONG sav64_GetMute(WasapiService64* s, BOOL* out) {
  if (out) *out = (s && s->parent) ? s->parent->muted : 0;
  return 0;
}
static const void* const* get_kVtblSimpleVol64() {
#if defined(URN_HOST_X86_64)
  static const void* const k[] = {
    reinterpret_cast<const void*>(&com_qi_self<WasapiService64>),
    reinterpret_cast<const void*>(&com_addref<WasapiService64>),
    reinterpret_cast<const void*>(&com_release<WasapiService64>),
    reinterpret_cast<const void*>(&sav64_SetMasterVolume),
    reinterpret_cast<const void*>(&sav64_GetMasterVolume),
    reinterpret_cast<const void*>(&sav64_SetMute),
    reinterpret_cast<const void*>(&sav64_GetMute),
  };
  return k;
#else
  static void* const k[] = {
    ::urn::cpu::wrap_com64_slot(&com_qi_self<WasapiService64>),
    ::urn::cpu::wrap_com64_slot(&com_addref<WasapiService64>),
    ::urn::cpu::wrap_com64_slot(&com_release<WasapiService64>),
    ::urn::cpu::wrap_com64_slot(&sav64_SetMasterVolume),
    ::urn::cpu::wrap_com64_slot(&sav64_GetMasterVolume),
    ::urn::cpu::wrap_com64_slot(&sav64_SetMute),
    ::urn::cpu::wrap_com64_slot(&sav64_GetMute),
  };
  return k;
#endif
}

// 64-bit IAudioStreamVolume (8 slots)
URN_MS_ABI LONG asv64_GetChannelCount(WasapiService64* s, DWORD* out) {
  if (out) *out = (s && s->parent && s->parent->channels) ? s->parent->channels : 2u;
  return 0;
}
URN_MS_ABI LONG asv64_SetChannelVolume(WasapiService64* s, DWORD idx, float level) {
  if (s && s->parent && idx == 0) {
    s->parent->master_vol = std::clamp(level, 0.0f, 1.0f);
    if (s->parent->stream) SDL_SetAudioStreamGain(s->parent->stream, s->parent->muted ? 0.0f : s->parent->master_vol);
  }
  return 0;
}
URN_MS_ABI LONG asv64_GetChannelVolume(WasapiService64* s, DWORD, float* out) {
  if (out) *out = (s && s->parent) ? s->parent->master_vol : 1.0f;
  return 0;
}
URN_MS_ABI LONG asv64_SetAllVolumes(WasapiService64* s, DWORD cnt, const float* vols) {
  if (s && s->parent && cnt > 0 && vols) {
    float avg = 0.0f;
    for (DWORD i = 0; i < cnt; ++i) avg += vols[i];
    s->parent->master_vol = std::clamp(avg / static_cast<float>(cnt), 0.0f, 1.0f);
    if (s->parent->stream) SDL_SetAudioStreamGain(s->parent->stream, s->parent->muted ? 0.0f : s->parent->master_vol);
  }
  return 0;
}
URN_MS_ABI LONG asv64_GetAllVolumes(WasapiService64* s, DWORD cnt, float* vols) {
  float v = (s && s->parent) ? s->parent->master_vol : 1.0f;
  if (vols) for (DWORD i = 0; i < cnt; ++i) vols[i] = v;
  return 0;
}
static const void* const* get_kVtblStreamVol64() {
#if defined(URN_HOST_X86_64)
  static const void* const k[] = {
    reinterpret_cast<const void*>(&com_qi_self<WasapiService64>),
    reinterpret_cast<const void*>(&com_addref<WasapiService64>),
    reinterpret_cast<const void*>(&com_release<WasapiService64>),
    reinterpret_cast<const void*>(&asv64_GetChannelCount),
    reinterpret_cast<const void*>(&asv64_SetChannelVolume),
    reinterpret_cast<const void*>(&asv64_GetChannelVolume),
    reinterpret_cast<const void*>(&asv64_SetAllVolumes),
    reinterpret_cast<const void*>(&asv64_GetAllVolumes),
  };
  return k;
#else
  static void* const k[] = {
    ::urn::cpu::wrap_com64_slot(&com_qi_self<WasapiService64>),
    ::urn::cpu::wrap_com64_slot(&com_addref<WasapiService64>),
    ::urn::cpu::wrap_com64_slot(&com_release<WasapiService64>),
    ::urn::cpu::wrap_com64_slot(&asv64_GetChannelCount),
    ::urn::cpu::wrap_com64_slot(&asv64_SetChannelVolume),
    ::urn::cpu::wrap_com64_slot(&asv64_GetChannelVolume),
    ::urn::cpu::wrap_com64_slot(&asv64_SetAllVolumes),
    ::urn::cpu::wrap_com64_slot(&asv64_GetAllVolumes),
  };
  return k;
#endif
}

// 64-bit IAudioClock (6 slots)
URN_MS_ABI LONG clk64_GetFrequency(WasapiService64* s, uint64_t* freq) {
  if (!freq) return static_cast<LONG>(0x80004003u);
  *freq = (s && s->parent) ? (static_cast<uint64_t>(s->parent->sample_rate) * s->parent->frame_bytes) : 384000ULL;
  return 0;
}
URN_MS_ABI LONG clk64_GetPosition(WasapiService64* s, uint64_t* pos_out, uint64_t* qpc_out) {
  uint64_t pos = 0;
  if (s && s->parent && s->parent->started.load()) {
    auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
                          std::chrono::steady_clock::now() - s->parent->start_time).count();
    if (elapsed_us > 0) {
      pos = (static_cast<uint64_t>(elapsed_us) * s->parent->sample_rate / 1000000ULL) * s->parent->frame_bytes;
    }
  }
  if (pos_out) *pos_out = pos;
  if (qpc_out) {
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::steady_clock::now().time_since_epoch()).count();
    *qpc_out = static_cast<uint64_t>(ns / 100);
  }
  return 0;
}
URN_MS_ABI LONG clk64_GetCharacteristics(WasapiService64*, DWORD* ch) {
  if (ch) *ch = 1u;
  return 0;
}
static const void* const* get_kVtblAudioClock64() {
#if defined(URN_HOST_X86_64)
  static const void* const k[] = {
    reinterpret_cast<const void*>(&com_qi_self<WasapiService64>),
    reinterpret_cast<const void*>(&com_addref<WasapiService64>),
    reinterpret_cast<const void*>(&com_release<WasapiService64>),
    reinterpret_cast<const void*>(&clk64_GetFrequency),
    reinterpret_cast<const void*>(&clk64_GetPosition),
    reinterpret_cast<const void*>(&clk64_GetCharacteristics),
  };
  return k;
#else
  static void* const k[] = {
    ::urn::cpu::wrap_com64_slot(&com_qi_self<WasapiService64>),
    ::urn::cpu::wrap_com64_slot(&com_addref<WasapiService64>),
    ::urn::cpu::wrap_com64_slot(&com_release<WasapiService64>),
    ::urn::cpu::wrap_com64_slot(&clk64_GetFrequency),
    ::urn::cpu::wrap_com64_slot(&clk64_GetPosition),
    ::urn::cpu::wrap_com64_slot(&clk64_GetCharacteristics),
  };
  return k;
#endif
}

URN_MS_ABI LONG ac_GetService(WasapiAudioClient* self, const GUID* riid, void** ppv) {
  if (!ppv) return static_cast<LONG>(0x80004003u);
  if (riid && riid->Data1 == 0xF294ACFCu) { // IID_IAudioRenderClient
    if (!self->render_client) {
      self->render_client = new WasapiRenderClient{get_kVtblRenderClient(), self};
    }
    self->render_client->refs.fetch_add(1);
    *ppv = self->render_client;
    return 0;
  }
  if (riid && riid->Data1 == 0x87CE5498u) { // IID_ISimpleAudioVolume
    *ppv = new WasapiService64{get_kVtblSimpleVol64(), self};
    return 0;
  }
  if (riid && riid->Data1 == 0x93014887u) { // IID_IAudioStreamVolume
    *ppv = new WasapiService64{get_kVtblStreamVol64(), self};
    return 0;
  }
  if (riid && riid->Data1 == 0xCD63314Fu) { // IID_IAudioClock
    *ppv = new WasapiService64{get_kVtblAudioClock64(), self};
    return 0;
  }
  *ppv = nullptr;
  return static_cast<LONG>(0x80004002u); // E_NOINTERFACE
}

static const void* const* get_kVtblAudioClient() {
#if defined(URN_HOST_X86_64)
  static const void* const k[] = {
  reinterpret_cast<const void*>(&com_qi_self<WasapiAudioClient>),
  reinterpret_cast<const void*>(&com_addref<WasapiAudioClient>),
  reinterpret_cast<const void*>(&com_release<WasapiAudioClient>),
  reinterpret_cast<const void*>(&ac_Initialize),
  reinterpret_cast<const void*>(&ac_GetBufferSize),
  reinterpret_cast<const void*>(&ac_GetStreamLatency),
  reinterpret_cast<const void*>(&ac_GetCurrentPadding),
  reinterpret_cast<const void*>(&ac_IsFormatSupported),
  reinterpret_cast<const void*>(&ac_GetMixFormat),
  reinterpret_cast<const void*>(&ac_GetDevicePeriod),
  reinterpret_cast<const void*>(&ac_Start),
  reinterpret_cast<const void*>(&ac_Stop),
  reinterpret_cast<const void*>(&ac_Reset),
  reinterpret_cast<const void*>(&ac_SetEventHandle),
  reinterpret_cast<const void*>(&ac_GetService),
};
  return k;
#else
  static void* const k[] = {
    ::urn::cpu::wrap_com64_slot(&com_qi_self<WasapiAudioClient>),
    ::urn::cpu::wrap_com64_slot(&com_addref<WasapiAudioClient>),
    ::urn::cpu::wrap_com64_slot(&com_release<WasapiAudioClient>),
    ::urn::cpu::wrap_com64_slot(&ac_Initialize),
    ::urn::cpu::wrap_com64_slot(&ac_GetBufferSize),
    ::urn::cpu::wrap_com64_slot(&ac_GetStreamLatency),
    ::urn::cpu::wrap_com64_slot(&ac_GetCurrentPadding),
    ::urn::cpu::wrap_com64_slot(&ac_IsFormatSupported),
    ::urn::cpu::wrap_com64_slot(&ac_GetMixFormat),
    ::urn::cpu::wrap_com64_slot(&ac_GetDevicePeriod),
    ::urn::cpu::wrap_com64_slot(&ac_Start),
    ::urn::cpu::wrap_com64_slot(&ac_Stop),
    ::urn::cpu::wrap_com64_slot(&ac_Reset),
    ::urn::cpu::wrap_com64_slot(&ac_SetEventHandle),
    ::urn::cpu::wrap_com64_slot(&ac_GetService),
  };
  return k;
#endif
}

// --- IPropertyStore ---
URN_MS_ABI LONG ps_GetCount(WasapiPropStore*, DWORD* c) { if (c) *c = 1; return 0; }
URN_MS_ABI LONG ps_GetAt(WasapiPropStore*, DWORD, void*) { return 0; }
URN_MS_ABI LONG ps_GetValue(WasapiPropStore*, const void*, PROPVARIANT* pv) {
  if (!pv) return static_cast<LONG>(0x80004003u);
  std::memset(pv, 0, sizeof(PROPVARIANT));
  const char16_t name[] = u"Urn SDL3 Audio";
  auto* s = static_cast<char16_t*>(std::malloc(sizeof(name)));
  std::memcpy(s, name, sizeof(name));
  pv->vt = 31; // VT_LPWSTR
  pv->pwszVal = s;
  return 0;
}
URN_MS_ABI LONG ps_SetValue(WasapiPropStore*, const void*, const void*) { return 0; }
URN_MS_ABI LONG ps_Commit(WasapiPropStore*) { return 0; }

static const void* const* get_kVtblPropStore() {
#if defined(URN_HOST_X86_64)
  static const void* const k[] = {
  reinterpret_cast<const void*>(&com_qi_self<WasapiPropStore>),
  reinterpret_cast<const void*>(&com_addref<WasapiPropStore>),
  reinterpret_cast<const void*>(&com_release<WasapiPropStore>),
  reinterpret_cast<const void*>(&ps_GetCount),
  reinterpret_cast<const void*>(&ps_GetAt),
  reinterpret_cast<const void*>(&ps_GetValue),
  reinterpret_cast<const void*>(&ps_SetValue),
  reinterpret_cast<const void*>(&ps_Commit),
};
  return k;
#else
  static void* const k[] = {
    ::urn::cpu::wrap_com64_slot(&com_qi_self<WasapiPropStore>),
    ::urn::cpu::wrap_com64_slot(&com_addref<WasapiPropStore>),
    ::urn::cpu::wrap_com64_slot(&com_release<WasapiPropStore>),
    ::urn::cpu::wrap_com64_slot(&ps_GetCount),
    ::urn::cpu::wrap_com64_slot(&ps_GetAt),
    ::urn::cpu::wrap_com64_slot(&ps_GetValue),
    ::urn::cpu::wrap_com64_slot(&ps_SetValue),
    ::urn::cpu::wrap_com64_slot(&ps_Commit),
  };
  return k;
#endif
}

// --- IMMDevice ---
URN_MS_ABI LONG dev_Activate(WasapiDevice*, const GUID* riid, DWORD, void*, void** ppv) {
  if (!ppv) return static_cast<LONG>(0x80004003u);
  if (riid && riid->Data1 == 0x1CB9AD4Cu) { // IID_IAudioClient
    auto* ac = new WasapiAudioClient{};
    ac->vtbl = get_kVtblAudioClient();
    *ppv = ac;
    return 0;
  }
  *ppv = nullptr;
  return static_cast<LONG>(0x80004002u);
}

URN_MS_ABI LONG dev_OpenPropertyStore(WasapiDevice*, DWORD, void** ppStore) {
  if (ppStore) *ppStore = new WasapiPropStore{get_kVtblPropStore()};
  return 0;
}

URN_MS_ABI LONG dev_GetId(WasapiDevice*, LPWSTR* ppstrId) {
  if (!ppstrId) return static_cast<LONG>(0x80004003u);
  const char16_t id[] = u"{0.0.0.00000000}.{urn-sdl3-audio}";
  auto* s = static_cast<char16_t*>(std::malloc(sizeof(id)));
  std::memcpy(s, id, sizeof(id));
  *ppstrId = s;
  return 0;
}

URN_MS_ABI LONG dev_GetState(WasapiDevice*, DWORD* st) {
  if (st) *st = 1; // DEVICE_STATE_ACTIVE
  return 0;
}

static const void* const* get_kVtblDevice() {
#if defined(URN_HOST_X86_64)
  static const void* const k[] = {
  reinterpret_cast<const void*>(&com_qi_self<WasapiDevice>),
  reinterpret_cast<const void*>(&com_addref<WasapiDevice>),
  reinterpret_cast<const void*>(&com_release<WasapiDevice>),
  reinterpret_cast<const void*>(&dev_Activate),
  reinterpret_cast<const void*>(&dev_OpenPropertyStore),
  reinterpret_cast<const void*>(&dev_GetId),
  reinterpret_cast<const void*>(&dev_GetState),
};
  return k;
#else
  static void* const k[] = {
    ::urn::cpu::wrap_com64_slot(&com_qi_self<WasapiDevice>),
    ::urn::cpu::wrap_com64_slot(&com_addref<WasapiDevice>),
    ::urn::cpu::wrap_com64_slot(&com_release<WasapiDevice>),
    ::urn::cpu::wrap_com64_slot(&dev_Activate),
    ::urn::cpu::wrap_com64_slot(&dev_OpenPropertyStore),
    ::urn::cpu::wrap_com64_slot(&dev_GetId),
    ::urn::cpu::wrap_com64_slot(&dev_GetState),
  };
  return k;
#endif
}

// --- IMMDeviceCollection ---
URN_MS_ABI LONG col_GetCount(WasapiCollection*, DWORD* c) { if (c) *c = 1; return 0; }
URN_MS_ABI LONG col_Item(WasapiCollection*, DWORD idx, void** ppDev) {
  if (!ppDev || idx != 0) return static_cast<LONG>(0x80070057u);
  *ppDev = new WasapiDevice{get_kVtblDevice()};
  return 0;
}

static const void* const* get_kVtblCollection() {
#if defined(URN_HOST_X86_64)
  static const void* const k[] = {
  reinterpret_cast<const void*>(&com_qi_self<WasapiCollection>),
  reinterpret_cast<const void*>(&com_addref<WasapiCollection>),
  reinterpret_cast<const void*>(&com_release<WasapiCollection>),
  reinterpret_cast<const void*>(&col_GetCount),
  reinterpret_cast<const void*>(&col_Item),
};
  return k;
#else
  static void* const k[] = {
    ::urn::cpu::wrap_com64_slot(&com_qi_self<WasapiCollection>),
    ::urn::cpu::wrap_com64_slot(&com_addref<WasapiCollection>),
    ::urn::cpu::wrap_com64_slot(&com_release<WasapiCollection>),
    ::urn::cpu::wrap_com64_slot(&col_GetCount),
    ::urn::cpu::wrap_com64_slot(&col_Item),
  };
  return k;
#endif
}

// --- IMMDeviceEnumerator ---
URN_MS_ABI LONG enum_EnumAudioEndpoints(WasapiEnumerator*, DWORD data_flow, DWORD, void** ppCol) {
  if (!ppCol) return static_cast<LONG>(0x80004003u);
  if (data_flow == 1) { // eCapture -> 0 mics
    *ppCol = nullptr;
    return static_cast<LONG>(0x80070490u); // E_NOTFOUND
  }
  *ppCol = new WasapiCollection{get_kVtblCollection()};
  return 0;
}

URN_MS_ABI LONG enum_GetDefaultAudioEndpoint(WasapiEnumerator*, DWORD data_flow, DWORD, void** ppDev) {
  if (!ppDev) return static_cast<LONG>(0x80004003u);
  if (data_flow == 1) {
    *ppDev = nullptr;
    return static_cast<LONG>(0x80070490u);
  }
  *ppDev = new WasapiDevice{get_kVtblDevice()};
  return 0;
}

URN_MS_ABI LONG enum_GetDevice(WasapiEnumerator*, LPCWSTR, void** ppDev) {
  if (ppDev) *ppDev = new WasapiDevice{get_kVtblDevice()};
  return 0;
}
URN_MS_ABI LONG enum_RegisterNotify(WasapiEnumerator*, void*)   { return 0; }
URN_MS_ABI LONG enum_UnregisterNotify(WasapiEnumerator*, void*) { return 0; }

static const void* const* get_kVtblEnumerator() {
#if defined(URN_HOST_X86_64)
  static const void* const k[] = {
  reinterpret_cast<const void*>(&com_qi_self<WasapiEnumerator>),
  reinterpret_cast<const void*>(&com_addref<WasapiEnumerator>),
  reinterpret_cast<const void*>(&com_release<WasapiEnumerator>),
  reinterpret_cast<const void*>(&enum_EnumAudioEndpoints),
  reinterpret_cast<const void*>(&enum_GetDefaultAudioEndpoint),
  reinterpret_cast<const void*>(&enum_GetDevice),
  reinterpret_cast<const void*>(&enum_RegisterNotify),
  reinterpret_cast<const void*>(&enum_UnregisterNotify),
};
  return k;
#else
  static void* const k[] = {
    ::urn::cpu::wrap_com64_slot(&com_qi_self<WasapiEnumerator>),
    ::urn::cpu::wrap_com64_slot(&com_addref<WasapiEnumerator>),
    ::urn::cpu::wrap_com64_slot(&com_release<WasapiEnumerator>),
    ::urn::cpu::wrap_com64_slot(&enum_EnumAudioEndpoints),
    ::urn::cpu::wrap_com64_slot(&enum_GetDefaultAudioEndpoint),
    ::urn::cpu::wrap_com64_slot(&enum_GetDevice),
    ::urn::cpu::wrap_com64_slot(&enum_RegisterNotify),
    ::urn::cpu::wrap_com64_slot(&enum_UnregisterNotify),
  };
  return k;
#endif
}

} // namespace

bool try_create_wasapi_instance(const void* clsid_guid, const void* /*riid_guid*/, void** ppv) {
  if (!clsid_guid || !ppv) return false;
  const auto* c = static_cast<const GUID*>(clsid_guid);
  // CLSID_MMDeviceEnumerator = {BCDE0395-E52F-467C-8E3D-C4579291692E}
  if (c->Data1 == 0xBCDE0395u && c->Data2 == 0xE52Fu && c->Data3 == 0x467Cu) {
    *ppv = new WasapiEnumerator{get_kVtblEnumerator()};
    return true;
  }
  return false;
}

// ===========================================================================
// 32-bit COM WASAPI Adapters (<2 GB lowmem32) sharing the SDL3 core above
// ===========================================================================
namespace {

struct WasapiObj32 {
  uint32_t vtbl32;
  uint32_t refs;
  WasapiAudioClient* ac;
};

uint32_t w32_com_qi(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = static_cast<WasapiObj32*>(p32(a[0]));
  if (!o || !a[2]) return 0x80004003u;
  o->refs++;
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t w32_com_addref(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = static_cast<WasapiObj32*>(p32(a[0]));
  return o ? ++o->refs : 0;
}
uint32_t w32_com_release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = static_cast<WasapiObj32*>(p32(a[0]));
  if (!o) return 0;
  uint32_t r = (o->refs > 0) ? --o->refs : 0;
  if (r == 0) {
    if (o->ac) {
      if (o->ac->refs.fetch_sub(1) == 1) {
        ac_Stop(o->ac);
        if (o->ac->stream) {
          SDL_DestroyAudioStream(o->ac->stream);
          o->ac->stream = nullptr;
        }
      }
    }
    low32_free(o);
  }
  return r;
}

uint32_t make_wasapi_obj32(uint32_t vtbl, WasapiAudioClient* ac) {
  auto* o = static_cast<WasapiObj32*>(low32_calloc(1, sizeof(WasapiObj32)));
  if (!o) return 0;
  o->vtbl32 = vtbl;
  o->refs = 1;
  o->ac = ac;
  if (ac) ac->refs.fetch_add(1);
  return to32(o);
}

using WasapiSlotFn32 = uint32_t (*)(const uint32_t*, cpu::Guest32Regs*);
uint32_t build_vtbl32(const char* prefix, std::initializer_list<std::pair<uint32_t, WasapiSlotFn32>> slots) {
  auto* tbl = static_cast<uint32_t*>(low32_calloc(slots.size(), sizeof(uint32_t)));
  size_t i = 0;
  for (auto [nargs, fn] : slots) {
    char nm[96];
    std::snprintf(nm, sizeof(nm), "__wasapi_%s_%zu", prefix, i);
    reg32_custom("mmdevapi.dll", nm, nargs, fn);
    tbl[i++] = to32(resolve_wow32_import("mmdevapi.dll", nm, 0, false, true));
  }
  return to32(tbl);
}

// --- ISimpleAudioVolume (7 slots) ---
uint32_t get_sav_vtbl32() {
  static uint32_t v = 0;
  if (v) return v;
  v = build_vtbl32("sav", {
    {3, w32_com_qi},
    {1, w32_com_addref},
    {1, w32_com_release},
    {3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      float vol = 1.0f; std::memcpy(&vol, &a[1], 4);
      if (o && o->ac) {
        o->ac->master_vol = std::clamp(vol, 0.0f, 1.0f);
        if (o->ac->stream) SDL_SetAudioStreamGain(o->ac->stream, o->ac->muted ? 0.0f : o->ac->master_vol);
      }
      return 0;
    }},
    {2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      float vol = (o && o->ac) ? o->ac->master_vol : 1.0f;
      if (a[1]) std::memcpy(p32(a[1]), &vol, 4);
      return 0;
    }},
    {3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      if (o && o->ac) {
        o->ac->muted = a[1] ? 1 : 0;
        if (o->ac->stream) SDL_SetAudioStreamGain(o->ac->stream, o->ac->muted ? 0.0f : o->ac->master_vol);
      }
      return 0;
    }},
    {2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (o && o->ac) ? static_cast<uint32_t>(o->ac->muted) : 0u;
      return 0;
    }},
  });
  return v;
}

// --- IAudioStreamVolume (8 slots) ---
uint32_t get_asv_vtbl32() {
  static uint32_t v = 0;
  if (v) return v;
  v = build_vtbl32("asv", {
    {3, w32_com_qi},
    {1, w32_com_addref},
    {1, w32_com_release},
    // [3] GetChannelCount(this, pdwCount)
    {2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (o && o->ac && o->ac->channels) ? o->ac->channels : 2u;
      return 0;
    }},
    // [4] SetChannelVolume(this, dwIndex, fLevel)
    {3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      float vol = 1.0f; std::memcpy(&vol, &a[2], 4);
      if (o && o->ac && a[1] == 0) {
        o->ac->master_vol = std::clamp(vol, 0.0f, 1.0f);
        if (o->ac->stream) SDL_SetAudioStreamGain(o->ac->stream, o->ac->muted ? 0.0f : o->ac->master_vol);
      }
      return 0;
    }},
    // [5] GetChannelVolume(this, dwIndex, pfLevel)
    {3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      float vol = (o && o->ac) ? o->ac->master_vol : 1.0f;
      if (a[2]) std::memcpy(p32(a[2]), &vol, 4);
      return 0;
    }},
    // [6] SetAllVolumes(this, dwCount, pfVolumes)
    {3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      if (o && o->ac && a[1] > 0 && a[2]) {
        const auto* vols = static_cast<const float*>(p32(a[2]));
        float avg = 0.0f;
        for (uint32_t i = 0; i < a[1]; ++i) avg += vols[i];
        avg /= static_cast<float>(a[1]);
        o->ac->master_vol = std::clamp(avg, 0.0f, 1.0f);
        if (o->ac->stream) SDL_SetAudioStreamGain(o->ac->stream, o->ac->muted ? 0.0f : o->ac->master_vol);
      }
      return 0;
    }},
    // [7] GetAllVolumes(this, dwCount, pfVolumes)
    {3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      float vol = (o && o->ac) ? o->ac->master_vol : 1.0f;
      if (a[2]) {
        auto* out = static_cast<float*>(p32(a[2]));
        for (uint32_t i = 0; i < a[1]; ++i) out[i] = vol;
      }
      return 0;
    }},
  });
  return v;
}

// --- IAudioClock (6 slots) ---
uint32_t get_clk_vtbl32() {
  static uint32_t v = 0;
  if (v) return v;
  v = build_vtbl32("clk", {
    {3, w32_com_qi},
    {1, w32_com_addref},
    {1, w32_com_release},
    // [3] GetFrequency(this, pu64Frequency)
    {2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      if (!a[1]) return 0x80004003u;
      uint64_t freq = (o && o->ac) ? static_cast<uint64_t>(o->ac->sample_rate) * o->ac->frame_bytes : 384000ULL;
      *static_cast<uint64_t*>(p32(a[1])) = freq;
      return 0;
    }},
    // [4] GetPosition(this, pu64Position, pu64QPCPosition)
    {3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      uint64_t pos = 0;
      if (o && o->ac && o->ac->started.load()) {
        auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
                              std::chrono::steady_clock::now() - o->ac->start_time).count();
        if (elapsed_us > 0) {
          uint64_t frames = static_cast<uint64_t>(elapsed_us) * o->ac->sample_rate / 1000000ULL;
          pos = frames * o->ac->frame_bytes;
        }
      }
      if (a[1]) *static_cast<uint64_t*>(p32(a[1])) = pos;
      if (a[2]) {
        auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch()).count();
        *static_cast<uint64_t*>(p32(a[2])) = static_cast<uint64_t>(ns / 100); // 100ns units
      }
      return 0;
    }},
    // [5] GetCharacteristics(this, pdwCharacteristics)
    {2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 1u; // AUDIOCLOCK_CHARACTERISTIC_FIXED_FREQ
      return 0;
    }},
  });
  return v;
}

// --- IAudioSessionControl (12 slots) ---
uint32_t get_asc_vtbl32() {
  static uint32_t v = 0;
  if (v) return v;
  v = build_vtbl32("asc", {
    {3, w32_com_qi},
    {1, w32_com_addref},
    {1, w32_com_release},
    {2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t { if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 1u; return 0; }},
    {2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      if (a[1]) {
        auto* s = static_cast<char16_t*>(low32_calloc(4, 2));
        if (s) std::memcpy(s, u"Urn", 8);
        *static_cast<uint32_t*>(p32(a[1])) = to32(s);
      }
      return 0;
    }},
    {3, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0; }},
    {2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = to32(low32_calloc(1, 2));
      return 0;
    }},
    {3, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0; }},
    {2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t { if (a[1]) std::memset(p32(a[1]), 0, 16); return 0; }},
    {3, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0; }},
    {2, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0; }},
    {2, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0; }},
  });
  return v;
}

// --- IAudioRenderClient (5 slots) ---
uint32_t get_rc_vtbl32() {
  static uint32_t v = 0;
  if (v) return v;
  v = build_vtbl32("rc", {
    {3, w32_com_qi},
    {1, w32_com_addref},
    {1, w32_com_release},
    {3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      if (!o || !o->ac || !a[2]) return 0x80004003u;
      WasapiRenderClient tmp{nullptr, o->ac};
      BYTE* ptr = nullptr;
      LONG hr = rc_GetBuffer(&tmp, a[1], &ptr);
      *static_cast<uint32_t*>(p32(a[2])) = to32(ptr);
      return static_cast<uint32_t>(hr);
    }},
    {3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      if (!o || !o->ac) return 0x80004003u;
      WasapiRenderClient tmp{nullptr, o->ac};
      return static_cast<uint32_t>(rc_ReleaseBuffer(&tmp, a[1], a[2]));
    }},
  });
  return v;
}

// --- IAudioClient (15 slots) ---
uint32_t get_ac_vtbl32() {
  static uint32_t v = 0;
  if (v) return v;
  v = build_vtbl32("ac", {
    {3, w32_com_qi},
    {1, w32_com_addref},
    {1, w32_com_release},
    // [3] Initialize(this, ShareMode, StreamFlags, hnsBufLo, hnsBufHi, hnsPerLo, hnsPerHi, pFmt, Guid)
    {9, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      if (!o || !o->ac) return 0x80004003u;
      int64_t buf_dur = static_cast<int64_t>((static_cast<uint64_t>(a[4]) << 32) | a[3]);
      int64_t period  = static_cast<int64_t>((static_cast<uint64_t>(a[6]) << 32) | a[5]);
      return static_cast<uint32_t>(ac_Initialize(o->ac, a[1], a[2], buf_dur, period,
          static_cast<const WAVEFORMATEX*>(p32(a[7])), static_cast<const GUID*>(p32(a[8]))));
    }},
    // [4] GetBufferSize(this, pNumFrames)
    {2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      return o && o->ac ? static_cast<uint32_t>(ac_GetBufferSize(o->ac, static_cast<DWORD*>(p32(a[1])))) : 0x80004003u;
    }},
    // [5] GetStreamLatency(this, phnsLatency)
    {2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      return o && o->ac ? static_cast<uint32_t>(ac_GetStreamLatency(o->ac, static_cast<int64_t*>(p32(a[1])))) : 0x80004003u;
    }},
    // [6] GetCurrentPadding(this, pNumPadding)
    {2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      return o && o->ac ? static_cast<uint32_t>(ac_GetCurrentPadding(o->ac, static_cast<DWORD*>(p32(a[1])))) : 0x80004003u;
    }},
    // [7] IsFormatSupported(this, ShareMode, pFormat, ppClosest)
    {4, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0;
      return 0;
    }},
    // [8] GetMixFormat(this, ppDeviceFormat)
    {2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      if (!o || !o->ac || !a[1]) return 0x80004003u;
      WAVEFORMATEX* fmt = nullptr;
      LONG hr = ac_GetMixFormat(o->ac, &fmt);
      *static_cast<uint32_t*>(p32(a[1])) = to32(fmt);
      return static_cast<uint32_t>(hr);
    }},
    // [9] GetDevicePeriod(this, phnsDefault, phnsMin)
    {3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      return o && o->ac ? static_cast<uint32_t>(ac_GetDevicePeriod(o->ac,
          static_cast<int64_t*>(p32(a[1])), static_cast<int64_t*>(p32(a[2])))) : 0x80004003u;
    }},
    // [10] Start
    {1, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      return o && o->ac ? static_cast<uint32_t>(ac_Start(o->ac)) : 0x80004003u;
    }},
    // [11] Stop
    {1, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      return o && o->ac ? static_cast<uint32_t>(ac_Stop(o->ac)) : 0x80004003u;
    }},
    // [12] Reset
    {1, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      return o && o->ac ? static_cast<uint32_t>(ac_Reset(o->ac)) : 0x80004003u;
    }},
    // [13] SetEventHandle(this, hEvent)
    {2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      return o && o->ac ? static_cast<uint32_t>(ac_SetEventHandle(o->ac, unwrap_h32(a[1]))) : 0x80004003u;
    }},
    // [14] GetService(this, riid, ppv)
    {3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      auto* o = static_cast<WasapiObj32*>(p32(a[0]));
      if (!o || !o->ac || !a[2]) return 0x80004003u;
      const auto* g = static_cast<const GUID*>(p32(a[1]));
      if (!g) return 0x80004003u;
      // IID_IAudioRenderClient = {F294ACFC-3146-4483-A7BF-ADDCA7C260E2}
      if (g->Data1 == 0xF294ACFCu) {
        *static_cast<uint32_t*>(p32(a[2])) = make_wasapi_obj32(get_rc_vtbl32(), o->ac);
        return 0;
      }
      // IID_ISimpleAudioVolume = {87CE5498-68D6-44E5-9215-6DA47EF883D8}
      if (g->Data1 == 0x87CE5498u) {
        *static_cast<uint32_t*>(p32(a[2])) = make_wasapi_obj32(get_sav_vtbl32(), o->ac);
        return 0;
      }
      // IID_IAudioStreamVolume = {93014887-242D-4068-8A15-CF5E93B90FE3}
      if (g->Data1 == 0x93014887u) {
        *static_cast<uint32_t*>(p32(a[2])) = make_wasapi_obj32(get_asv_vtbl32(), o->ac);
        return 0;
      }
      // IID_IAudioClock = {CD63314F-3FBA-4A1B-812C-EF96358728E7}
      if (g->Data1 == 0xCD63314Fu) {
        *static_cast<uint32_t*>(p32(a[2])) = make_wasapi_obj32(get_clk_vtbl32(), o->ac);
        return 0;
      }
      // IID_IAudioSessionControl = {F4B1A599-7266-4319-A8CA-E70ACB11E8CD}
      if (g->Data1 == 0xF4B1A599u) {
        *static_cast<uint32_t*>(p32(a[2])) = make_wasapi_obj32(get_asc_vtbl32(), o->ac);
        return 0;
      }
      URN_WARN("audio", "IAudioClient::GetService(32) unknown IID={%08x-%04x-%04x-...}",
               g->Data1, g->Data2, g->Data3);
      *static_cast<uint32_t*>(p32(a[2])) = 0;
      return 0x80004002u; // E_NOINTERFACE
    }},
  });
  return v;
}

// --- IPropertyStore (8 slots) ---
uint32_t get_ps_vtbl32() {
  static uint32_t v = 0;
  if (v) return v;
  v = build_vtbl32("ps", {
    {3, w32_com_qi},
    {1, w32_com_addref},
    {1, w32_com_release},
    {2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 1;
      return 0;
    }},
    {3, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0; }},
    {3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      if (a[2]) {
        auto* pv = static_cast<uint8_t*>(p32(a[2]));
        std::memset(pv, 0, 16);
        *reinterpret_cast<uint16_t*>(pv) = 31; // VT_LPWSTR
        static constexpr char16_t kName[] = u"Urn Audio (SDL3)";
        auto* s = static_cast<char16_t*>(low32_calloc(sizeof(kName) / 2, 2));
        if (s) std::memcpy(s, kName, sizeof(kName));
        *reinterpret_cast<uint32_t*>(pv + 8) = to32(s);
      }
      return 0;
    }},
    {3, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0; }},
    {1, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0; }},
  });
  return v;
}

// --- IMMDevice (7 slots) ---
uint32_t get_dev_vtbl32() {
  static uint32_t v = 0;
  if (v) return v;
  v = build_vtbl32("dev", {
    {3, w32_com_qi},
    {1, w32_com_addref},
    {1, w32_com_release},
    // [3] Activate(this, iid, clsctx, pActivationParams, ppInterface)
    {5, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      if (!a[4]) return 0x80004003u;
      auto* ac = new WasapiAudioClient{};
      ac->vtbl = get_kVtblAudioClient();
      ac->refs.store(0); // make_wasapi_obj32 increments to 1
      *static_cast<uint32_t*>(p32(a[4])) = make_wasapi_obj32(get_ac_vtbl32(), ac);
      return 0;
    }},
    // [4] OpenPropertyStore(this, stgm, ppProperties)
    {3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      if (!a[2]) return 0x80004003u;
      *static_cast<uint32_t*>(p32(a[2])) = make_wasapi_obj32(get_ps_vtbl32(), nullptr);
      return 0;
    }},
    // [5] GetId(this, ppstrId)
    {2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      if (!a[1]) return 0x80004003u;
      static constexpr char16_t kId[] = u"{0.0.0.00000000}.{urn-sdl3-default}";
      auto* s = static_cast<char16_t*>(low32_calloc(sizeof(kId) / 2, 2));
      if (s) std::memcpy(s, kId, sizeof(kId));
      *static_cast<uint32_t*>(p32(a[1])) = to32(s);
      return 0;
    }},
    // [6] GetState(this, pdwState)
    {2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 1u; // DEVICE_STATE_ACTIVE
      return 0;
    }},
  });
  return v;
}

// --- IMMDeviceCollection (5 slots) ---
uint32_t get_col_vtbl32() {
  static uint32_t v = 0;
  if (v) return v;
  v = build_vtbl32("col", {
    {3, w32_com_qi},
    {1, w32_com_addref},
    {1, w32_com_release},
    {2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 1u;
      return 0;
    }},
    {3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      if (!a[2]) return 0x80004003u;
      *static_cast<uint32_t*>(p32(a[2])) = make_wasapi_obj32(get_dev_vtbl32(), nullptr);
      return 0;
    }},
  });
  return v;
}

// --- IMMDeviceEnumerator (8 slots) ---
uint32_t get_enum_vtbl32() {
  static uint32_t v = 0;
  if (v) return v;
  v = build_vtbl32("enum", {
    {3, w32_com_qi},
    {1, w32_com_addref},
    {1, w32_com_release},
    // [3] EnumAudioEndpoints(this, dataFlow, dwStateMask, ppDevices)
    {4, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      if (!a[3]) return 0x80004003u;
      *static_cast<uint32_t*>(p32(a[3])) = make_wasapi_obj32(get_col_vtbl32(), nullptr);
      return 0;
    }},
    // [4] GetDefaultAudioEndpoint(this, dataFlow, role, ppEndpoint)
    {4, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      if (!a[3]) return 0x80004003u;
      *static_cast<uint32_t*>(p32(a[3])) = make_wasapi_obj32(get_dev_vtbl32(), nullptr);
      return 0;
    }},
    // [5] GetDevice(this, pwstrId, ppDevice)
    {3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      if (!a[2]) return 0x80004003u;
      *static_cast<uint32_t*>(p32(a[2])) = make_wasapi_obj32(get_dev_vtbl32(), nullptr);
      return 0;
    }},
    // [6] RegisterEndpointNotificationCallback
    {2, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0; }},
    // [7] UnregisterEndpointNotificationCallback
    {2, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0; }},
  });
  return v;
}

} // namespace

uint32_t create_wasapi_enumerator32(uint32_t ppv32) {
  if (!ppv32) return 0x80004003u;
  *static_cast<uint32_t*>(p32(ppv32)) = make_wasapi_obj32(get_enum_vtbl32(), nullptr);
  URN_INFO("audio", "CoCreateInstance(32) CLSID_MMDeviceEnumerator -> Urn WASAPI/SDL3");
  return 0;
}

} // namespace urn::audio
