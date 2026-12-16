#include "audio/xaudio2_sdl.hpp"
#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "cpu/exec_backend.hpp"

#include "common/log.hpp"
#include "runtime/win32_types.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>

namespace urn::audio {

using namespace urn::win32;

namespace {

#pragma pack(push, 1)
struct XA2_WAVEFORMATEX {
  uint16_t wFormatTag;
  uint16_t nChannels;
  uint32_t nSamplesPerSec;
  uint32_t nAvgBytesPerSec;
  uint16_t nBlockAlign;
  uint16_t wBitsPerSample;
  uint16_t cbSize;
};

struct XA2_VOICE_DETAILS {
  uint32_t CreationFlags;
  uint32_t ActiveFlags;
  uint32_t InputChannels;
  uint32_t InputSampleRate;
};

struct XA2_BUFFER {
  uint32_t Flags;
  uint32_t AudioBytes;
  const uint8_t* pAudioData;
  uint32_t PlayBegin;
  uint32_t PlayLength;
  uint32_t LoopBegin;
  uint32_t LoopLength;
  uint32_t LoopCount;
  void* pContext;
};

struct XA2_VOICE_STATE {
  void* pCurrentBufferContext;
  uint32_t BuffersQueued;
  uint64_t SamplesPlayed;
};
#pragma pack(pop)

struct XA2VoiceCallback {
  void** vtable;
};

struct QueuedBuf {
  void* context = nullptr;
  uint64_t end_bytes = 0;
  uint32_t flags = 0;
};

struct XA2Voice {
  void** vtable = nullptr;
  bool is_master = false;
  uint32_t channels = 2;
  uint32_t sample_rate = 48000;
  uint32_t bits_per_sample = 16;
  uint16_t format_tag = 1; // WAVE_FORMAT_PCM
  float volume = 1.0f;
  float freq_ratio = 1.0f;
  bool running = false;

  SDL_AudioStream* stream = nullptr;
  XA2VoiceCallback* callback = nullptr;

  std::mutex mtx;
  uint64_t bytes_submitted = 0;
  uint64_t bytes_played = 0;
  std::deque<QueuedBuf> queue;
};

struct XA2Engine {
  void** vtable = nullptr;
  std::atomic<uint32_t> refs{1};
};

static void ensure_sdl_audio() {
  static bool s_inited = false;
  if (!s_inited) {
    s_inited = true;
    if (!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO)) {
      SDL_InitSubSystem(SDL_INIT_AUDIO);
    }
  }
}

static SDL_AudioFormat pick_sdl_format(uint16_t tag, uint16_t bits) {
  if (tag == 3 && bits == 32) return SDL_AUDIO_F32LE; // WAVE_FORMAT_IEEE_FLOAT
  if (bits == 8) return SDL_AUDIO_U8;
  if (bits == 32) return SDL_AUDIO_S32LE;
  return SDL_AUDIO_S16LE;
}

static void pump_voice_progress(XA2Voice* v) {
  if (!v || v->is_master) return;

  std::vector<QueuedBuf> finished;
  {
    std::lock_guard<std::mutex> lk(v->mtx);
    uint64_t queued_bytes = 0;
    if (v->stream) {
      int q = SDL_GetAudioStreamQueued(v->stream);
      queued_bytes = (q > 0) ? static_cast<uint64_t>(q) : 0;
    }
    if (v->bytes_submitted >= queued_bytes) {
      uint64_t played = v->bytes_submitted - queued_bytes;
      if (played > v->bytes_played) v->bytes_played = played;
    }
    while (!v->queue.empty() && v->bytes_played >= v->queue.front().end_bytes) {
      finished.push_back(v->queue.front());
      v->queue.pop_front();
    }
  }

  if (v->callback && v->callback->vtable) {
    void* on_buf_end    = v->callback->vtable[4];
    void* on_stream_end = v->callback->vtable[2];
    for (const auto& b : finished) {
      if (on_buf_end) {
        cpu::backend().call_guest64(
            reinterpret_cast<uint64_t>(on_buf_end),
            reinterpret_cast<uint64_t>(v->callback),
            reinterpret_cast<uint64_t>(b.context));
      }
      if ((b.flags & 0x40u) && on_stream_end) {
        cpu::backend().call_guest64(
            reinterpret_cast<uint64_t>(on_stream_end),
            reinterpret_cast<uint64_t>(v->callback));
      }
    }
  }
}

// ============================================================================
// IXAudio2Voice (slots 0..18)
// ============================================================================
URN_MS_ABI void xv_GetVoiceDetails(XA2Voice* v, XA2_VOICE_DETAILS* out) {
  if (!v || !out) return;
  out->CreationFlags = 0;
  out->ActiveFlags = 0;
  out->InputChannels = v->channels;
  out->InputSampleRate = v->sample_rate;
}
URN_MS_ABI LONG xv_ReturnOk(XA2Voice*) { return 0; }
URN_MS_ABI void xv_GetEffectState(XA2Voice*, uint32_t, BOOL* pEnabled) {
  if (pEnabled) *pEnabled = 0;
}
URN_MS_ABI void xv_GetFilterParameters(XA2Voice*, void* pParams) {
  if (pParams) std::memset(pParams, 0, 12);
}
URN_MS_ABI void xv_GetOutputFilterParameters(XA2Voice*, void*, void* pParams) {
  if (pParams) std::memset(pParams, 0, 12);
}
URN_MS_ABI LONG xv_SetVolume(XA2Voice* v, float vol, uint32_t /*opSet*/) {
  if (!v) return static_cast<LONG>(0x80070057u);
  v->volume = std::clamp(vol, 0.0f, 4.0f);
  if (v->stream) SDL_SetAudioStreamGain(v->stream, v->volume);
  return 0;
}
URN_MS_ABI void xv_GetVolume(XA2Voice* v, float* pVol) {
  if (pVol) *pVol = v ? v->volume : 1.0f;
}
URN_MS_ABI LONG xv_SetChannelVolumes(XA2Voice*, uint32_t, const float*, uint32_t) { return 0; }
URN_MS_ABI void xv_GetChannelVolumes(XA2Voice*, uint32_t ch, float* pVols) {
  if (pVols) {
    for (uint32_t i = 0; i < ch; ++i) pVols[i] = 1.0f;
  }
}
URN_MS_ABI LONG xv_SetOutputMatrix(XA2Voice*, void*, uint32_t, uint32_t, const float*, uint32_t) { return 0; }
URN_MS_ABI void xv_GetOutputMatrix(XA2Voice*, void*, uint32_t srcCh, uint32_t dstCh, float* pMatrix) {
  if (pMatrix) std::memset(pMatrix, 0, static_cast<size_t>(srcCh) * dstCh * sizeof(float));
}
URN_MS_ABI void xv_DestroyVoice(XA2Voice* v) {
  if (!v) return;
  if (v->stream) {
    SDL_DestroyAudioStream(v->stream);
    v->stream = nullptr;
  }
  delete v;
}

// ============================================================================
// IXAudio2MasteringVoice (slot 19)
// ============================================================================
URN_MS_ABI LONG xmv_GetChannelMask(XA2Voice*, DWORD* pMask) {
  if (pMask) *pMask = 0x3; // SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT
  return 0;
}

// ============================================================================
// IXAudio2SourceVoice (slots 19..28)
// ============================================================================
URN_MS_ABI LONG xsv_Start(XA2Voice* v, uint32_t /*flags*/, uint32_t /*opSet*/) {
  if (!v) return static_cast<LONG>(0x80070057u);
  v->running = true;
  if (v->stream) SDL_ResumeAudioStreamDevice(v->stream);
  return 0;
}
URN_MS_ABI LONG xsv_Stop(XA2Voice* v, uint32_t /*flags*/, uint32_t /*opSet*/) {
  if (!v) return static_cast<LONG>(0x80070057u);
  v->running = false;
  if (v->stream) SDL_PauseAudioStreamDevice(v->stream);
  return 0;
}
URN_MS_ABI LONG xsv_SubmitSourceBuffer(XA2Voice* v, const XA2_BUFFER* buf, const void* /*wma*/) {
  if (!v || !buf) return static_cast<LONG>(0x80070057u);
  pump_voice_progress(v);

  uint32_t bytes_per_sample = std::max<uint32_t>(1, (v->bits_per_sample / 8) * std::max<uint32_t>(1, v->channels));
  const uint8_t* ptr = buf->pAudioData;
  uint32_t len = buf->AudioBytes;
  if (buf->PlayBegin > 0) {
    uint32_t off = buf->PlayBegin * bytes_per_sample;
    if (off < len) {
      ptr += off;
      len -= off;
    } else {
      len = 0;
    }
  }
  if (buf->PlayLength > 0) {
    uint32_t want = buf->PlayLength * bytes_per_sample;
    if (want < len) len = want;
  }

  {
    std::lock_guard<std::mutex> lk(v->mtx);
    if (v->stream && ptr && len > 0) {
      SDL_PutAudioStreamData(v->stream, ptr, static_cast<int>(len));
    }
    v->bytes_submitted += len;
    v->queue.push_back(QueuedBuf{buf->pContext, v->bytes_submitted, buf->Flags});
  }
  return 0;
}
URN_MS_ABI LONG xsv_FlushSourceBuffers(XA2Voice* v) {
  if (!v) return static_cast<LONG>(0x80070057u);
  std::lock_guard<std::mutex> lk(v->mtx);
  if (v->stream) SDL_ClearAudioStream(v->stream);
  v->bytes_played = v->bytes_submitted;
  v->queue.clear();
  return 0;
}
URN_MS_ABI LONG xsv_Discontinuity(XA2Voice*) { return 0; }
URN_MS_ABI LONG xsv_ExitLoop(XA2Voice*, uint32_t) { return 0; }
URN_MS_ABI void xsv_GetState(XA2Voice* v, XA2_VOICE_STATE* out, uint32_t /*flags*/) {
  if (!v || !out) return;
  pump_voice_progress(v);
  std::lock_guard<std::mutex> lk(v->mtx);
  uint32_t frame_bytes = std::max<uint32_t>(1, (v->bits_per_sample / 8) * std::max<uint32_t>(1, v->channels));
  out->pCurrentBufferContext = v->queue.empty() ? nullptr : v->queue.front().context;
  out->BuffersQueued = static_cast<uint32_t>(v->queue.size());
  out->SamplesPlayed = v->bytes_played / frame_bytes;
}
URN_MS_ABI LONG xsv_SetFrequencyRatio(XA2Voice* v, float ratio, uint32_t) {
  if (!v) return static_cast<LONG>(0x80070057u);
  v->freq_ratio = std::clamp(ratio, 0.05f, 4.0f);
  if (v->stream) SDL_SetAudioStreamFrequencyRatio(v->stream, v->freq_ratio);
  return 0;
}
URN_MS_ABI void xsv_GetFrequencyRatio(XA2Voice* v, float* pRatio) {
  if (pRatio) *pRatio = v ? v->freq_ratio : 1.0f;
}
URN_MS_ABI LONG xsv_SetSourceSampleRate(XA2Voice* v, uint32_t sr) {
  if (v && sr > 0) v->sample_rate = sr;
  return 0;
}

void* g_vt_master_voice[24];
void* g_vt_source_voice[32];
void* g_vt_xaudio2[20];
bool g_xa2_vt_inited = false;

void init_voice_base_vtable(void** vt) {
  static void* s_ok = ::urn::cpu::wrap_com64_slot(&xv_ReturnOk);
  vt[0]  = ::urn::cpu::wrap_com64_slot(&xv_GetVoiceDetails);
  vt[1]  = s_ok; // SetOutputVoices
  vt[2]  = s_ok; // SetEffectChain
  vt[3]  = s_ok; // EnableEffect
  vt[4]  = s_ok; // DisableEffect
  vt[5]  = ::urn::cpu::wrap_com64_slot(&xv_GetEffectState);
  vt[6]  = s_ok; // SetEffectParameters
  vt[7]  = s_ok; // GetEffectParameters
  vt[8]  = s_ok; // SetFilterParameters
  vt[9]  = ::urn::cpu::wrap_com64_slot(&xv_GetFilterParameters);
  vt[10] = s_ok; // SetOutputFilterParameters
  vt[11] = ::urn::cpu::wrap_com64_slot(&xv_GetOutputFilterParameters);
  vt[12] = ::urn::cpu::wrap_com64_slot(&xv_SetVolume);
  vt[13] = ::urn::cpu::wrap_com64_slot(&xv_GetVolume);
  vt[14] = ::urn::cpu::wrap_com64_slot(&xv_SetChannelVolumes);
  vt[15] = ::urn::cpu::wrap_com64_slot(&xv_GetChannelVolumes);
  vt[16] = ::urn::cpu::wrap_com64_slot(&xv_SetOutputMatrix);
  vt[17] = ::urn::cpu::wrap_com64_slot(&xv_GetOutputMatrix);
  vt[18] = ::urn::cpu::wrap_com64_slot(&xv_DestroyVoice);
}

// ============================================================================
// IXAudio2 (slots 0..14)
// ============================================================================
URN_MS_ABI LONG xa2_QueryInterface(XA2Engine* self, const void*, void** ppv) {
  if (ppv) *ppv = self;
  if (self) self->refs.fetch_add(1);
  return 0;
}
URN_MS_ABI uint32_t xa2_AddRef(XA2Engine* self) {
  return self ? self->refs.fetch_add(1) + 1 : 1;
}
URN_MS_ABI uint32_t xa2_Release(XA2Engine* self) {
  if (!self) return 0;
  uint32_t r = self->refs.fetch_sub(1) - 1;
  if (r == 0) delete self;
  return r;
}
URN_MS_ABI LONG xa2_ReturnOk(XA2Engine*) { return 0; }
URN_MS_ABI void xa2_ReturnVoid(XA2Engine*) {}

URN_MS_ABI LONG xa2_CreateSourceVoice(XA2Engine*, XA2Voice** ppVoice,
                                      const XA2_WAVEFORMATEX* fmt, uint32_t /*flags*/,
                                      float /*maxFreqRatio*/, XA2VoiceCallback* cb,
                                      const void* /*sendList*/, const void* /*effectChain*/) {
  if (!ppVoice) return static_cast<LONG>(0x80070057u);
  ensure_sdl_audio();
  auto* v = new XA2Voice();
  v->vtable = g_vt_source_voice;
  v->is_master = false;
  v->callback = cb;
  if (fmt) {
    v->format_tag = fmt->wFormatTag;
    v->channels = std::max<uint32_t>(1, fmt->nChannels);
    v->sample_rate = std::max<uint32_t>(8000, fmt->nSamplesPerSec);
    v->bits_per_sample = std::max<uint32_t>(8, fmt->wBitsPerSample);
  }
  SDL_AudioSpec spec{};
  spec.format = pick_sdl_format(v->format_tag, static_cast<uint16_t>(v->bits_per_sample));
  spec.channels = static_cast<int>(v->channels);
  spec.freq = static_cast<int>(v->sample_rate);
  v->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
  *ppVoice = v;
  URN_TRACE("xaudio2", "CreateSourceVoice(%u Hz, %u ch, %u-bit, tag=%u) -> %p",
            v->sample_rate, v->channels, v->bits_per_sample, v->format_tag, static_cast<void*>(v));
  return 0;
}

URN_MS_ABI LONG xa2_CreateSubmixVoice(XA2Engine*, XA2Voice** ppVoice,
                                      uint32_t ch, uint32_t sr, uint32_t, uint32_t,
                                      const void*, const void*) {
  if (!ppVoice) return static_cast<LONG>(0x80070057u);
  auto* v = new XA2Voice();
  v->vtable = g_vt_master_voice;
  v->is_master = true;
  v->channels = ch ? ch : 2;
  v->sample_rate = sr ? sr : 48000;
  *ppVoice = v;
  return 0;
}

URN_MS_ABI LONG xa2_CreateMasteringVoice(XA2Engine*, XA2Voice** ppVoice,
                                         uint32_t ch, uint32_t sr, uint32_t,
                                         LPCWSTR, const void*, uint32_t) {
  if (!ppVoice) return static_cast<LONG>(0x80070057u);
  ensure_sdl_audio();
  auto* v = new XA2Voice();
  v->vtable = g_vt_master_voice;
  v->is_master = true;
  v->channels = ch ? ch : 2;
  v->sample_rate = sr ? sr : 48000;
  *ppVoice = v;
  URN_INFO("xaudio2", "CreateMasteringVoice(%u Hz, %u ch) -> %p",
           v->sample_rate, v->channels, static_cast<void*>(v));
  return 0;
}

URN_MS_ABI void xa2_GetPerformanceData(XA2Engine*, void* pPerf) {
  if (pPerf) std::memset(pPerf, 0, 64);
}
URN_MS_ABI void xa2_GetProcessingQuantum(XA2Engine*, uint32_t* num, uint32_t* den) {
  if (num) *num = 1;
  if (den) *den = 100;
}
URN_MS_ABI void xa2_GetProcessor(XA2Engine*, uint32_t* proc) {
  if (proc) *proc = 1;
}

void init_xaudio2_vtables() {
  if (g_xa2_vt_inited) return;
  g_xa2_vt_inited = true;

  init_voice_base_vtable(g_vt_master_voice);
  g_vt_master_voice[19] = ::urn::cpu::wrap_com64_slot(&xmv_GetChannelMask);

  init_voice_base_vtable(g_vt_source_voice);
  g_vt_source_voice[19] = ::urn::cpu::wrap_com64_slot(&xsv_Start);
  g_vt_source_voice[20] = ::urn::cpu::wrap_com64_slot(&xsv_Stop);
  g_vt_source_voice[21] = ::urn::cpu::wrap_com64_slot(&xsv_SubmitSourceBuffer);
  g_vt_source_voice[22] = ::urn::cpu::wrap_com64_slot(&xsv_FlushSourceBuffers);
  g_vt_source_voice[23] = ::urn::cpu::wrap_com64_slot(&xsv_Discontinuity);
  g_vt_source_voice[24] = ::urn::cpu::wrap_com64_slot(&xsv_ExitLoop);
  g_vt_source_voice[25] = ::urn::cpu::wrap_com64_slot(&xsv_GetState);
  g_vt_source_voice[26] = ::urn::cpu::wrap_com64_slot(&xsv_SetFrequencyRatio);
  g_vt_source_voice[27] = ::urn::cpu::wrap_com64_slot(&xsv_GetFrequencyRatio);
  g_vt_source_voice[28] = ::urn::cpu::wrap_com64_slot(&xsv_SetSourceSampleRate);

  void* xa2_ok   = ::urn::cpu::wrap_com64_slot(&xa2_ReturnOk);
  void* xa2_void = ::urn::cpu::wrap_com64_slot(&xa2_ReturnVoid);
  g_vt_xaudio2[0]  = ::urn::cpu::wrap_com64_slot(&xa2_QueryInterface);
  g_vt_xaudio2[1]  = ::urn::cpu::wrap_com64_slot(&xa2_AddRef);
  g_vt_xaudio2[2]  = ::urn::cpu::wrap_com64_slot(&xa2_Release);
  g_vt_xaudio2[3]  = xa2_ok;   // RegisterForCallbacks
  g_vt_xaudio2[4]  = xa2_void; // UnregisterForCallbacks
  g_vt_xaudio2[5]  = ::urn::cpu::wrap_com64_slot(&xa2_CreateSourceVoice);
  g_vt_xaudio2[6]  = ::urn::cpu::wrap_com64_slot(&xa2_CreateSubmixVoice);
  g_vt_xaudio2[7]  = ::urn::cpu::wrap_com64_slot(&xa2_CreateMasteringVoice);
  g_vt_xaudio2[8]  = xa2_ok;   // StartEngine
  g_vt_xaudio2[9]  = xa2_void; // StopEngine
  g_vt_xaudio2[10] = xa2_ok;   // CommitChanges
  g_vt_xaudio2[11] = ::urn::cpu::wrap_com64_slot(&xa2_GetPerformanceData);
  g_vt_xaudio2[12] = xa2_void; // SetDebugConfiguration
  g_vt_xaudio2[13] = ::urn::cpu::wrap_com64_slot(&xa2_GetProcessingQuantum);
  g_vt_xaudio2[14] = ::urn::cpu::wrap_com64_slot(&xa2_GetProcessor);
}

URN_MS_ABI LONG xaudio2_Create(XA2Engine** ppXAudio2, uint32_t flags, uint32_t /*processor*/) {
  if (!ppXAudio2) return static_cast<LONG>(0x80070057u);
  init_xaudio2_vtables();
  ensure_sdl_audio();
  auto* eng = new XA2Engine{g_vt_xaudio2};
  *ppXAudio2 = eng;
  URN_INFO("xaudio2", "XAudio2Create(flags=0x%x) -> %p (SDL3 audio)", flags, static_cast<void*>(eng));
  return 0;
}

struct XA2DummyFx {
  void** vtbl;
  std::atomic<uint32_t> refs{1};
};
void* g_vt_xa2_fx[12]{};

URN_MS_ABI LONG xa2_fx_qi(XA2DummyFx* self, const void*, void** ppv) {
  if (!ppv) return static_cast<LONG>(0x80004003u);
  self->refs.fetch_add(1, std::memory_order_relaxed);
  *ppv = self;
  return 0;
}
URN_MS_ABI uint32_t xa2_fx_addref(XA2DummyFx* self) {
  return self->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}
URN_MS_ABI uint32_t xa2_fx_release(XA2DummyFx* self) {
  uint32_t r = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (r == 0) delete self;
  return r;
}
URN_MS_ABI LONG xa2_fx_ok(void*) { return 0; }

URN_MS_ABI LONG xaudio2_CreateFxObj(void** ppApo) {
  if (!ppApo) return static_cast<LONG>(0x80070057u);
  if (!g_vt_xa2_fx[0]) {
    g_vt_xa2_fx[0] = ::urn::cpu::wrap_com64_slot(&xa2_fx_qi);
    g_vt_xa2_fx[1] = ::urn::cpu::wrap_com64_slot(&xa2_fx_addref);
    g_vt_xa2_fx[2] = ::urn::cpu::wrap_com64_slot(&xa2_fx_release);
    for (int i = 3; i < 12; ++i) g_vt_xa2_fx[i] = ::urn::cpu::wrap_com64_slot(&xa2_fx_ok);
  }
  *ppApo = new XA2DummyFx{g_vt_xa2_fx};
  return 0;
}

URN_MS_ABI LONG xaudio2_CreateFX(const void*, void** ppApo, const void*, uint32_t) {
  return xaudio2_CreateFxObj(ppApo);
}

URN_MS_ABI LONG x3daudio_Initialize64(uint32_t mask, float, void* instance) {
  if (instance) {
    std::memset(instance, 0, 20);
    uint32_t m = mask ? mask : 3u;
    std::memcpy(instance, &m, 4);
  }
  return 0;
}

URN_MS_ABI void x3daudio_Calculate64(const void*, const void*, const void*, uint32_t, void* dsp_raw) {
  if (!dsp_raw) return;
  // X3DAUDIO_DSP_SETTINGS64: [0]=pMatrix(8B), [8]=pDelay(8B), [16]=SrcCh(4B), [20]=DstCh(4B), ..., [40]=Doppler(4B)
  auto* b = static_cast<uint8_t*>(dsp_raw);
  float* mat = nullptr;
  uint32_t src_ch = 0, dst_ch = 0;
  std::memcpy(&mat, b + 0, 8);
  std::memcpy(&src_ch, b + 16, 4);
  std::memcpy(&dst_ch, b + 20, 4);
  if (mat && src_ch >= 1 && src_ch <= 8 && dst_ch >= 1 && dst_ch <= 8) {
    for (uint32_t i = 0; i < src_ch * dst_ch; ++i) mat[i] = 1.0f / static_cast<float>(src_ch);
  }
  float one = 1.0f;
  std::memcpy(b + 40, &one, 4);
}

} // namespace

void register_xaudio2_apis(Runtime& rt) {
  for (const char* dll : {"xaudio2_9.dll", "xaudio2_9redist.dll", "xaudio2_8.dll"}) {
    rt.register_api(dll, "XAudio2Create",                &xaudio2_Create);
    rt.register_api(dll, "ord_1",                        &xaudio2_Create);
    rt.register_api(dll, "CreateAudioReverb",            &xaudio2_CreateFxObj);
    rt.register_api(dll, "ord_2",                        &xaudio2_CreateFxObj);
    rt.register_api(dll, "CreateAudioVolumeMeter",       &xaudio2_CreateFxObj);
    rt.register_api(dll, "ord_3",                        &xaudio2_CreateFxObj);
    rt.register_api(dll, "CreateFX",                     &xaudio2_CreateFX);
    rt.register_api(dll, "ord_4",                        &xaudio2_CreateFX);
    rt.register_api(dll, "X3DAudioCalculate",            &x3daudio_Calculate64);
    rt.register_api(dll, "ord_5",                        &x3daudio_Calculate64);
    rt.register_api(dll, "X3DAudioInitialize",           &x3daudio_Initialize64);
    rt.register_api(dll, "ord_6",                        &x3daudio_Initialize64);
    rt.register_api(dll, "XAudio2CreateWithVersionInfo", &xaudio2_Create);
    rt.register_api(dll, "ord_7",                        &xaudio2_Create);
  }
}

void register_wow32_x3daudio() {
  using namespace win32;
  // X3DAudioInitialize(UINT32 SpeakerChannelMask, FLOAT32 SpeedOfSound, X3DAUDIO_HANDLE Instance) (__cdecl in x3daudio1_7!)
  for (const char* dll : {"x3daudio1_7.dll", "x3daudio1_6.dll"}) {
    reg32_custom(dll, "X3DAudioInitialize", 0, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      if (a[2]) {
        std::memset(p32(a[2]), 0, 20);
        *static_cast<uint32_t*>(p32(a[2])) = a[0] ? a[0] : 3u; // SPEAKER_STEREO
      }
      return 0;
    });
    // X3DAudioCalculate(Instance, pListener, pEmitter, Flags, pDSPSettings) (__cdecl!)
    reg32_custom(dll, "X3DAudioCalculate", 0, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      if (a[4]) {
        // X3DAUDIO_DSP_SETTINGS: [0]=pMatrixCoefficients, [1]=pDelayTimes, [2]=SrcChannelCount, [3]=DstChannelCount
        auto* dsp = static_cast<uint32_t*>(p32(a[4]));
        uint32_t src_ch = std::max<uint32_t>(1u, dsp[2]);
        uint32_t dst_ch = std::max<uint32_t>(1u, dsp[3]);
        if (dsp[0] && src_ch <= 8 && dst_ch <= 8) {
          auto* mat = static_cast<float*>(p32(dsp[0]));
          for (uint32_t i = 0; i < src_ch * dst_ch; ++i) mat[i] = 1.0f / static_cast<float>(src_ch);
        }
        float one = 1.0f;
        std::memcpy(&dsp[8], &one, 4); // DopplerFactor = 1.0f
      }
      return 0;
    });
  }
  for (const char* dll : {"xapofx1_5.dll", "xapofx1_4.dll"}) {
    reg32_custom(dll, "CreateFX", 0, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
      return 0x80004002u; // E_NOINTERFACE
    });
  }
}

namespace {
using namespace win32;

struct XA27BufItem { uint32_t ctx32; uint64_t end_byte; uint32_t flags; };

struct XA27Voice32 {
  uint32_t vtbl32 = 0;
  bool is_master = false;
  uint32_t ch = 2, sr = 48000, bps = 16, tag = 1;
  float vol = 1.0f, freq = 1.0f;
  uint32_t cb32 = 0;
  SDL_AudioStream* stream = nullptr;
  std::mutex mtx;
  uint64_t submitted = 0, played = 0;
  std::deque<XA27BufItem> queue;
};

struct XA27Engine32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
};

#pragma pack(push, 1)
struct XA27_BUFFER32 {
  uint32_t Flags, AudioBytes, pAudioData, PlayBegin, PlayLength, LoopBegin, LoopLength, LoopCount, pContext;
};
struct XA27_STATE32 {
  uint32_t pCurrentBufferContext;
  uint32_t BuffersQueued;
  uint64_t SamplesPlayed;
};
#pragma pack(pop)
static_assert(sizeof(XA27_BUFFER32) == 36);
static_assert(sizeof(XA27_STATE32) == 16);

void pump_xa27_voice(XA27Voice32* v) {
  std::vector<std::pair<uint32_t, uint32_t>> done;
  uint32_t cb = 0;
  {
    std::lock_guard<std::mutex> lk(v->mtx);
    cb = v->cb32;
    int avail = v->stream ? std::max(0, SDL_GetAudioStreamAvailable(v->stream)) : 0;
    uint64_t cur = (v->submitted > static_cast<uint64_t>(avail)) ? (v->submitted - static_cast<uint64_t>(avail)) : 0;
    if (cur > v->played) v->played = cur;
    while (!v->queue.empty() && v->played >= v->queue.front().end_byte) {
      done.emplace_back(v->queue.front().ctx32, v->queue.front().flags);
      v->queue.pop_front();
    }
  }
  if (cb) {
    const auto* vt = static_cast<const uint32_t*>(p32(*static_cast<const uint32_t*>(p32(cb))));
    for (auto [ctx32, fl] : done) {
      if (vt[4]) { uint32_t args[2] = {cb, ctx32}; cpu::call_guest32(vt[4], args, 2); }
      if ((fl & 0x40u) && vt[2]) { uint32_t args[1] = {cb}; cpu::call_guest32(vt[2], args, 1); }
    }
  }
}

uint32_t xa27_v_Ok(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t xa27_v_Details(const uint32_t* a, cpu::Guest32Regs*) {
  auto* v = static_cast<XA27Voice32*>(p32(a[0]));
  if (a[1]) { auto* d = static_cast<uint32_t*>(p32(a[1])); d[0] = 0; d[1] = v->ch; d[2] = v->sr; }
  return 0;
}
uint32_t xa27_v_SetVol(const uint32_t* a, cpu::Guest32Regs*) {
  auto* v = static_cast<XA27Voice32*>(p32(a[0]));
  std::memcpy(&v->vol, &a[1], 4);
  if (v->stream) SDL_SetAudioStreamGain(v->stream, std::clamp(v->vol, 0.0f, 4.0f));
  return 0;
}
uint32_t xa27_v_GetVol(const uint32_t* a, cpu::Guest32Regs*) {
  auto* v = static_cast<XA27Voice32*>(p32(a[0]));
  if (a[1]) std::memcpy(p32(a[1]), &v->vol, 4);
  return 0;
}
uint32_t xa27_v_GetChVol(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) for (uint32_t i = 0; i < std::min(a[1], 8u); ++i) static_cast<float*>(p32(a[2]))[i] = 1.0f;
  return 0;
}
uint32_t xa27_v_Destroy(const uint32_t* a, cpu::Guest32Regs*) {
  auto* v = static_cast<XA27Voice32*>(p32(a[0]));
  if (v->stream) SDL_DestroyAudioStream(v->stream);
  v->~XA27Voice32();
  low32_free(v);
  return 0;
}
uint32_t xa27_sv_Start(const uint32_t* a, cpu::Guest32Regs*) {
  auto* v = static_cast<XA27Voice32*>(p32(a[0]));
  if (v->stream) SDL_ResumeAudioStreamDevice(v->stream);
  return 0;
}
uint32_t xa27_sv_Stop(const uint32_t* a, cpu::Guest32Regs*) {
  auto* v = static_cast<XA27Voice32*>(p32(a[0]));
  if (v->stream) SDL_PauseAudioStreamDevice(v->stream);
  return 0;
}
uint32_t xa27_sv_Submit(const uint32_t* a, cpu::Guest32Regs*) {
  auto* v = static_cast<XA27Voice32*>(p32(a[0]));
  if (!a[1]) return 0x80070057u;
  pump_xa27_voice(v);
  const auto* b = static_cast<const XA27_BUFFER32*>(p32(a[1]));
  const uint8_t* ptr = static_cast<const uint8_t*>(p32(b->pAudioData));
  uint32_t len = b->AudioBytes;
  uint32_t fb = std::max(1u, (v->bps / 8u) * std::max(1u, v->ch));
  if (b->PlayBegin * fb < len) { ptr += b->PlayBegin * fb; len -= b->PlayBegin * fb; }
  if (b->PlayLength > 0 && b->PlayLength * fb < len) len = b->PlayLength * fb;
  {
    std::lock_guard<std::mutex> lk(v->mtx);
    if (v->stream && ptr && len > 0) SDL_PutAudioStreamData(v->stream, ptr, static_cast<int>(len));
    v->submitted += len;
    v->queue.push_back(XA27BufItem{b->pContext, v->submitted, b->Flags});
  }
  if (v->cb32) {
    const auto* vt = static_cast<const uint32_t*>(p32(*static_cast<const uint32_t*>(p32(v->cb32))));
    if (vt[3]) { uint32_t args[2] = {v->cb32, b->pContext}; cpu::call_guest32(vt[3], args, 2); }
  }
  return 0;
}
uint32_t xa27_sv_Flush(const uint32_t* a, cpu::Guest32Regs*) {
  auto* v = static_cast<XA27Voice32*>(p32(a[0]));
  std::lock_guard<std::mutex> lk(v->mtx);
  if (v->stream) SDL_ClearAudioStream(v->stream);
  v->played = v->submitted;
  v->queue.clear();
  return 0;
}
uint32_t xa27_sv_GetState(const uint32_t* a, cpu::Guest32Regs*) {
  auto* v = static_cast<XA27Voice32*>(p32(a[0]));
  if (!a[1]) return 0;
  pump_xa27_voice(v);
  std::lock_guard<std::mutex> lk(v->mtx);
  auto* st = static_cast<XA27_STATE32*>(p32(a[1]));
  uint32_t fb = std::max(1u, (v->bps / 8u) * std::max(1u, v->ch));
  st->pCurrentBufferContext = v->queue.empty() ? 0u : v->queue.front().ctx32;
  st->BuffersQueued = static_cast<uint32_t>(v->queue.size());
  st->SamplesPlayed = v->played / fb;
  return 0;
}
uint32_t xa27_sv_SetFreq(const uint32_t* a, cpu::Guest32Regs*) {
  auto* v = static_cast<XA27Voice32*>(p32(a[0]));
  std::memcpy(&v->freq, &a[1], 4);
  if (v->stream) SDL_SetAudioStreamFrequencyRatio(v->stream, std::clamp(v->freq, 0.05f, 4.0f));
  return 0;
}
uint32_t xa27_sv_GetFreq(const uint32_t* a, cpu::Guest32Regs*) {
  auto* v = static_cast<XA27Voice32*>(p32(a[0]));
  if (a[1]) std::memcpy(p32(a[1]), &v->freq, 4);
  return 0;
}

uint32_t build_xa27_vtbl(const char* tag, int n, const std::vector<std::pair<int, std::pair<uint32_t, Custom32Fn>>>& m) {
  auto* v = static_cast<uint32_t*>(low32_calloc(static_cast<size_t>(n), sizeof(uint32_t)));
  for (int i = 0; i < n; ++i) {
    std::string nm = std::string("__xa27_") + tag + "_s" + std::to_string(i);
    v[i] = to32(resolve_wow32_import("xaudio2_7.dll", nm, 0, false, true));
  }
  for (const auto& [slot, sp] : m) {
    std::string nm = std::string("__xa27_") + tag + "_m" + std::to_string(slot);
    reg32_custom("xaudio2_7.dll", nm, sp.first, sp.second);
    v[slot] = to32(resolve_wow32_import("xaudio2_7.dll", nm, 0, false, true));
  }
  return to32(v);
}

uint32_t vtbl_xa27_voice(bool is_src) {
  static uint32_t s_mv = 0, s_sv = 0;
  if (!s_mv) {
    std::vector<std::pair<int, std::pair<uint32_t, Custom32Fn>>> base = {
      {0,{2,xa27_v_Details}}, {1,{2,xa27_v_Ok}}, {2,{2,xa27_v_Ok}}, {3,{3,xa27_v_Ok}},
      {4,{3,xa27_v_Ok}}, {5,{3,xa27_v_Ok}}, {6,{5,xa27_v_Ok}}, {7,{4,xa27_v_Ok}},
      {8,{3,xa27_v_Ok}}, {9,{2,xa27_v_Ok}}, {10,{4,xa27_v_Ok}}, {11,{3,xa27_v_Ok}},
      {12,{3,xa27_v_SetVol}}, {13,{2,xa27_v_GetVol}}, {14,{4,xa27_v_Ok}}, {15,{3,xa27_v_GetChVol}},
      {16,{6,xa27_v_Ok}}, {17,{5,xa27_v_Ok}}, {18,{1,xa27_v_Destroy}},
    };
    s_mv = build_xa27_vtbl("mv", 20, base);
    auto sv = base;
    sv.push_back({19,{3,xa27_sv_Start}});  sv.push_back({20,{3,xa27_sv_Stop}});
    sv.push_back({21,{3,xa27_sv_Submit}}); sv.push_back({22,{1,xa27_sv_Flush}});
    sv.push_back({23,{1,xa27_v_Ok}});      sv.push_back({24,{2,xa27_v_Ok}});
    sv.push_back({25,{2,xa27_sv_GetState}});
    sv.push_back({26,{3,xa27_sv_SetFreq}}); sv.push_back({27,{2,xa27_sv_GetFreq}});
    sv.push_back({28,{2,xa27_v_Ok}});
    s_sv = build_xa27_vtbl("sv", 29, sv);
  }
  return is_src ? s_sv : s_mv;
}

uint32_t xa27_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  static_cast<XA27Engine32*>(p32(a[0]))->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t xa27_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<XA27Engine32*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t xa27_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* e = static_cast<XA27Engine32*>(p32(a[0]));
  uint32_t r = e->refs.fetch_sub(1) - 1;
  if (r == 0) { e->~XA27Engine32(); low32_free(e); }
  return r;
}
uint32_t xa27_GetDevCount(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 1u;
  return 0;
}
uint32_t xa27_GetDevDetails(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80070057u;
  auto* d = static_cast<uint8_t*>(p32(a[2]));
  std::memset(d, 0, 1068);
  const char16_t id[] = u"default", nm[] = u"Urn SDL3 Audio Output";
  std::memcpy(d + 0, id, sizeof(id));
  std::memcpy(d + 512, nm, sizeof(nm));
  uint32_t role = 0xFu;
  std::memcpy(d + 1024, &role, 4);
  struct { uint16_t tag, ch; uint32_t sr, avg; uint16_t align, bps, cb, valid; uint32_t mask; uint32_t g[4]; } wfx = {
    0xFFFEu, 2, 48000, 384000, 8, 32, 22, 32, 3u, {0x00000003u, 0x00100000u, 0xAA000080u, 0x719B3800u}
  };
  std::memcpy(d + 1028, &wfx, 40);
  return 0;
}
uint32_t xa27_CreateSrcVoice(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  ensure_sdl_audio();
  auto* v = new (low32_calloc(1, sizeof(XA27Voice32))) XA27Voice32();
  v->vtbl32 = vtbl_xa27_voice(true);
  v->cb32 = a[5];
  if (a[2]) {
    const auto* fmt = static_cast<const XA2_WAVEFORMATEX*>(p32(a[2]));
    v->tag = fmt->wFormatTag; v->ch = std::max<uint32_t>(1, fmt->nChannels);
    v->sr = std::max<uint32_t>(8000, fmt->nSamplesPerSec); v->bps = std::max<uint32_t>(8, fmt->wBitsPerSample);
  }
  SDL_AudioSpec spec{pick_sdl_format(static_cast<uint16_t>(v->tag), static_cast<uint16_t>(v->bps)), static_cast<int>(v->ch), static_cast<int>(v->sr)};
  v->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
  *static_cast<uint32_t*>(p32(a[1])) = to32(v);
  return 0;
}
uint32_t xa27_CreateSubVoice(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  auto* v = new (low32_calloc(1, sizeof(XA27Voice32))) XA27Voice32();
  v->vtbl32 = vtbl_xa27_voice(false);
  v->is_master = true; v->ch = a[2] ? a[2] : 2; v->sr = a[3] ? a[3] : 48000;
  *static_cast<uint32_t*>(p32(a[1])) = to32(v);
  return 0;
}
uint32_t xa27_CreateMstVoice(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  ensure_sdl_audio();
  auto* v = new (low32_calloc(1, sizeof(XA27Voice32))) XA27Voice32();
  v->vtbl32 = vtbl_xa27_voice(false);
  v->is_master = true; v->ch = a[2] ? a[2] : 2; v->sr = a[3] ? a[3] : 48000;
  *static_cast<uint32_t*>(p32(a[1])) = to32(v);
  URN_INFO("xaudio2", "XAudio2.7 CreateMasteringVoice(%u Hz, %u ch) -> 0x%08x", v->sr, v->ch, to32(v));
  return 0;
}
uint32_t xa27_GetPerf(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) std::memset(p32(a[1]), 0, 64);
  return 0;
}

} // namespace

uint32_t create_xaudio27_instance32(uint32_t ppv32) {
  if (!ppv32) return 0x80070057u;
  static uint32_t s_vt = build_xa27_vtbl("eng", 16, {
    {0,{3,xa27_QI}}, {1,{1,xa27_AddRef}}, {2,{1,xa27_Release}},
    {3,{2,xa27_GetDevCount}}, {4,{3,xa27_GetDevDetails}}, {5,{3,xa27_v_Ok}},
    {6,{2,xa27_v_Ok}}, {7,{2,xa27_v_Ok}},
    {8,{8,xa27_CreateSrcVoice}}, {9,{8,xa27_CreateSubVoice}}, {10,{7,xa27_CreateMstVoice}},
    {11,{1,xa27_v_Ok}}, {12,{1,xa27_v_Ok}}, {13,{2,xa27_v_Ok}}, {14,{2,xa27_GetPerf}}, {15,{3,xa27_v_Ok}},
  });
  auto* eng = new (low32_calloc(1, sizeof(XA27Engine32))) XA27Engine32();
  eng->vtbl32 = s_vt;
  *static_cast<uint32_t*>(p32(ppv32)) = to32(eng);
  URN_INFO("xaudio2", "CoCreateInstance(CLSID_XAudio2_7) -> 0x%08x (SDL3 audio)", to32(eng));
  return 0;
}

} // namespace urn::audio
