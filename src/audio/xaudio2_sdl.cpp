#include "audio/xaudio2_sdl.hpp"
#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "cpu/exec_backend.hpp"

#include "common/log.hpp"
#include "runtime/win32_types.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <pthread.h>
#include <thread>
#include <vector>

namespace urn::audio {

using namespace urn::win32;

namespace {

constexpr uint32_t kMixSampleRate = 48000;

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

struct XA2EngineCallback {
  void** vtable;
};

struct DecodedBuf {
  std::vector<float> samples; // interleaved (channels * frames)
  uint32_t total_frames = 0;
  uint32_t play_begin = 0;
  uint32_t play_end = 0;
  uint32_t loop_begin = 0;
  uint32_t loop_end = 0;
  uint32_t loops_left = 0; // 255 = XAUDIO2_LOOP_INFINITE
  double   pos = 0.0;      // fractional frame index within buffer
  void*    context = nullptr;
  uint32_t flags = 0;
  bool     started_cb_fired = false;
};

struct PendingVoiceCb {
  enum Kind { BufStart, BufEnd, LoopEnd, StreamEnd } kind;
  XA2VoiceCallback* cb = nullptr;
  void* ctx = nullptr;
};

struct AdpcmCoefPair {
  int16_t c1, c2;
};

static const AdpcmCoefPair kDefaultAdpcmCoefs[7] = {
    {256, 0}, {512, -256}, {0, 0}, {192, 64}, {240, 0}, {460, -208}, {392, -232},
};

static const int32_t kAdpcmAdapt[16] = {
    230, 230, 230, 230, 307, 409, 512, 614,
    768, 614, 512, 409, 307, 230, 230, 230,
};

struct XA2Voice {
  void** vtable = nullptr;
  bool is_master = false;
  bool is_submix = false;
  bool destroyed = false;
  uint32_t channels = 2;
  uint32_t sample_rate = 48000;
  uint32_t bits_per_sample = 16;
  uint16_t format_tag = 1; // 1=PCM, 2=MS-ADPCM, 3=IEEE_FLOAT
  uint16_t block_align = 4;
  uint16_t adpcm_samples_per_block = 32;
  std::vector<AdpcmCoefPair> adpcm_coefs;

  std::atomic<float> volume{1.0f};
  std::atomic<float> freq_ratio{1.0f};
  std::atomic<uint32_t> active_sample_rate{48000};
  std::atomic<bool> running{false};

  // Up to 8 source channels mapped to stereo [L, R] output gains
  float mat_l[8]{1.0f, 0.0f, 0.7f, 0.7f, 0.7f, 0.0f, 0.7f, 0.0f};
  float mat_r[8]{0.0f, 1.0f, 0.7f, 0.7f, 0.0f, 0.7f, 0.0f, 0.7f};
  float ch_vol[8]{1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f};

  XA2VoiceCallback* callback = nullptr;

  std::mutex mtx;
  uint64_t samples_played = 0;
  double   samples_played_f = 0.0;
  std::deque<DecodedBuf> queue;
};

struct XA2Engine {
  void** vtable = nullptr;
  std::atomic<uint32_t> refs{1};
};

// --- Global Persistent 48 kHz Stereo Float32 XAudio2 Mixer ---
std::mutex g_xa2_mixer_mtx;
std::vector<XA2Voice*> g_xa2_voices;
std::vector<XA2EngineCallback*> g_xa2_engine_cbs;
std::atomic<float> g_xa2_master_vol{1.0f};

std::mutex g_xa2_cb_mtx;
std::deque<PendingVoiceCb> g_xa2_pending_cbs;

SDL_AudioStream* g_xa2_sdl_stream = nullptr;
std::atomic<bool> g_xa2_mixer_started{false};
std::atomic<bool> g_xa2_engine_running{true};

static void decode_ms_adpcm(const uint8_t* src, uint32_t len, uint32_t channels,
                            uint16_t block_align, uint16_t spb,
                            const std::vector<AdpcmCoefPair>& coefs,
                            std::vector<float>& out) {
  out.clear();
  if (!src || len == 0 || channels == 0 || channels > 2 || block_align < 7 * channels) return;
  const AdpcmCoefPair* cp = coefs.empty() ? kDefaultAdpcmCoefs : coefs.data();
  const size_t ncoef = coefs.empty() ? 7 : coefs.size();

  auto rd16 = [](const uint8_t* p) -> int16_t {
    int16_t v = 0;
    std::memcpy(&v, p, 2);
    return v;
  };
  auto step_nibble = [&](uint8_t nib, int32_t c1, int32_t c2,
                         int32_t& delta, int32_t& s1, int32_t& s2) -> int16_t {
    int32_t sn = (nib >= 8) ? (static_cast<int32_t>(nib) - 16) : static_cast<int32_t>(nib);
    int32_t pred = ((s1 * c1) + (s2 * c2)) / 256 + sn * delta;
    pred = std::clamp(pred, -32768, 32767);
    s2 = s1;
    s1 = pred;
    delta = std::max<int32_t>(16, (delta * kAdpcmAdapt[nib & 0xF]) / 256);
    return static_cast<int16_t>(pred);
  };

  uint32_t num_blocks = len / block_align;
  if (num_blocks == 0) return;
  uint32_t est_spb = spb ? spb : (2u + (block_align - 7u * channels) * 2u / channels);
  out.reserve(static_cast<size_t>(num_blocks) * est_spb * channels);
  constexpr float kInv32768 = 1.0f / 32768.0f;

  for (uint32_t b = 0; b < num_blocks; ++b) {
    const uint8_t* blk = src + static_cast<size_t>(b) * block_align;
    if (channels == 1) {
      uint8_t pred_idx = blk[0];
      if (pred_idx >= ncoef) pred_idx = 0;
      int32_t c1 = cp[pred_idx].c1, c2 = cp[pred_idx].c2;
      int32_t delta = rd16(blk + 1);
      int32_t s1    = rd16(blk + 3);
      int32_t s2    = rd16(blk + 5);
      out.push_back(static_cast<float>(s2) * kInv32768);
      out.push_back(static_cast<float>(s1) * kInv32768);
      uint32_t emitted = 2;
      for (uint32_t i = 7; i < block_align; ++i) {
        uint8_t byte = blk[i];
        if (spb && emitted >= spb) break;
        out.push_back(static_cast<float>(step_nibble((byte >> 4) & 0xF, c1, c2, delta, s1, s2)) * kInv32768);
        ++emitted;
        if (spb && emitted >= spb) break;
        out.push_back(static_cast<float>(step_nibble(byte & 0xF, c1, c2, delta, s1, s2)) * kInv32768);
        ++emitted;
      }
    } else {
      uint8_t p0 = blk[0], p1 = blk[1];
      if (p0 >= ncoef) p0 = 0;
      if (p1 >= ncoef) p1 = 0;
      int32_t c1_0 = cp[p0].c1, c2_0 = cp[p0].c2;
      int32_t c1_1 = cp[p1].c1, c2_1 = cp[p1].c2;
      int32_t d0 = rd16(blk + 2),  d1 = rd16(blk + 4);
      int32_t s1_0 = rd16(blk + 6), s1_1 = rd16(blk + 8);
      int32_t s2_0 = rd16(blk + 10), s2_1 = rd16(blk + 12);
      out.push_back(static_cast<float>(s2_0) * kInv32768);
      out.push_back(static_cast<float>(s2_1) * kInv32768);
      out.push_back(static_cast<float>(s1_0) * kInv32768);
      out.push_back(static_cast<float>(s1_1) * kInv32768);
      uint32_t emitted = 2;
      for (uint32_t i = 14; i < block_align; ++i) {
        if (spb && emitted >= spb) break;
        uint8_t byte = blk[i];
        out.push_back(static_cast<float>(step_nibble((byte >> 4) & 0xF, c1_0, c2_0, d0, s1_0, s2_0)) * kInv32768);
        out.push_back(static_cast<float>(step_nibble(byte & 0xF, c1_1, c2_1, d1, s1_1, s2_1)) * kInv32768);
        ++emitted;
      }
    }
  }
}

static void decode_voice_buffer(const XA2Voice* v, const uint8_t* data, uint32_t bytes,
                                std::vector<float>& out) {
  out.clear();
  if (!v || !data || bytes == 0) return;
  if (v->format_tag == 2 /*WAVE_FORMAT_ADPCM*/) {
    decode_ms_adpcm(data, bytes, v->channels, v->block_align,
                    v->adpcm_samples_per_block, v->adpcm_coefs, out);
    return;
  }
  if (v->format_tag == 3 /*WAVE_FORMAT_IEEE_FLOAT*/ && v->bits_per_sample == 32) {
    size_t n = bytes / 4;
    out.resize(n);
    std::memcpy(out.data(), data, n * 4);
    return;
  }
  if (v->bits_per_sample == 8) {
    out.resize(bytes);
    for (uint32_t i = 0; i < bytes; ++i) {
      out[i] = (static_cast<float>(data[i]) - 128.0f) * (1.0f / 128.0f);
    }
  } else if (v->bits_per_sample == 24) {
    size_t n = bytes / 3;
    out.resize(n);
    for (size_t i = 0; i < n; ++i) {
      int32_t s = static_cast<int32_t>(data[i * 3]) |
                  (static_cast<int32_t>(data[i * 3 + 1]) << 8) |
                  (static_cast<int32_t>(static_cast<int8_t>(data[i * 3 + 2])) << 16);
      out[i] = static_cast<float>(s) * (1.0f / 8388608.0f);
    }
  } else if (v->bits_per_sample == 32) {
    size_t n = bytes / 4;
    out.resize(n);
    for (size_t i = 0; i < n; ++i) {
      int32_t s = 0;
      std::memcpy(&s, data + i * 4, 4);
      out[i] = static_cast<float>(s) * (1.0f / 2147483648.0f);
    }
  } else {
    // Default 16-bit signed PCM
    size_t n = bytes / 2;
    out.resize(n);
    for (size_t i = 0; i < n; ++i) {
      int16_t s = 0;
      std::memcpy(&s, data + i * 2, 2);
      out[i] = static_cast<float>(s) * (1.0f / 32768.0f);
    }
  }
}

static void SDLCALL xa2_sdl_mixer_cb(void*, SDL_AudioStream* stream, int additional_amount, int) {
  if (additional_amount <= 0) return;
  uint32_t frames = static_cast<uint32_t>(additional_amount) / (2u * sizeof(float));
  if (frames == 0) return;
  if (frames > 4096u) frames = 4096u;

  float mix[4096 * 2];
  std::memset(mix, 0, static_cast<size_t>(frames) * 2 * sizeof(float));

  std::vector<PendingVoiceCb> cbs;
  const float master_vol = g_xa2_master_vol.load(std::memory_order_relaxed);

  {
    std::lock_guard<std::mutex> mlk(g_xa2_mixer_mtx);
    if (!g_xa2_engine_running.load(std::memory_order_relaxed)) {
      SDL_PutAudioStreamData(stream, mix, static_cast<int>(frames * 2 * sizeof(float)));
      return;
    }
    for (XA2Voice* v : g_xa2_voices) {
      if (!v || v->destroyed || v->is_master || !v->running.load(std::memory_order_relaxed)) continue;
      std::unique_lock<std::mutex> vlk(v->mtx, std::try_to_lock);
      if (!vlk.owns_lock() || v->queue.empty()) continue;

      const uint32_t ch = std::clamp<uint32_t>(v->channels, 1u, 8u);
      const float vvol = v->volume.load(std::memory_order_relaxed) * master_vol;
      const double step = (static_cast<double>(v->active_sample_rate.load(std::memory_order_relaxed)) *
                           static_cast<double>(v->freq_ratio.load(std::memory_order_relaxed))) /
                          static_cast<double>(kMixSampleRate);

      uint32_t out_i = 0;
      while (out_i < frames && !v->queue.empty()) {
        DecodedBuf& b = v->queue.front();
        if (!b.started_cb_fired) {
          b.started_cb_fired = true;
          if (v->callback) cbs.push_back({PendingVoiceCb::BufStart, v->callback, b.context});
        }
        if (b.total_frames == 0 || b.play_end <= b.play_begin) {
          if (v->callback) {
            cbs.push_back({PendingVoiceCb::BufEnd, v->callback, b.context});
            if (b.flags & 0x40u) cbs.push_back({PendingVoiceCb::StreamEnd, v->callback, nullptr});
          }
          v->queue.pop_front();
          continue;
        }

        const float* src = b.samples.data();
        double pos = b.pos;
        uint32_t limit = (b.loops_left > 0 && b.loop_end > b.loop_begin) ? b.loop_end : b.play_end;
        if (limit > b.total_frames) limit = b.total_frames;

        bool hit_end = false;
        while (out_i < frames) {
          uint32_t idx = static_cast<uint32_t>(pos);
          if (idx >= limit) {
            hit_end = true;
            break;
          }
          uint32_t idx1 = (idx + 1 < b.total_frames) ? (idx + 1) : idx;
          float frac = static_cast<float>(pos - static_cast<double>(idx));

          float out_l = 0.0f, out_r = 0.0f;
          if (ch == 1) {
            float s = (src[idx] + (src[idx1] - src[idx]) * frac) * v->ch_vol[0] * vvol;
            out_l = s * v->mat_l[0];
            out_r = s * v->mat_r[0];
          } else {
            const float* p0 = src + static_cast<size_t>(idx) * ch;
            const float* p1 = src + static_cast<size_t>(idx1) * ch;
            for (uint32_t c = 0; c < ch; ++c) {
              float s = (p0[c] + (p1[c] - p0[c]) * frac) * v->ch_vol[c] * vvol;
              out_l += s * v->mat_l[c];
              out_r += s * v->mat_r[c];
            }
          }
          mix[out_i * 2 + 0] += out_l;
          mix[out_i * 2 + 1] += out_r;
          ++out_i;
          pos += step;
        }

        double delta_frames = pos - b.pos;
        if (delta_frames > 0.0) {
          v->samples_played_f += delta_frames;
          v->samples_played = static_cast<uint64_t>(v->samples_played_f);
        }
        b.pos = pos;

        if (hit_end) {
          if (b.loops_left > 0 && b.loop_end > b.loop_begin) {
            if (b.loops_left != 255u /*XAUDIO2_LOOP_INFINITE*/) --b.loops_left;
            b.pos = static_cast<double>(b.loop_begin);
            if (v->callback) cbs.push_back({PendingVoiceCb::LoopEnd, v->callback, b.context});
          } else {
            if (v->callback) {
              cbs.push_back({PendingVoiceCb::BufEnd, v->callback, b.context});
              if (b.flags & 0x40u) cbs.push_back({PendingVoiceCb::StreamEnd, v->callback, nullptr});
            }
            v->queue.pop_front();
          }
        }
      }
    }
  }

  // Soft-clamp mixed output to [-1.0, 1.0]
  for (uint32_t i = 0; i < frames * 2; ++i) {
    mix[i] = std::clamp(mix[i], -1.0f, 1.0f);
  }
  SDL_PutAudioStreamData(stream, mix, static_cast<int>(frames * 2 * sizeof(float)));

  if (!cbs.empty()) {
    std::lock_guard<std::mutex> clk(g_xa2_cb_mtx);
    for (const auto& item : cbs) g_xa2_pending_cbs.push_back(item);
  }
}

static void* xa2_callback_pump_thread(void*) {
  (void)cpu::backend().init_thread_teb64();
  for (;;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (!g_xa2_engine_running.load(std::memory_order_relaxed)) continue;

    // Fire IXAudio2EngineCallback::OnProcessingPassStart (slot 0)
    std::vector<XA2EngineCallback*> ecbs;
    {
      std::lock_guard<std::mutex> lk(g_xa2_mixer_mtx);
      ecbs = g_xa2_engine_cbs;
    }
    for (auto* ecb : ecbs) {
      if (ecb && ecb->vtable && ecb->vtable[0]) {
        cpu::backend().call_guest64(reinterpret_cast<uint64_t>(ecb->vtable[0]),
                                    reinterpret_cast<uint64_t>(ecb));
      }
    }

    // Snapshot active voice callbacks for OnVoiceProcessingPassStart / End (slots 0 & 1)
    std::vector<XA2VoiceCallback*> vcbs;
    {
      std::lock_guard<std::mutex> lk(g_xa2_mixer_mtx);
      for (XA2Voice* v : g_xa2_voices) {
        if (v && !v->destroyed && v->callback && v->callback->vtable) {
          vcbs.push_back(v->callback);
        }
      }
    }
    for (auto* vcb : vcbs) {
      if (vcb->vtable[0]) {
        cpu::backend().call_guest64(reinterpret_cast<uint64_t>(vcb->vtable[0]),
                                    reinterpret_cast<uint64_t>(vcb), 0);
      }
    }

    // Drain voice callbacks without holding any lock!
    std::vector<PendingVoiceCb> batch;
    {
      std::lock_guard<std::mutex> lk(g_xa2_cb_mtx);
      while (!g_xa2_pending_cbs.empty()) {
        batch.push_back(g_xa2_pending_cbs.front());
        g_xa2_pending_cbs.pop_front();
      }
    }
    for (const auto& item : batch) {
      if (!item.cb || !item.cb->vtable) continue;
      // IXAudio2VoiceCallback vtable:
      // [0]=OnVoiceProcessingPassStart [1]=OnVoiceProcessingPassEnd [2]=OnStreamEnd
      // [3]=OnBufferStart [4]=OnBufferEnd [5]=OnLoopEnd [6]=OnVoiceError
      if (item.kind == PendingVoiceCb::BufStart && item.cb->vtable[3]) {
        cpu::backend().call_guest64(reinterpret_cast<uint64_t>(item.cb->vtable[3]),
                                    reinterpret_cast<uint64_t>(item.cb),
                                    reinterpret_cast<uint64_t>(item.ctx));
      } else if (item.kind == PendingVoiceCb::BufEnd && item.cb->vtable[4]) {
        cpu::backend().call_guest64(reinterpret_cast<uint64_t>(item.cb->vtable[4]),
                                    reinterpret_cast<uint64_t>(item.cb),
                                    reinterpret_cast<uint64_t>(item.ctx));
      } else if (item.kind == PendingVoiceCb::LoopEnd && item.cb->vtable[5]) {
        cpu::backend().call_guest64(reinterpret_cast<uint64_t>(item.cb->vtable[5]),
                                    reinterpret_cast<uint64_t>(item.cb),
                                    reinterpret_cast<uint64_t>(item.ctx));
      } else if (item.kind == PendingVoiceCb::StreamEnd && item.cb->vtable[2]) {
        cpu::backend().call_guest64(reinterpret_cast<uint64_t>(item.cb->vtable[2]),
                                    reinterpret_cast<uint64_t>(item.cb));
      }
    }

    for (auto* vcb : vcbs) {
      if (vcb->vtable[1]) {
        cpu::backend().call_guest64(reinterpret_cast<uint64_t>(vcb->vtable[1]),
                                    reinterpret_cast<uint64_t>(vcb));
      }
    }

    for (auto* ecb : ecbs) {
      if (ecb && ecb->vtable && ecb->vtable[1]) {
        cpu::backend().call_guest64(reinterpret_cast<uint64_t>(ecb->vtable[1]),
                                    reinterpret_cast<uint64_t>(ecb));
      }
    }
  }
  return nullptr;
}

static SDL_AudioFormat pick_sdl_format(uint16_t tag, uint16_t bits) {
  if (tag == 3 && bits == 32) return SDL_AUDIO_F32LE;
  if (bits == 8) return SDL_AUDIO_U8;
  if (bits == 32) return SDL_AUDIO_S32LE;
  return SDL_AUDIO_S16LE;
}

static void ensure_sdl_audio() {
  if (g_xa2_mixer_started.exchange(true, std::memory_order_acq_rel)) return;
  if (!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO)) {
    SDL_InitSubSystem(SDL_INIT_AUDIO);
  }
  SDL_AudioSpec spec{};
  spec.format = SDL_AUDIO_F32;
  spec.channels = 2;
  spec.freq = static_cast<int>(kMixSampleRate);
  g_xa2_sdl_stream = SDL_OpenAudioDeviceStream(
      SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, &xa2_sdl_mixer_cb, nullptr);
  if (g_xa2_sdl_stream) {
    SDL_ResumeAudioStreamDevice(g_xa2_sdl_stream);
    URN_INFO("xaudio2", "Opened persistent 48 kHz stereo float32 SDL3 mixer stream");
  } else {
    URN_WARN("xaudio2", "SDL_OpenAudioDeviceStream failed: %s", SDL_GetError());
  }
  pthread_t pt{};
  if (pthread_create(&pt, nullptr, &xa2_callback_pump_thread, nullptr) == 0) {
    pthread_detach(pt);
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
  out->InputSampleRate = v->active_sample_rate.load(std::memory_order_relaxed);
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
  float c = std::clamp(vol, 0.0f, 4.0f);
  v->volume.store(c, std::memory_order_relaxed);
  if (v->is_master && !v->is_submix) g_xa2_master_vol.store(c, std::memory_order_relaxed);
  return 0;
}
URN_MS_ABI void xv_GetVolume(XA2Voice* v, float* pVol) {
  if (pVol) *pVol = v ? v->volume.load(std::memory_order_relaxed) : 1.0f;
}
URN_MS_ABI LONG xv_SetChannelVolumes(XA2Voice* v, uint32_t ch, const float* pVols, uint32_t) {
  if (!v || !pVols) return 0;
  std::lock_guard<std::mutex> lk(v->mtx);
  for (uint32_t i = 0; i < std::min<uint32_t>(ch, 8u); ++i) {
    v->ch_vol[i] = std::clamp(pVols[i], 0.0f, 4.0f);
  }
  return 0;
}
URN_MS_ABI void xv_GetChannelVolumes(XA2Voice* v, uint32_t ch, float* pVols) {
  if (!pVols) return;
  for (uint32_t i = 0; i < ch; ++i) pVols[i] = (v && i < 8) ? v->ch_vol[i] : 1.0f;
}
URN_MS_ABI LONG xv_SetOutputMatrix(XA2Voice* v, void*, uint32_t srcCh, uint32_t dstCh,
                                   const float* pMatrix, uint32_t) {
  if (!v || !pMatrix || srcCh == 0 || dstCh == 0) return 0;
  // XAudio2 layout: pMatrix[dst * srcCh + src]
  std::lock_guard<std::mutex> lk(v->mtx);
  uint32_t nsrc = std::min<uint32_t>(srcCh, 8u);
  for (uint32_t s = 0; s < nsrc; ++s) {
    float l = pMatrix[0 * srcCh + s];
    float r = (dstCh >= 2) ? pMatrix[1 * srcCh + s] : l;
    v->mat_l[s] = std::clamp(l, 0.0f, 4.0f);
    v->mat_r[s] = std::clamp(r, 0.0f, 4.0f);
  }
  return 0;
}
URN_MS_ABI void xv_GetOutputMatrix(XA2Voice* v, void*, uint32_t srcCh, uint32_t dstCh, float* pMatrix) {
  if (!pMatrix) return;
  std::memset(pMatrix, 0, static_cast<size_t>(srcCh) * dstCh * sizeof(float));
  if (!v) return;
  uint32_t nsrc = std::min<uint32_t>(srcCh, 8u);
  for (uint32_t s = 0; s < nsrc; ++s) {
    if (dstCh >= 1) pMatrix[0 * srcCh + s] = v->mat_l[s];
    if (dstCh >= 2) pMatrix[1 * srcCh + s] = v->mat_r[s];
  }
}
URN_MS_ABI void xv_DestroyVoice(XA2Voice* v) {
  if (!v) return;
  XA2VoiceCallback* old_cb = v->callback;
  {
    std::lock_guard<std::mutex> mlk(g_xa2_mixer_mtx);
    v->destroyed = true;
    v->running.store(false, std::memory_order_release);
    g_xa2_voices.erase(std::remove(g_xa2_voices.begin(), g_xa2_voices.end(), v), g_xa2_voices.end());
  }
  if (old_cb) {
    std::lock_guard<std::mutex> clk(g_xa2_cb_mtx);
    g_xa2_pending_cbs.erase(
        std::remove_if(g_xa2_pending_cbs.begin(), g_xa2_pending_cbs.end(),
                       [old_cb](const PendingVoiceCb& item) { return item.cb == old_cb; }),
        g_xa2_pending_cbs.end());
  }
  {
    std::lock_guard<std::mutex> vlk(v->mtx);
    v->queue.clear();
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
  v->running.store(true, std::memory_order_release);
  return 0;
}
URN_MS_ABI LONG xsv_Stop(XA2Voice* v, uint32_t /*flags*/, uint32_t /*opSet*/) {
  if (!v) return static_cast<LONG>(0x80070057u);
  v->running.store(false, std::memory_order_release);
  return 0;
}
URN_MS_ABI LONG xsv_SubmitSourceBuffer(XA2Voice* v, const XA2_BUFFER* buf, const void* /*wma*/) {
  if (!v || !buf) return static_cast<LONG>(0x80070057u);
  DecodedBuf db;
  decode_voice_buffer(v, buf->pAudioData, buf->AudioBytes, db.samples);
  uint32_t ch = std::max<uint32_t>(1u, v->channels);
  db.total_frames = static_cast<uint32_t>(db.samples.size() / ch);
  db.play_begin = std::min<uint32_t>(buf->PlayBegin, db.total_frames);
  db.play_end = (buf->PlayLength > 0)
                    ? std::min<uint32_t>(db.play_begin + buf->PlayLength, db.total_frames)
                    : db.total_frames;
  db.loop_begin = std::min<uint32_t>(buf->LoopBegin, db.total_frames);
  db.loop_end = (buf->LoopLength > 0)
                    ? std::min<uint32_t>(db.loop_begin + buf->LoopLength, db.total_frames)
                    : db.play_end;
  db.loops_left = buf->LoopCount;
  db.pos = static_cast<double>(db.play_begin);
  db.context = buf->pContext;
  db.flags = buf->Flags;

  std::lock_guard<std::mutex> lk(v->mtx);
  v->queue.push_back(std::move(db));
  return 0;
}
URN_MS_ABI LONG xsv_FlushSourceBuffers(XA2Voice* v) {
  if (!v) return static_cast<LONG>(0x80070057u);
  std::vector<PendingVoiceCb> cbs;
  {
    std::lock_guard<std::mutex> lk(v->mtx);
    if (v->callback) {
      for (const auto& b : v->queue) {
        cbs.push_back({PendingVoiceCb::BufEnd, v->callback, b.context});
      }
    }
    v->queue.clear();
  }
  if (!cbs.empty()) {
    std::lock_guard<std::mutex> clk(g_xa2_cb_mtx);
    for (const auto& c : cbs) g_xa2_pending_cbs.push_back(c);
  }
  return 0;
}
URN_MS_ABI LONG xsv_Discontinuity(XA2Voice* v) {
  if (!v) return 0;
  std::lock_guard<std::mutex> lk(v->mtx);
  if (!v->queue.empty()) v->queue.back().flags |= 0x40u /*XAUDIO2_END_OF_STREAM*/;
  return 0;
}
URN_MS_ABI LONG xsv_ExitLoop(XA2Voice* v, uint32_t) {
  if (!v) return 0;
  std::lock_guard<std::mutex> lk(v->mtx);
  if (!v->queue.empty()) v->queue.front().loops_left = 0;
  return 0;
}
URN_MS_ABI void xsv_GetState(XA2Voice* v, XA2_VOICE_STATE* out, uint32_t /*flags*/) {
  if (!v || !out) return;
  std::lock_guard<std::mutex> lk(v->mtx);
  out->pCurrentBufferContext = v->queue.empty() ? nullptr : v->queue.front().context;
  out->BuffersQueued = static_cast<uint32_t>(v->queue.size());
  out->SamplesPlayed = v->samples_played;
}
URN_MS_ABI LONG xsv_SetFrequencyRatio(XA2Voice* v, float ratio, uint32_t) {
  if (!v) return static_cast<LONG>(0x80070057u);
  v->freq_ratio.store(std::clamp(ratio, 0.05f, 4.0f), std::memory_order_relaxed);
  return 0;
}
URN_MS_ABI void xsv_GetFrequencyRatio(XA2Voice* v, float* pRatio) {
  if (pRatio) *pRatio = v ? v->freq_ratio.load(std::memory_order_relaxed) : 1.0f;
}
URN_MS_ABI LONG xsv_SetSourceSampleRate(XA2Voice* v, uint32_t sr) {
  if (v && sr >= 1000 && sr <= 192000) {
    v->sample_rate = sr;
    v->active_sample_rate.store(sr, std::memory_order_relaxed);
  }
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
URN_MS_ABI void xa2_ReturnVoid(XA2Engine*) {}

URN_MS_ABI LONG xa2_StartEngine(XA2Engine*) {
  g_xa2_engine_running.store(true, std::memory_order_release);
  return 0;
}
URN_MS_ABI void xa2_StopEngine(XA2Engine*) {
  g_xa2_engine_running.store(false, std::memory_order_release);
}
URN_MS_ABI LONG xa2_CommitChanges(XA2Engine*, uint32_t /*opSet*/) {
  return 0;
}

URN_MS_ABI LONG xa2_RegisterForCallbacks(XA2Engine*, XA2EngineCallback* cb) {
  if (!cb) return static_cast<LONG>(0x80070057u);
  std::lock_guard<std::mutex> lk(g_xa2_mixer_mtx);
  if (std::find(g_xa2_engine_cbs.begin(), g_xa2_engine_cbs.end(), cb) == g_xa2_engine_cbs.end()) {
    g_xa2_engine_cbs.push_back(cb);
  }
  return 0;
}
URN_MS_ABI void xa2_UnregisterForCallbacks(XA2Engine*, XA2EngineCallback* cb) {
  std::lock_guard<std::mutex> lk(g_xa2_mixer_mtx);
  g_xa2_engine_cbs.erase(std::remove(g_xa2_engine_cbs.begin(), g_xa2_engine_cbs.end(), cb),
                         g_xa2_engine_cbs.end());
}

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
    v->channels = std::clamp<uint32_t>(fmt->nChannels, 1u, 8u);
    v->sample_rate = std::max<uint32_t>(1000u, fmt->nSamplesPerSec);
    v->active_sample_rate.store(v->sample_rate, std::memory_order_relaxed);
    v->bits_per_sample = fmt->wBitsPerSample ? fmt->wBitsPerSample : 16u;
    v->block_align = fmt->nBlockAlign;

    // WAVE_FORMAT_EXTENSIBLE (0xFFFE): read SubFormat.Data1 at offset +24
    if (v->format_tag == 0xFFFEu && fmt->cbSize >= 22) {
      uint32_t sub_d1 = 1;
      std::memcpy(&sub_d1, reinterpret_cast<const uint8_t*>(fmt) + 24, 4);
      v->format_tag = static_cast<uint16_t>(sub_d1 & 0xFFFFu);
    }
    // WAVE_FORMAT_ADPCM (2): read wSamplesPerBlock (+18), wNumCoef (+20), aCoef[] (+22)
    if (v->format_tag == 2u && fmt->cbSize >= 4) {
      const auto* raw = reinterpret_cast<const uint8_t*>(fmt);
      uint16_t spb = 0, ncoef = 0;
      std::memcpy(&spb, raw + 18, 2);
      std::memcpy(&ncoef, raw + 20, 2);
      if (spb > 0) v->adpcm_samples_per_block = spb;
      if (ncoef > 0 && ncoef <= 32 && fmt->cbSize >= 4 + ncoef * 4) {
        v->adpcm_coefs.resize(ncoef);
        std::memcpy(v->adpcm_coefs.data(), raw + 22, ncoef * sizeof(AdpcmCoefPair));
      }
    }
  }
  // Default mono -> center stereo (L=1, R=1); stereo -> L=ch0, R=ch1
  if (v->channels == 1) {
    v->mat_l[0] = 1.0f;
    v->mat_r[0] = 1.0f;
  }
  {
    std::lock_guard<std::mutex> mlk(g_xa2_mixer_mtx);
    g_xa2_voices.push_back(v);
  }
  *ppVoice = v;
  URN_TRACE("xaudio2", "CreateSourceVoice(%u Hz, %u ch, %u-bit, tag=%u, blk=%u, spb=%u) -> %p",
            v->sample_rate, v->channels, v->bits_per_sample, v->format_tag,
            v->block_align, v->adpcm_samples_per_block, static_cast<void*>(v));
  return 0;
}

URN_MS_ABI LONG xa2_CreateSubmixVoice(XA2Engine*, XA2Voice** ppVoice,
                                      uint32_t ch, uint32_t sr, uint32_t, uint32_t,
                                      const void*, const void*) {
  if (!ppVoice) return static_cast<LONG>(0x80070057u);
  auto* v = new XA2Voice();
  v->vtable = g_vt_master_voice;
  v->is_master = true;
  v->is_submix = true;
  v->channels = ch ? ch : 2;
  v->sample_rate = sr ? sr : 48000;
  v->active_sample_rate.store(v->sample_rate, std::memory_order_relaxed);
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
  v->active_sample_rate.store(v->sample_rate, std::memory_order_relaxed);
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

  void* xa2_void = ::urn::cpu::wrap_com64_slot(&xa2_ReturnVoid);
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
