#include "audio/xaudio2_sdl.hpp"
#include "runtime/wow32_bridge.hpp"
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

} // namespace

void register_xaudio2_apis(Runtime& rt) {
  for (const char* dll : {"xaudio2_9.dll", "xaudio2_9redist.dll", "xaudio2_8.dll"}) {
    rt.register_api(dll, "XAudio2Create", &xaudio2_Create);
    rt.register_api(dll, "XAudio2CreateWithVersionInfo", &xaudio2_Create);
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

} // namespace urn::audio
