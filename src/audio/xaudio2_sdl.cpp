#include "audio/xaudio2_sdl.hpp"
#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "cpu/exec_backend.hpp"

#include "common/log.hpp"
#include "runtime/win32_types.hpp"

#include <FAudio.h>
#include <FAudioFX.h>
#include <FAPO.h>
#include <FAPOFX.h>
#include <F3DAudio.h>
#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>
#include <unordered_map>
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

struct XA2_SEND_DESCRIPTOR {
  uint32_t Flags;
  void* pOutputVoice;
};

struct XA2_VOICE_SENDS {
  uint32_t SendCount;
  XA2_SEND_DESCRIPTOR* pSends;
};

struct XA2_EFFECT_DESCRIPTOR {
  void* pEffect;
  int32_t InitialState;
  uint32_t OutputChannels;
};

struct XA2_EFFECT_CHAIN {
  uint32_t EffectCount;
  XA2_EFFECT_DESCRIPTOR* pEffectDescriptors;
};
#pragma pack(pop)

// Windows xapo.h uses natural struct alignment (16 bytes for LockForProcess buffer params),
// whereas FAudio's FAPO.h packs FAPOLockForProcessBufferParameters to 12 bytes.
struct WinXapoLockBuf {
  const FAudioWaveFormatEx* pFormat;
  uint32_t MaxFrameCount;
};
static_assert(sizeof(WinXapoLockBuf) == 16);
static_assert(sizeof(FAPOProcessBufferParameters) == 16);

struct ComObj {
  void** vtable;
};

constexpr FAudioGUID kIidIUnknown        = {0x00000000u, 0x0000u, 0x0000u, {0xc0,0x00,0x00,0x00,0x00,0x00,0x00,0x46}};
constexpr FAudioGUID kIidIXAPO           = {0xa410b984u, 0x9839u, 0x4819u, {0xa0,0xbe,0x28,0x56,0xae,0x6b,0x3a,0xdb}};
constexpr FAudioGUID kIidIXAPOParameters = {0x26d95c66u, 0x80f2u, 0x499au, {0xad,0x54,0x5a,0xe7,0xf0,0x1c,0x6d,0x98}};
constexpr uint32_t   kNativeFapoMagic    = 0x4641504Fu; // 'FAPO'

// Bind a Win64 TEB once per FAudio/SDL3 audio worker thread before invoking guest callbacks / XAPOs.
static void ensure_audio_thread_teb() {
  static thread_local bool t_bound = false;
  if (!t_bound) {
    t_bound = true;
    (void)cpu::backend().init_thread_teb64();
  }
}

static bool g_sdl_audio_inited = false;
void ensure_sdl_audio() {
  if (g_sdl_audio_inited) return;
  g_sdl_audio_inited = true;
  if (!SDL_WasInit(SDL_INIT_AUDIO)) {
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
      URN_WARN("xaudio2", "SDL_InitSubSystem(AUDIO) failed: %s", SDL_GetError());
    }
  }
}

SDL_AudioFormat pick_sdl_format(uint16_t tag, uint16_t bps) {
  if (tag == 3 && bps == 32) return SDL_AUDIO_F32LE;
  if (bps == 8) return SDL_AUDIO_U8;
  if (bps == 32) return SDL_AUDIO_S32LE;
  return SDL_AUDIO_S16LE;
}

// ---------------------------------------------------------------------------
// Native FAudio FAPO -> Guest COM wrapper (CreateAudioReverb, VolumeMeter, CreateFX)
// ---------------------------------------------------------------------------
struct NativeFapoCom64 {
  void** vtable = nullptr;
  uint32_t magic = kNativeFapoMagic;
  FAPO* real_fapo = nullptr;
  bool is_reverb = false;
  std::atomic<uint32_t> refs{1};
};

void* g_vt_native_fapo[16]{};

URN_MS_ABI LONG nfapo_QI(NativeFapoCom64* self, const FAudioGUID* riid, void** ppv) {
  if (!ppv) return static_cast<LONG>(0x80004003u);
  if (!riid || std::memcmp(riid, &kIidIUnknown, 16) == 0 ||
      std::memcmp(riid, &kIidIXAPO, 16) == 0 ||
      std::memcmp(riid, &kIidIXAPOParameters, 16) == 0) {
    self->refs.fetch_add(1, std::memory_order_relaxed);
    *ppv = self;
    return 0;
  }
  *ppv = nullptr;
  return static_cast<LONG>(0x80004002u);
}
URN_MS_ABI uint32_t nfapo_AddRef(NativeFapoCom64* self) {
  return self->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}
URN_MS_ABI uint32_t nfapo_Release(NativeFapoCom64* self) {
  uint32_t r = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (r == 0) {
    if (self->real_fapo && self->real_fapo->Release) self->real_fapo->Release(self->real_fapo);
    delete self;
  }
  return r;
}
URN_MS_ABI LONG nfapo_GetRegProps(NativeFapoCom64* self, FAPORegistrationProperties** pp) {
  return (self->real_fapo && self->real_fapo->GetRegistrationProperties)
             ? static_cast<LONG>(self->real_fapo->GetRegistrationProperties(self->real_fapo, pp))
             : 0;
}
URN_MS_ABI LONG nfapo_IsInFmt(NativeFapoCom64* self, const FAudioWaveFormatEx* out,
                              const FAudioWaveFormatEx* req, FAudioWaveFormatEx** sup) {
  return (self->real_fapo && self->real_fapo->IsInputFormatSupported)
             ? static_cast<LONG>(self->real_fapo->IsInputFormatSupported(self->real_fapo, out, req, sup))
             : 0;
}
URN_MS_ABI LONG nfapo_IsOutFmt(NativeFapoCom64* self, const FAudioWaveFormatEx* in,
                               const FAudioWaveFormatEx* req, FAudioWaveFormatEx** sup) {
  return (self->real_fapo && self->real_fapo->IsOutputFormatSupported)
             ? static_cast<LONG>(self->real_fapo->IsOutputFormatSupported(self->real_fapo, in, req, sup))
             : 0;
}
URN_MS_ABI LONG nfapo_Initialize(NativeFapoCom64* self, const void* data, uint32_t size) {
  return (self->real_fapo && self->real_fapo->Initialize)
             ? static_cast<LONG>(self->real_fapo->Initialize(self->real_fapo, data, size))
             : 0;
}
URN_MS_ABI void nfapo_Reset(NativeFapoCom64* self) {
  if (self->real_fapo && self->real_fapo->Reset) self->real_fapo->Reset(self->real_fapo);
}
URN_MS_ABI LONG nfapo_Ok(void*) { return 0; }

NativeFapoCom64* wrap_native_fapo(FAPO* fapo, bool is_reverb = false) {
  if (!g_vt_native_fapo[0]) {
    g_vt_native_fapo[0] = ::urn::cpu::wrap_com64_slot(&nfapo_QI);
    g_vt_native_fapo[1] = ::urn::cpu::wrap_com64_slot(&nfapo_AddRef);
    g_vt_native_fapo[2] = ::urn::cpu::wrap_com64_slot(&nfapo_Release);
    g_vt_native_fapo[3] = ::urn::cpu::wrap_com64_slot(&nfapo_GetRegProps);
    g_vt_native_fapo[4] = ::urn::cpu::wrap_com64_slot(&nfapo_IsInFmt);
    g_vt_native_fapo[5] = ::urn::cpu::wrap_com64_slot(&nfapo_IsOutFmt);
    g_vt_native_fapo[6] = ::urn::cpu::wrap_com64_slot(&nfapo_Initialize);
    g_vt_native_fapo[7] = ::urn::cpu::wrap_com64_slot(&nfapo_Reset);
    for (int i = 8; i < 16; ++i) g_vt_native_fapo[i] = ::urn::cpu::wrap_com64_slot(&nfapo_Ok);
  }
  auto* obj = new NativeFapoCom64();
  obj->vtable = g_vt_native_fapo;
  obj->real_fapo = fapo;
  obj->is_reverb = is_reverb;
  return obj;
}

// ---------------------------------------------------------------------------
// Guest IXAPO / IXAPOParameters -> FAudio FAPO bridge
// ---------------------------------------------------------------------------
struct GuestXapoBridge {
  FAPO fapo{}; // MUST be first member so FAPO* casts directly to GuestXapoBridge*
  ComObj* xapo = nullptr;        // Guest IXAPO*
  ComObj* xapo_params = nullptr; // Guest IXAPOParameters* (optional)
  uint32_t in_ch = 2;
  uint32_t out_ch = 2;
  std::atomic<int32_t> refs{1};
};

int32_t gxapo_AddRef(void* raw) {
  auto* b = static_cast<GuestXapoBridge*>(raw);
  return b->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}

int32_t gxapo_Release(void* raw) {
  auto* b = static_cast<GuestXapoBridge*>(raw);
  int32_t r = b->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (r == 0) {
    ensure_audio_thread_teb();
    if (b->xapo && b->xapo->vtable && b->xapo->vtable[2]) {
      cpu::backend().call_guest64(reinterpret_cast<uint64_t>(b->xapo->vtable[2]),
                                  reinterpret_cast<uint64_t>(b->xapo));
    }
    if (b->xapo_params && b->xapo_params->vtable && b->xapo_params->vtable[2]) {
      cpu::backend().call_guest64(reinterpret_cast<uint64_t>(b->xapo_params->vtable[2]),
                                  reinterpret_cast<uint64_t>(b->xapo_params));
    }
    delete b;
  }
  return r;
}

uint32_t gxapo_GetRegProps(void* raw, FAPORegistrationProperties** pp) {
  auto* b = static_cast<GuestXapoBridge*>(raw);
  if (!b->xapo || !b->xapo->vtable || !b->xapo->vtable[3]) return 0x80004001u;
  ensure_audio_thread_teb();
  return static_cast<uint32_t>(cpu::backend().call_guest64(
      reinterpret_cast<uint64_t>(b->xapo->vtable[3]),
      reinterpret_cast<uint64_t>(b->xapo),
      reinterpret_cast<uint64_t>(pp)));
}

uint32_t gxapo_IsInFmt(void* raw, const FAudioWaveFormatEx* out,
                       const FAudioWaveFormatEx* req, FAudioWaveFormatEx** sup) {
  auto* b = static_cast<GuestXapoBridge*>(raw);
  if (!b->xapo || !b->xapo->vtable || !b->xapo->vtable[4]) return 0;
  ensure_audio_thread_teb();
  return static_cast<uint32_t>(cpu::backend().call_guest64(
      reinterpret_cast<uint64_t>(b->xapo->vtable[4]),
      reinterpret_cast<uint64_t>(b->xapo),
      reinterpret_cast<uint64_t>(out),
      reinterpret_cast<uint64_t>(req),
      reinterpret_cast<uint64_t>(sup)));
}

uint32_t gxapo_IsOutFmt(void* raw, const FAudioWaveFormatEx* in,
                        const FAudioWaveFormatEx* req, FAudioWaveFormatEx** sup) {
  auto* b = static_cast<GuestXapoBridge*>(raw);
  if (!b->xapo || !b->xapo->vtable || !b->xapo->vtable[5]) return 0;
  ensure_audio_thread_teb();
  return static_cast<uint32_t>(cpu::backend().call_guest64(
      reinterpret_cast<uint64_t>(b->xapo->vtable[5]),
      reinterpret_cast<uint64_t>(b->xapo),
      reinterpret_cast<uint64_t>(in),
      reinterpret_cast<uint64_t>(req),
      reinterpret_cast<uint64_t>(sup)));
}

uint32_t gxapo_Initialize(void* raw, const void* data, uint32_t size) {
  auto* b = static_cast<GuestXapoBridge*>(raw);
  if (!b->xapo || !b->xapo->vtable || !b->xapo->vtable[6]) return 0;
  ensure_audio_thread_teb();
  return static_cast<uint32_t>(cpu::backend().call_guest64(
      reinterpret_cast<uint64_t>(b->xapo->vtable[6]),
      reinterpret_cast<uint64_t>(b->xapo),
      reinterpret_cast<uint64_t>(data), size));
}

void gxapo_Reset(void* raw) {
  auto* b = static_cast<GuestXapoBridge*>(raw);
  if (!b->xapo || !b->xapo->vtable || !b->xapo->vtable[7]) return;
  ensure_audio_thread_teb();
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(b->xapo->vtable[7]),
                              reinterpret_cast<uint64_t>(b->xapo));
}

uint32_t gxapo_LockForProcess(void* raw,
                              uint32_t in_cnt, const FAPOLockForProcessBufferParameters* in_p,
                              uint32_t out_cnt, const FAPOLockForProcessBufferParameters* out_p) {
  auto* b = static_cast<GuestXapoBridge*>(raw);
  if (!b->xapo || !b->xapo->vtable || !b->xapo->vtable[8]) return 0;
  ensure_audio_thread_teb();
  // Convert packed 12B FAudio lock structs -> Windows 16B natural-aligned structs
  WinXapoLockBuf win_in[8]{}, win_out[8]{};
  uint32_t ni = std::min<uint32_t>(in_cnt, 8u);
  uint32_t no = std::min<uint32_t>(out_cnt, 8u);
  for (uint32_t i = 0; i < ni; ++i) {
    win_in[i].pFormat = in_p[i].pFormat;
    win_in[i].MaxFrameCount = in_p[i].MaxFrameCount;
  }
  for (uint32_t i = 0; i < no; ++i) {
    win_out[i].pFormat = out_p[i].pFormat;
    win_out[i].MaxFrameCount = out_p[i].MaxFrameCount;
  }
  if (ni && in_p[0].pFormat) b->in_ch = std::max<uint32_t>(1u, in_p[0].pFormat->nChannels);
  if (no && out_p[0].pFormat) b->out_ch = std::max<uint32_t>(1u, out_p[0].pFormat->nChannels);
  return static_cast<uint32_t>(cpu::backend().call_guest64(
      reinterpret_cast<uint64_t>(b->xapo->vtable[8]),
      reinterpret_cast<uint64_t>(b->xapo),
      ni, reinterpret_cast<uint64_t>(ni ? win_in : nullptr),
      no, reinterpret_cast<uint64_t>(no ? win_out : nullptr)));
}

void gxapo_UnlockForProcess(void* raw) {
  auto* b = static_cast<GuestXapoBridge*>(raw);
  if (!b->xapo || !b->xapo->vtable || !b->xapo->vtable[9]) return;
  ensure_audio_thread_teb();
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(b->xapo->vtable[9]),
                              reinterpret_cast<uint64_t>(b->xapo));
}

void gxapo_Process(void* raw,
                   uint32_t in_cnt, const FAPOProcessBufferParameters* in_p,
                   uint32_t out_cnt, FAPOProcessBufferParameters* out_p,
                   int32_t is_enabled) {
  auto* b = static_cast<GuestXapoBridge*>(raw);
  if (!b->xapo || !b->xapo->vtable || !b->xapo->vtable[10]) return;
  ensure_audio_thread_teb();
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(b->xapo->vtable[10]),
                              reinterpret_cast<uint64_t>(b->xapo),
                              in_cnt, reinterpret_cast<uint64_t>(in_p),
                              out_cnt, reinterpret_cast<uint64_t>(out_p),
                              static_cast<uint64_t>(is_enabled ? 1 : 0));
}

uint32_t gxapo_CalcInputFrames(void* raw, uint32_t out_frames) {
  auto* b = static_cast<GuestXapoBridge*>(raw);
  if (!b->xapo || !b->xapo->vtable || !b->xapo->vtable[11]) return out_frames;
  ensure_audio_thread_teb();
  return static_cast<uint32_t>(cpu::backend().call_guest64(
      reinterpret_cast<uint64_t>(b->xapo->vtable[11]),
      reinterpret_cast<uint64_t>(b->xapo), out_frames));
}

uint32_t gxapo_CalcOutputFrames(void* raw, uint32_t in_frames) {
  auto* b = static_cast<GuestXapoBridge*>(raw);
  if (!b->xapo || !b->xapo->vtable || !b->xapo->vtable[12]) return in_frames;
  ensure_audio_thread_teb();
  return static_cast<uint32_t>(cpu::backend().call_guest64(
      reinterpret_cast<uint64_t>(b->xapo->vtable[12]),
      reinterpret_cast<uint64_t>(b->xapo), in_frames));
}

void gxapo_SetParameters(void* raw, const void* params, uint32_t size) {
  auto* b = static_cast<GuestXapoBridge*>(raw);
  if (!b->xapo_params || !b->xapo_params->vtable || !b->xapo_params->vtable[3]) return;
  ensure_audio_thread_teb();
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(b->xapo_params->vtable[3]),
                              reinterpret_cast<uint64_t>(b->xapo_params),
                              reinterpret_cast<uint64_t>(params), size);
}

void gxapo_GetParameters(void* raw, void* params, uint32_t size) {
  auto* b = static_cast<GuestXapoBridge*>(raw);
  if (!b->xapo_params || !b->xapo_params->vtable || !b->xapo_params->vtable[4]) return;
  ensure_audio_thread_teb();
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(b->xapo_params->vtable[4]),
                              reinterpret_cast<uint64_t>(b->xapo_params),
                              reinterpret_cast<uint64_t>(params), size);
}

FAPO* wrap_guest_or_native_effect(void* pEffect, std::vector<FAPO*>& temp_refs, bool& out_is_reverb) {
  out_is_reverb = false;
  if (!pEffect) return nullptr;
  auto* unk = static_cast<ComObj*>(pEffect);
  if (unk->vtable == g_vt_native_fapo) {
    auto* nf = static_cast<NativeFapoCom64*>(pEffect);
    if (nf->magic == kNativeFapoMagic && nf->real_fapo) {
      out_is_reverb = nf->is_reverb;
      return nf->real_fapo;
    }
  }
  if (!unk->vtable || !unk->vtable[0]) return nullptr;

  void* raw_xapo = nullptr;
  LONG hr = static_cast<LONG>(cpu::backend().call_guest64(
      reinterpret_cast<uint64_t>(unk->vtable[0]),
      reinterpret_cast<uint64_t>(unk),
      reinterpret_cast<uint64_t>(&kIidIXAPO),
      reinterpret_cast<uint64_t>(&raw_xapo)));
  if (hr < 0 || !raw_xapo) {
    URN_WARN("xaudio2", "QI(IID_IXAPO) on %p failed hr=0x%x", pEffect, static_cast<uint32_t>(hr));
    return nullptr;
  }

  void* raw_params = nullptr;
  LONG phr = static_cast<LONG>(cpu::backend().call_guest64(
      reinterpret_cast<uint64_t>(unk->vtable[0]),
      reinterpret_cast<uint64_t>(unk),
      reinterpret_cast<uint64_t>(&kIidIXAPOParameters),
      reinterpret_cast<uint64_t>(&raw_params)));

  auto* b = new GuestXapoBridge();
  b->xapo = static_cast<ComObj*>(raw_xapo);
  b->xapo_params = (phr >= 0 && raw_params) ? static_cast<ComObj*>(raw_params) : nullptr;
  b->fapo.AddRef                    = &gxapo_AddRef;
  b->fapo.Release                   = &gxapo_Release;
  b->fapo.GetRegistrationProperties = &gxapo_GetRegProps;
  b->fapo.IsInputFormatSupported    = &gxapo_IsInFmt;
  b->fapo.IsOutputFormatSupported   = &gxapo_IsOutFmt;
  b->fapo.Initialize                = &gxapo_Initialize;
  b->fapo.Reset                     = &gxapo_Reset;
  b->fapo.LockForProcess            = &gxapo_LockForProcess;
  b->fapo.UnlockForProcess          = &gxapo_UnlockForProcess;
  b->fapo.Process                   = &gxapo_Process;
  b->fapo.CalcInputFrames           = &gxapo_CalcInputFrames;
  b->fapo.CalcOutputFrames          = &gxapo_CalcOutputFrames;
  b->fapo.SetParameters             = &gxapo_SetParameters;
  b->fapo.GetParameters             = &gxapo_GetParameters;
  temp_refs.push_back(&b->fapo);
  return &b->fapo;
}

// ---------------------------------------------------------------------------
// Guest Callback Bridges (IXAudio2EngineCallback & IXAudio2VoiceCallback)
// ---------------------------------------------------------------------------
struct GuestEngineCbBridge {
  FAudioEngineCallback cb{};
  ComObj* guest = nullptr;
};

void gcb_OnPassStart(FAudioEngineCallback* raw) {
  auto* b = reinterpret_cast<GuestEngineCbBridge*>(raw);
  if (!b->guest || !b->guest->vtable || !b->guest->vtable[0]) return;
  ensure_audio_thread_teb();
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(b->guest->vtable[0]),
                              reinterpret_cast<uint64_t>(b->guest));
}
void gcb_OnPassEnd(FAudioEngineCallback* raw) {
  auto* b = reinterpret_cast<GuestEngineCbBridge*>(raw);
  if (!b->guest || !b->guest->vtable || !b->guest->vtable[1]) return;
  ensure_audio_thread_teb();
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(b->guest->vtable[1]),
                              reinterpret_cast<uint64_t>(b->guest));
}
void gcb_OnCritErr(FAudioEngineCallback* raw, uint32_t err) {
  auto* b = reinterpret_cast<GuestEngineCbBridge*>(raw);
  if (!b->guest || !b->guest->vtable || !b->guest->vtable[2]) return;
  ensure_audio_thread_teb();
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(b->guest->vtable[2]),
                              reinterpret_cast<uint64_t>(b->guest), err);
}

struct GuestVoiceCbBridge {
  FAudioVoiceCallback cb{};
  ComObj* guest = nullptr;
};

void gvcb_OnPassStart(FAudioVoiceCallback* raw, uint32_t bytes_req) {
  auto* b = reinterpret_cast<GuestVoiceCbBridge*>(raw);
  if (!b->guest || !b->guest->vtable || !b->guest->vtable[0]) return;
  ensure_audio_thread_teb();
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(b->guest->vtable[0]),
                              reinterpret_cast<uint64_t>(b->guest), bytes_req);
}
void gvcb_OnPassEnd(FAudioVoiceCallback* raw) {
  auto* b = reinterpret_cast<GuestVoiceCbBridge*>(raw);
  if (!b->guest || !b->guest->vtable || !b->guest->vtable[1]) return;
  ensure_audio_thread_teb();
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(b->guest->vtable[1]),
                              reinterpret_cast<uint64_t>(b->guest));
}
void gvcb_OnStreamEnd(FAudioVoiceCallback* raw) {
  auto* b = reinterpret_cast<GuestVoiceCbBridge*>(raw);
  if (!b->guest || !b->guest->vtable || !b->guest->vtable[2]) return;
  ensure_audio_thread_teb();
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(b->guest->vtable[2]),
                              reinterpret_cast<uint64_t>(b->guest));
}
void gvcb_OnBufStart(FAudioVoiceCallback* raw, void* ctx) {
  auto* b = reinterpret_cast<GuestVoiceCbBridge*>(raw);
  if (!b->guest || !b->guest->vtable || !b->guest->vtable[3]) return;
  ensure_audio_thread_teb();
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(b->guest->vtable[3]),
                              reinterpret_cast<uint64_t>(b->guest),
                              reinterpret_cast<uint64_t>(ctx));
}
void gvcb_OnBufEnd(FAudioVoiceCallback* raw, void* ctx) {
  auto* b = reinterpret_cast<GuestVoiceCbBridge*>(raw);
  if (!b->guest || !b->guest->vtable || !b->guest->vtable[4]) return;
  ensure_audio_thread_teb();
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(b->guest->vtable[4]),
                              reinterpret_cast<uint64_t>(b->guest),
                              reinterpret_cast<uint64_t>(ctx));
}
void gvcb_OnLoopEnd(FAudioVoiceCallback* raw, void* ctx) {
  auto* b = reinterpret_cast<GuestVoiceCbBridge*>(raw);
  if (!b->guest || !b->guest->vtable || !b->guest->vtable[5]) return;
  ensure_audio_thread_teb();
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(b->guest->vtable[5]),
                              reinterpret_cast<uint64_t>(b->guest),
                              reinterpret_cast<uint64_t>(ctx));
}
void gvcb_OnError(FAudioVoiceCallback* raw, void* ctx, uint32_t err) {
  auto* b = reinterpret_cast<GuestVoiceCbBridge*>(raw);
  if (!b->guest || !b->guest->vtable || !b->guest->vtable[6]) return;
  ensure_audio_thread_teb();
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(b->guest->vtable[6]),
                              reinterpret_cast<uint64_t>(b->guest),
                              reinterpret_cast<uint64_t>(ctx), err);
}

// ---------------------------------------------------------------------------
// IXAudio2 / IXAudio2Voice COM Wrappers over FAudio
// ---------------------------------------------------------------------------
struct XA2Voice64 {
  void** vtable = nullptr;
  FAudioVoice* real = nullptr;
  GuestVoiceCbBridge* vcb = nullptr;
  std::vector<bool> fx_is_reverb;
};

struct XA2Engine64 {
  void** vtable = nullptr;
  FAudio* real = nullptr;
  std::atomic<uint32_t> refs{1};
  std::mutex cb_mtx;
  std::unordered_map<void*, GuestEngineCbBridge*> eng_cbs;
};

void* g_vt_xaudio2[15]{};
void* g_vt_master_voice[20]{};
void* g_vt_submix_voice[19]{};
void* g_vt_source_voice[29]{};
bool  g_xa2_vt_inited = false;

static const FAudioVoiceSends* unwrap_sends(const XA2_VOICE_SENDS* in,
                                            FAudioVoiceSends& out_hdr,
                                            std::vector<FAudioSendDescriptor>& out_vec) {
  if (!in) return nullptr;
  out_vec.resize(in->SendCount);
  for (uint32_t i = 0; i < in->SendCount; ++i) {
    out_vec[i].Flags = in->pSends[i].Flags;
    auto* v = static_cast<XA2Voice64*>(in->pSends[i].pOutputVoice);
    out_vec[i].pOutputVoice = v ? v->real : nullptr;
  }
  out_hdr.SendCount = in->SendCount;
  out_hdr.pSends = out_vec.empty() ? nullptr : out_vec.data();
  return &out_hdr;
}

static const FAudioEffectChain* unwrap_effects(const XA2_EFFECT_CHAIN* in,
                                               FAudioEffectChain& out_hdr,
                                               std::vector<FAudioEffectDescriptor>& out_vec,
                                               std::vector<FAPO*>& temp_refs,
                                               std::vector<bool>& out_is_reverb) {
  out_is_reverb.clear();
  if (!in) return nullptr;
  out_vec.reserve(in->EffectCount);
  for (uint32_t i = 0; i < in->EffectCount; ++i) {
    bool is_rev = false;
    FAPO* fapo = wrap_guest_or_native_effect(in->pEffectDescriptors[i].pEffect, temp_refs, is_rev);
    if (!fapo) continue;
    FAudioEffectDescriptor d{};
    d.pEffect = fapo;
    d.InitialState = in->pEffectDescriptors[i].InitialState ? 1 : 0;
    d.OutputChannels = in->pEffectDescriptors[i].OutputChannels;
    out_vec.push_back(d);
    out_is_reverb.push_back(is_rev);
  }
  out_hdr.EffectCount = static_cast<uint32_t>(out_vec.size());
  out_hdr.pEffectDescriptors = out_vec.empty() ? nullptr : out_vec.data();
  return &out_hdr;
}

static void release_temp_fapos(std::vector<FAPO*>& temp_refs) {
  for (FAPO* f : temp_refs) {
    if (f && f->Release) f->Release(f);
  }
}

// --- IXAudio2Voice (slots 0..18) ---
URN_MS_ABI void xv_GetVoiceDetails(XA2Voice64* v, FAudioVoiceDetails* d) {
  if (v && v->real && d) FAudioVoice_GetVoiceDetails(v->real, d);
}
URN_MS_ABI LONG xv_SetOutputVoices(XA2Voice64* v, const XA2_VOICE_SENDS* sends) {
  if (!v || !v->real) return static_cast<LONG>(0x80070057u);
  FAudioVoiceSends hdr{};
  std::vector<FAudioSendDescriptor> vec;
  return static_cast<LONG>(FAudioVoice_SetOutputVoices(v->real, unwrap_sends(sends, hdr, vec)));
}
URN_MS_ABI LONG xv_SetEffectChain(XA2Voice64* v, const XA2_EFFECT_CHAIN* chain) {
  if (!v || !v->real) return static_cast<LONG>(0x80070057u);
  FAudioEffectChain hdr{};
  std::vector<FAudioEffectDescriptor> vec;
  std::vector<FAPO*> temp_refs;
  std::vector<bool> is_rev;
  uint32_t hr = FAudioVoice_SetEffectChain(v->real, unwrap_effects(chain, hdr, vec, temp_refs, is_rev));
  if (hr == 0) v->fx_is_reverb = std::move(is_rev);
  release_temp_fapos(temp_refs);
  return static_cast<LONG>(hr);
}
URN_MS_ABI LONG xv_EnableEffect(XA2Voice64* v, uint32_t idx, uint32_t op) {
  return (v && v->real) ? static_cast<LONG>(FAudioVoice_EnableEffect(v->real, idx, op)) : 0;
}
URN_MS_ABI LONG xv_DisableEffect(XA2Voice64* v, uint32_t idx, uint32_t op) {
  return (v && v->real) ? static_cast<LONG>(FAudioVoice_DisableEffect(v->real, idx, op)) : 0;
}
URN_MS_ABI void xv_GetEffectState(XA2Voice64* v, uint32_t idx, int32_t* pEnabled) {
  if (v && v->real && pEnabled) FAudioVoice_GetEffectState(v->real, idx, pEnabled);
}
URN_MS_ABI LONG xv_SetEffectParameters(XA2Voice64* v, uint32_t idx, const void* params,
                                       uint32_t size, uint32_t op) {
  if (!v || !v->real) return 0;
  // Windows XAudio2 2.8/2.9 XAUDIO2FX_REVERB_PARAMETERS is 56B (52B + BOOL DisableLateField)
  // or 57B (53B with SideDelay at byte 10 + BOOL DisableLateField), whereas FAudioCreateReverb
  // expects 52B FAudioFXReverbParameters (passing >52B overflows FAPOBase's parameter ring!).
  if (params && idx < v->fx_is_reverb.size() && v->fx_is_reverb[idx]) {
    FAudioFXReverbParameters p52{};
    if (size == 56) {
      std::memcpy(&p52, params, sizeof(p52));
      return static_cast<LONG>(FAudioVoice_SetEffectParameters(v->real, idx, &p52, sizeof(p52), op));
    }
    if (size == 57) {
      const auto* b = static_cast<const uint8_t*>(params);
      auto* dst = reinterpret_cast<uint8_t*>(&p52);
      std::memcpy(dst, b, 10);
      std::memcpy(dst + 10, b + 11, sizeof(p52) - 10);
      return static_cast<LONG>(FAudioVoice_SetEffectParameters(v->real, idx, &p52, sizeof(p52), op));
    }
    if (size > sizeof(p52)) {
      std::memcpy(&p52, params, sizeof(p52));
      return static_cast<LONG>(FAudioVoice_SetEffectParameters(v->real, idx, &p52, sizeof(p52), op));
    }
  }
  return static_cast<LONG>(FAudioVoice_SetEffectParameters(v->real, idx, params, size, op));
}
URN_MS_ABI LONG xv_GetEffectParameters(XA2Voice64* v, uint32_t idx, void* params, uint32_t size) {
  if (!v || !v->real) return 0;
  if (params && idx < v->fx_is_reverb.size() && v->fx_is_reverb[idx] && size > sizeof(FAudioFXReverbParameters)) {
    FAudioFXReverbParameters p52{};
    uint32_t hr = FAudioVoice_GetEffectParameters(v->real, idx, &p52, sizeof(p52));
    if (hr == 0) {
      std::memset(params, 0, size);
      if (size == 57) {
        auto* dst = static_cast<uint8_t*>(params);
        const auto* src = reinterpret_cast<const uint8_t*>(&p52);
        std::memcpy(dst, src, 10);
        dst[10] = p52.RearDelay;
        std::memcpy(dst + 11, src + 10, sizeof(p52) - 10);
      } else {
        std::memcpy(params, &p52, sizeof(p52));
      }
    }
    return static_cast<LONG>(hr);
  }
  return static_cast<LONG>(FAudioVoice_GetEffectParameters(v->real, idx, params, size));
}
URN_MS_ABI LONG xv_SetFilterParameters(XA2Voice64* v, const FAudioFilterParameters* p, uint32_t op) {
  return (v && v->real) ? static_cast<LONG>(FAudioVoice_SetFilterParameters(v->real, p, op)) : 0;
}
URN_MS_ABI void xv_GetFilterParameters(XA2Voice64* v, FAudioFilterParameters* p) {
  if (v && v->real && p) FAudioVoice_GetFilterParameters(v->real, p);
}
URN_MS_ABI LONG xv_SetOutputFilterParameters(XA2Voice64* v, XA2Voice64* dst,
                                             const FAudioFilterParameters* p, uint32_t op) {
  return (v && v->real)
             ? static_cast<LONG>(FAudioVoice_SetOutputFilterParameters(v->real, dst ? dst->real : nullptr, p, op))
             : 0;
}
URN_MS_ABI void xv_GetOutputFilterParameters(XA2Voice64* v, XA2Voice64* dst,
                                             FAudioFilterParameters* p) {
  if (v && v->real && p)
    FAudioVoice_GetOutputFilterParameters(v->real, dst ? dst->real : nullptr, p);
}
URN_MS_ABI LONG xv_SetVolume(XA2Voice64* v, float vol, uint32_t op) {
  return (v && v->real) ? static_cast<LONG>(FAudioVoice_SetVolume(v->real, vol, op)) : 0;
}
URN_MS_ABI void xv_GetVolume(XA2Voice64* v, float* pVol) {
  if (v && v->real && pVol) FAudioVoice_GetVolume(v->real, pVol);
}
URN_MS_ABI LONG xv_SetChannelVolumes(XA2Voice64* v, uint32_t ch, const float* vols, uint32_t op) {
  return (v && v->real) ? static_cast<LONG>(FAudioVoice_SetChannelVolumes(v->real, ch, vols, op)) : 0;
}
URN_MS_ABI void xv_GetChannelVolumes(XA2Voice64* v, uint32_t ch, float* vols) {
  if (v && v->real && vols) FAudioVoice_GetChannelVolumes(v->real, ch, vols);
}
URN_MS_ABI LONG xv_SetOutputMatrix(XA2Voice64* v, XA2Voice64* dst, uint32_t src_ch,
                                   uint32_t dst_ch, const float* mat, uint32_t op) {
  return (v && v->real)
             ? static_cast<LONG>(FAudioVoice_SetOutputMatrix(v->real, dst ? dst->real : nullptr, src_ch, dst_ch, mat, op))
             : 0;
}
URN_MS_ABI void xv_GetOutputMatrix(XA2Voice64* v, XA2Voice64* dst, uint32_t src_ch,
                                   uint32_t dst_ch, float* mat) {
  if (v && v->real && mat)
    FAudioVoice_GetOutputMatrix(v->real, dst ? dst->real : nullptr, src_ch, dst_ch, mat);
}
URN_MS_ABI void xv_DestroyVoice(XA2Voice64* v) {
  if (!v) return;
  if (v->real) FAudioVoice_DestroyVoice(v->real);
  delete v->vcb;
  delete v;
}

// --- IXAudio2MasteringVoice (slot 19) ---
URN_MS_ABI LONG xmv_GetChannelMask(XA2Voice64* v, uint32_t* pMask) {
  if (!v || !v->real || !pMask) return static_cast<LONG>(0x80070057u);
  return static_cast<LONG>(FAudioMasteringVoice_GetChannelMask(v->real, pMask));
}

// --- IXAudio2SourceVoice (slots 19..28) ---
URN_MS_ABI LONG xsv_Start(XA2Voice64* v, uint32_t flags, uint32_t op) {
  return (v && v->real) ? static_cast<LONG>(FAudioSourceVoice_Start(v->real, flags, op)) : 0;
}
URN_MS_ABI LONG xsv_Stop(XA2Voice64* v, uint32_t flags, uint32_t op) {
  return (v && v->real) ? static_cast<LONG>(FAudioSourceVoice_Stop(v->real, flags, op)) : 0;
}
URN_MS_ABI LONG xsv_SubmitSourceBuffer(XA2Voice64* v, const FAudioBuffer* buf,
                                       const FAudioBufferWMA* wma) {
  return (v && v->real) ? static_cast<LONG>(FAudioSourceVoice_SubmitSourceBuffer(v->real, buf, wma)) : 0;
}
URN_MS_ABI LONG xsv_FlushSourceBuffers(XA2Voice64* v) {
  return (v && v->real) ? static_cast<LONG>(FAudioSourceVoice_FlushSourceBuffers(v->real)) : 0;
}
URN_MS_ABI LONG xsv_Discontinuity(XA2Voice64* v) {
  return (v && v->real) ? static_cast<LONG>(FAudioSourceVoice_Discontinuity(v->real)) : 0;
}
URN_MS_ABI LONG xsv_ExitLoop(XA2Voice64* v, uint32_t op) {
  return (v && v->real) ? static_cast<LONG>(FAudioSourceVoice_ExitLoop(v->real, op)) : 0;
}
URN_MS_ABI void xsv_GetState(XA2Voice64* v, FAudioVoiceState* st, uint32_t flags) {
  if (v && v->real && st) FAudioSourceVoice_GetState(v->real, st, flags);
}
URN_MS_ABI LONG xsv_SetFrequencyRatio(XA2Voice64* v, float ratio, uint32_t op) {
  return (v && v->real) ? static_cast<LONG>(FAudioSourceVoice_SetFrequencyRatio(v->real, ratio, op)) : 0;
}
URN_MS_ABI void xsv_GetFrequencyRatio(XA2Voice64* v, float* pRatio) {
  if (v && v->real && pRatio) FAudioSourceVoice_GetFrequencyRatio(v->real, pRatio);
}
URN_MS_ABI LONG xsv_SetSourceSampleRate(XA2Voice64* v, uint32_t sr) {
  return (v && v->real) ? static_cast<LONG>(FAudioSourceVoice_SetSourceSampleRate(v->real, sr)) : 0;
}

void init_voice_base_vtable(void** vt) {
  vt[0]  = ::urn::cpu::wrap_com64_slot(&xv_GetVoiceDetails);
  vt[1]  = ::urn::cpu::wrap_com64_slot(&xv_SetOutputVoices);
  vt[2]  = ::urn::cpu::wrap_com64_slot(&xv_SetEffectChain);
  vt[3]  = ::urn::cpu::wrap_com64_slot(&xv_EnableEffect);
  vt[4]  = ::urn::cpu::wrap_com64_slot(&xv_DisableEffect);
  vt[5]  = ::urn::cpu::wrap_com64_slot(&xv_GetEffectState);
  vt[6]  = ::urn::cpu::wrap_com64_slot(&xv_SetEffectParameters);
  vt[7]  = ::urn::cpu::wrap_com64_slot(&xv_GetEffectParameters);
  vt[8]  = ::urn::cpu::wrap_com64_slot(&xv_SetFilterParameters);
  vt[9]  = ::urn::cpu::wrap_com64_slot(&xv_GetFilterParameters);
  vt[10] = ::urn::cpu::wrap_com64_slot(&xv_SetOutputFilterParameters);
  vt[11] = ::urn::cpu::wrap_com64_slot(&xv_GetOutputFilterParameters);
  vt[12] = ::urn::cpu::wrap_com64_slot(&xv_SetVolume);
  vt[13] = ::urn::cpu::wrap_com64_slot(&xv_GetVolume);
  vt[14] = ::urn::cpu::wrap_com64_slot(&xv_SetChannelVolumes);
  vt[15] = ::urn::cpu::wrap_com64_slot(&xv_GetChannelVolumes);
  vt[16] = ::urn::cpu::wrap_com64_slot(&xv_SetOutputMatrix);
  vt[17] = ::urn::cpu::wrap_com64_slot(&xv_GetOutputMatrix);
  vt[18] = ::urn::cpu::wrap_com64_slot(&xv_DestroyVoice);
}

// --- IXAudio2 (slots 0..14) ---
URN_MS_ABI LONG xa2_QueryInterface(XA2Engine64* self, const void*, void** ppv) {
  if (!ppv) return static_cast<LONG>(0x80004003u);
  self->refs.fetch_add(1, std::memory_order_relaxed);
  *ppv = self;
  return 0;
}
URN_MS_ABI uint32_t xa2_AddRef(XA2Engine64* self) {
  return self->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}
URN_MS_ABI uint32_t xa2_Release(XA2Engine64* self) {
  uint32_t r = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (r == 0) {
    std::vector<GuestEngineCbBridge*> dead_cbs;
    {
      std::lock_guard<std::mutex> lk(self->cb_mtx);
      for (auto& [k, v] : self->eng_cbs) {
        if (self->real) FAudio_UnregisterForCallbacks(self->real, &v->cb);
        dead_cbs.push_back(v);
      }
      self->eng_cbs.clear();
    }
    if (self->real) FAudio_Release(self->real);
    for (auto* b : dead_cbs) delete b;
    delete self;
  }
  return r;
}

URN_MS_ABI LONG xa2_RegisterForCallbacks(XA2Engine64* eng, ComObj* guest_cb) {
  if (!eng || !eng->real || !guest_cb) return static_cast<LONG>(0x80070057u);
  auto* b = new GuestEngineCbBridge();
  b->guest = guest_cb;
  b->cb.OnProcessingPassStart = &gcb_OnPassStart;
  b->cb.OnProcessingPassEnd   = &gcb_OnPassEnd;
  b->cb.OnCriticalError       = &gcb_OnCritErr;
  {
    std::lock_guard<std::mutex> lk(eng->cb_mtx);
    eng->eng_cbs[guest_cb] = b;
  }
  return static_cast<LONG>(FAudio_RegisterForCallbacks(eng->real, &b->cb));
}

URN_MS_ABI void xa2_UnregisterForCallbacks(XA2Engine64* eng, ComObj* guest_cb) {
  if (!eng || !eng->real || !guest_cb) return;
  GuestEngineCbBridge* b = nullptr;
  {
    std::lock_guard<std::mutex> lk(eng->cb_mtx);
    auto it = eng->eng_cbs.find(guest_cb);
    if (it != eng->eng_cbs.end()) {
      b = it->second;
      eng->eng_cbs.erase(it);
    }
  }
  if (b) {
    FAudio_UnregisterForCallbacks(eng->real, &b->cb);
    delete b;
  }
}

URN_MS_ABI LONG xa2_CreateSourceVoice(XA2Engine64* eng, XA2Voice64** ppVoice,
                                      const FAudioWaveFormatEx* fmt, uint32_t flags,
                                      float maxFreqRatio, ComObj* guest_cb,
                                      const XA2_VOICE_SENDS* sends,
                                      const XA2_EFFECT_CHAIN* effects) {
  if (!eng || !eng->real || !ppVoice) return static_cast<LONG>(0x80070057u);
  GuestVoiceCbBridge* vcb = nullptr;
  if (guest_cb) {
    vcb = new GuestVoiceCbBridge();
    vcb->guest = guest_cb;
    vcb->cb.OnVoiceProcessingPassStart = &gvcb_OnPassStart;
    vcb->cb.OnVoiceProcessingPassEnd   = &gvcb_OnPassEnd;
    vcb->cb.OnStreamEnd                = &gvcb_OnStreamEnd;
    vcb->cb.OnBufferStart              = &gvcb_OnBufStart;
    vcb->cb.OnBufferEnd                = &gvcb_OnBufEnd;
    vcb->cb.OnLoopEnd                  = &gvcb_OnLoopEnd;
    vcb->cb.OnVoiceError               = &gvcb_OnError;
  }
  FAudioVoiceSends send_hdr{};
  std::vector<FAudioSendDescriptor> send_vec;
  FAudioEffectChain fx_hdr{};
  std::vector<FAudioEffectDescriptor> fx_vec;
  std::vector<FAPO*> temp_refs;
  std::vector<bool> is_rev;

  FAudioSourceVoice* real = nullptr;
  uint32_t hr = FAudio_CreateSourceVoice(
      eng->real, &real, fmt, flags, maxFreqRatio,
      vcb ? &vcb->cb : nullptr,
      unwrap_sends(sends, send_hdr, send_vec),
      unwrap_effects(effects, fx_hdr, fx_vec, temp_refs, is_rev));
  release_temp_fapos(temp_refs);
  if (hr != 0 || !real) {
    delete vcb;
    return static_cast<LONG>(hr ? hr : 0x80004005u);
  }
  auto* v = new XA2Voice64();
  v->vtable = g_vt_source_voice;
  v->real = real;
  v->vcb = vcb;
  v->fx_is_reverb = std::move(is_rev);
  *ppVoice = v;
  return 0;
}

URN_MS_ABI LONG xa2_CreateSubmixVoice(XA2Engine64* eng, XA2Voice64** ppVoice,
                                      uint32_t ch, uint32_t sr, uint32_t flags, uint32_t stage,
                                      const XA2_VOICE_SENDS* sends,
                                      const XA2_EFFECT_CHAIN* effects) {
  if (!eng || !eng->real || !ppVoice) return static_cast<LONG>(0x80070057u);
  FAudioVoiceSends send_hdr{};
  std::vector<FAudioSendDescriptor> send_vec;
  FAudioEffectChain fx_hdr{};
  std::vector<FAudioEffectDescriptor> fx_vec;
  std::vector<FAPO*> temp_refs;
  std::vector<bool> is_rev;

  FAudioSubmixVoice* real = nullptr;
  uint32_t hr = FAudio_CreateSubmixVoice(
      eng->real, &real, ch, sr, flags, stage,
      unwrap_sends(sends, send_hdr, send_vec),
      unwrap_effects(effects, fx_hdr, fx_vec, temp_refs, is_rev));
  release_temp_fapos(temp_refs);
  if (hr != 0 || !real) return static_cast<LONG>(hr ? hr : 0x80004005u);
  auto* v = new XA2Voice64();
  v->vtable = g_vt_submix_voice;
  v->real = real;
  v->fx_is_reverb = std::move(is_rev);
  *ppVoice = v;
  return 0;
}

URN_MS_ABI LONG xa2_CreateMasteringVoice(XA2Engine64* eng, XA2Voice64** ppVoice,
                                         uint32_t ch, uint32_t sr, uint32_t flags,
                                         LPCWSTR /*deviceId*/,
                                         const XA2_EFFECT_CHAIN* effects,
                                         uint32_t /*streamCategory*/) {
  if (!eng || !eng->real || !ppVoice) return static_cast<LONG>(0x80070057u);
  FAudioEffectChain fx_hdr{};
  std::vector<FAudioEffectDescriptor> fx_vec;
  std::vector<FAPO*> temp_refs;
  std::vector<bool> is_rev;

  FAudioMasteringVoice* real = nullptr;
  uint32_t hr = FAudio_CreateMasteringVoice(
      eng->real, &real, ch, sr, flags, /*DeviceIndex=*/0,
      unwrap_effects(effects, fx_hdr, fx_vec, temp_refs, is_rev));
  release_temp_fapos(temp_refs);
  if (hr != 0 || !real) return static_cast<LONG>(hr ? hr : 0x80004005u);
  auto* v = new XA2Voice64();
  v->vtable = g_vt_master_voice;
  v->real = real;
  v->fx_is_reverb = std::move(is_rev);
  *ppVoice = v;
  URN_INFO("xaudio2", "CreateMasteringVoice(ch=%u, sr=%u) -> %p (FAudio SDL3)", ch, sr, static_cast<void*>(v));
  return 0;
}

URN_MS_ABI LONG xa2_StartEngine(XA2Engine64* eng) {
  return (eng && eng->real) ? static_cast<LONG>(FAudio_StartEngine(eng->real)) : 0;
}
URN_MS_ABI void xa2_StopEngine(XA2Engine64* eng) {
  if (eng && eng->real) FAudio_StopEngine(eng->real);
}
URN_MS_ABI LONG xa2_CommitChanges(XA2Engine64* eng, uint32_t op) {
  return (eng && eng->real) ? static_cast<LONG>(FAudio_CommitOperationSet(eng->real, op)) : 0;
}
URN_MS_ABI void xa2_GetPerformanceData(XA2Engine64* eng, FAudioPerformanceData* d) {
  if (eng && eng->real && d) FAudio_GetPerformanceData(eng->real, d);
}
URN_MS_ABI void xa2_SetDebugConfiguration(XA2Engine64* eng, FAudioDebugConfiguration* cfg, void* res) {
  if (eng && eng->real) FAudio_SetDebugConfiguration(eng->real, cfg, res);
}
URN_MS_ABI void xa2_GetProcessingQuantum(XA2Engine64* eng, uint32_t* num, uint32_t* den) {
  if (eng && eng->real) {
    FAudio_GetProcessingQuantum(eng->real, num, den);
  } else {
    if (num) *num = 1;
    if (den) *den = 100;
  }
}
URN_MS_ABI void xa2_GetProcessor(XA2Engine64*, uint32_t* proc) {
  if (proc) *proc = FAUDIO_DEFAULT_PROCESSOR;
}

void init_xaudio2_vtables() {
  if (g_xa2_vt_inited) return;
  g_xa2_vt_inited = true;

  init_voice_base_vtable(g_vt_submix_voice);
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

  g_vt_xaudio2[0]  = ::urn::cpu::wrap_com64_slot(&xa2_QueryInterface);
  g_vt_xaudio2[1]  = ::urn::cpu::wrap_com64_slot(&xa2_AddRef);
  g_vt_xaudio2[2]  = ::urn::cpu::wrap_com64_slot(&xa2_Release);
  g_vt_xaudio2[3]  = ::urn::cpu::wrap_com64_slot(&xa2_RegisterForCallbacks);
  g_vt_xaudio2[4]  = ::urn::cpu::wrap_com64_slot(&xa2_UnregisterForCallbacks);
  g_vt_xaudio2[5]  = ::urn::cpu::wrap_com64_slot(&xa2_CreateSourceVoice);
  g_vt_xaudio2[6]  = ::urn::cpu::wrap_com64_slot(&xa2_CreateSubmixVoice);
  g_vt_xaudio2[7]  = ::urn::cpu::wrap_com64_slot(&xa2_CreateMasteringVoice);
  g_vt_xaudio2[8]  = ::urn::cpu::wrap_com64_slot(&xa2_StartEngine);
  g_vt_xaudio2[9]  = ::urn::cpu::wrap_com64_slot(&xa2_StopEngine);
  g_vt_xaudio2[10] = ::urn::cpu::wrap_com64_slot(&xa2_CommitChanges);
  g_vt_xaudio2[11] = ::urn::cpu::wrap_com64_slot(&xa2_GetPerformanceData);
  g_vt_xaudio2[12] = ::urn::cpu::wrap_com64_slot(&xa2_SetDebugConfiguration);
  g_vt_xaudio2[13] = ::urn::cpu::wrap_com64_slot(&xa2_GetProcessingQuantum);
  g_vt_xaudio2[14] = ::urn::cpu::wrap_com64_slot(&xa2_GetProcessor);
}

URN_MS_ABI LONG xaudio2_Create(XA2Engine64** ppXAudio2, uint32_t flags, uint32_t /*processor*/) {
  if (!ppXAudio2) return static_cast<LONG>(0x80070057u);
  init_xaudio2_vtables();
  FAudio* real = nullptr;
  // FAudio asserts XAudio2Processor == FAUDIO_DEFAULT_PROCESSOR (0xFFFFFFFF);
  // Windows games commonly pass core affinity masks like Processor1 (0x1).
  uint32_t hr = FAudioCreate(&real, flags, FAUDIO_DEFAULT_PROCESSOR);
  if (hr != 0 || !real) {
    URN_WARN("xaudio2", "FAudioCreate(flags=0x%x) failed hr=0x%x", flags, hr);
    return static_cast<LONG>(hr ? hr : 0x80004005u);
  }
  auto* eng = new XA2Engine64();
  eng->vtable = g_vt_xaudio2;
  eng->real = real;
  *ppXAudio2 = eng;
  URN_INFO("xaudio2", "XAudio2Create(flags=0x%x) -> %p (FAudio %u.%u.%u SDL3)",
           flags, static_cast<void*>(eng),
           FAUDIO_MAJOR_VERSION, FAUDIO_MINOR_VERSION, FAUDIO_PATCH_VERSION);
  return 0;
}

URN_MS_ABI LONG xaudio2_CreateReverb(void** ppApo) {
  if (!ppApo) return static_cast<LONG>(0x80070057u);
  FAPO* fapo = nullptr;
  uint32_t hr = FAudioCreateReverb(&fapo, 0);
  if (hr != 0 || !fapo) return static_cast<LONG>(hr ? hr : 0x80004005u);
  *ppApo = wrap_native_fapo(fapo, /*is_reverb=*/true);
  return 0;
}

URN_MS_ABI LONG xaudio2_CreateVolumeMeter(void** ppApo) {
  if (!ppApo) return static_cast<LONG>(0x80070057u);
  FAPO* fapo = nullptr;
  uint32_t hr = FAudioCreateVolumeMeter(&fapo, 0);
  if (hr != 0 || !fapo) return static_cast<LONG>(hr ? hr : 0x80004005u);
  *ppApo = wrap_native_fapo(fapo);
  return 0;
}

URN_MS_ABI LONG xaudio2_CreateFX(const FAudioGUID* clsid, void** ppApo,
                                 const void* pInitData, uint32_t initSize) {
  if (!clsid || !ppApo) return static_cast<LONG>(0x80070057u);
  FAPO* fapo = nullptr;
  uint32_t hr = FAPOFX_CreateFX(clsid, &fapo, pInitData, initSize);
  if (hr != 0 || !fapo) return static_cast<LONG>(hr ? hr : 0x80004005u);
  *ppApo = wrap_native_fapo(fapo);
  return 0;
}

URN_MS_ABI LONG x3daudio_Initialize64(uint32_t mask, float speedOfSound, uint8_t* instance) {
  if (!instance) return static_cast<LONG>(0x80070057u);
  return static_cast<LONG>(F3DAudioInitialize8(mask ? mask : 3u, speedOfSound, instance));
}

URN_MS_ABI void x3daudio_Calculate64(const uint8_t* instance,
                                     const F3DAUDIO_LISTENER* listener,
                                     const F3DAUDIO_EMITTER* emitter,
                                     uint32_t flags,
                                     F3DAUDIO_DSP_SETTINGS* dsp) {
  if (!instance || !listener || !emitter || !dsp) return;
  F3DAudioCalculate(instance, listener, emitter, flags, dsp);
}

} // namespace

void register_xaudio2_apis(Runtime& rt) {
  for (const char* dll : {"xaudio2_9.dll", "xaudio2_9redist.dll", "xaudio2_8.dll"}) {
    rt.register_api(dll, "XAudio2Create",                &xaudio2_Create);
    rt.register_api(dll, "ord_1",                        &xaudio2_Create);
    rt.register_api(dll, "CreateAudioReverb",            &xaudio2_CreateReverb);
    rt.register_api(dll, "ord_2",                        &xaudio2_CreateReverb);
    rt.register_api(dll, "CreateAudioVolumeMeter",       &xaudio2_CreateVolumeMeter);
    rt.register_api(dll, "ord_3",                        &xaudio2_CreateVolumeMeter);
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
