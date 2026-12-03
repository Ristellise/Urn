#include "cpu/exec_backend.hpp"
#include "audio/wasapi_sdl.hpp"
#include "common/log.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace urn::audio {

using namespace urn::win32;

namespace {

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
  size_t bytes = static_cast<size_t>(num_frames) * ac->frame_bytes;
  if (flags & 2) { // AUDCLNT_BUFFERFLAGS_SILENT
    std::memset(ac->scratch.data(), 0, std::min(bytes, ac->scratch.size()));
  }
  SDL_PutAudioStreamData(ac->stream, ac->scratch.data(), static_cast<int>(bytes));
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
    reinterpret_cast<const void*>(&com_qi_self<WasapiRenderClient>),
    reinterpret_cast<const void*>(&com_addref<WasapiRenderClient>),
    reinterpret_cast<const void*>(&com_release<WasapiRenderClient>),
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

  self->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
  if (!self->stream) {
    URN_WARN("audio", "SDL_OpenAudioDeviceStream failed: %s", SDL_GetError());
  } else {
    const char* fname = (spec.format == SDL_AUDIO_F32) ? "F32"
                      : (spec.format == SDL_AUDIO_S16) ? "S16"
                      : (spec.format == SDL_AUDIO_S32) ? "S32" : "U8";
    URN_INFO("audio", "WASAPI -> SDL3 AudioStream opened (%u Hz, %u ch, %s, %u bytes/frame)",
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
  auto* ext = static_cast<WAVEFORMATEXTENSIBLE*>(std::calloc(1, sizeof(WAVEFORMATEXTENSIBLE)));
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
  if (self->stream) SDL_ResumeAudioStreamDevice(self->stream);
  if (self->event_handle && !self->running.exchange(true)) {
    using FnSetEvent = BOOL (URN_MS_ABI *)(HANDLE);
    auto* k32 = Runtime::instance().find_loaded_module("kernel32.dll");
    auto set_ev = reinterpret_cast<FnSetEvent>(Runtime::instance().get_proc_address(k32, "SetEvent"));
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
    auto* k32 = Runtime::instance().find_loaded_module("kernel32.dll");
    auto set_ev = reinterpret_cast<FnSetEvent>(Runtime::instance().get_proc_address(k32, "SetEvent"));
    if (set_ev) set_ev(self->event_handle);
  }
  if (self->stream) SDL_PauseAudioStreamDevice(self->stream);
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
    reinterpret_cast<const void*>(&com_qi_self<WasapiAudioClient>),
    reinterpret_cast<const void*>(&com_addref<WasapiAudioClient>),
    reinterpret_cast<const void*>(&com_release<WasapiAudioClient>),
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
    reinterpret_cast<const void*>(&com_qi_self<WasapiPropStore>),
    reinterpret_cast<const void*>(&com_addref<WasapiPropStore>),
    reinterpret_cast<const void*>(&com_release<WasapiPropStore>),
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
    reinterpret_cast<const void*>(&com_qi_self<WasapiDevice>),
    reinterpret_cast<const void*>(&com_addref<WasapiDevice>),
    reinterpret_cast<const void*>(&com_release<WasapiDevice>),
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
    reinterpret_cast<const void*>(&com_qi_self<WasapiCollection>),
    reinterpret_cast<const void*>(&com_addref<WasapiCollection>),
    reinterpret_cast<const void*>(&com_release<WasapiCollection>),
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
    reinterpret_cast<const void*>(&com_qi_self<WasapiEnumerator>),
    reinterpret_cast<const void*>(&com_addref<WasapiEnumerator>),
    reinterpret_cast<const void*>(&com_release<WasapiEnumerator>),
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

} // namespace urn::audio
