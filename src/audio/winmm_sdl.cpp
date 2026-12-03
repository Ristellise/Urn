#include "win32/win32_types.hpp"
#include "win32/wow32_bridge.hpp"
#include "win32/runtime.hpp"
#include "cpu/win32_ctx.hpp"
#include "cpu/win32_thunk.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <SDL3/SDL.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace urn::win32 {

namespace {

#pragma pack(push, 1)
struct WAVEFORMATEX_MM {
  uint16_t wFormatTag;
  uint16_t nChannels;
  DWORD    nSamplesPerSec;
  DWORD    nAvgBytesPerSec;
  uint16_t nBlockAlign;
  uint16_t wBitsPerSample;
  uint16_t cbSize;
};
#pragma pack(pop)

struct WAVEHDR_MM {
  char*      lpData;
  DWORD      dwBufferLength;
  DWORD      dwBytesRecorded;
  uintptr_t  dwUser;
  DWORD      dwFlags;
  DWORD      dwLoops;
  WAVEHDR_MM* lpNext;
  uintptr_t  reserved;
};

struct MMTIME_MM {
  uint32_t wType;
  uint32_t val;
  uint32_t pad;
};

struct WaveOutDev {
  SDL_AudioStream* stream = nullptr;
  uint32_t sample_rate = 44100;
  uint16_t channels = 2;
  uint16_t bits = 16;
  uint64_t bytes_written = 0;
  uintptr_t cb = 0;
  uintptr_t inst = 0;
  DWORD cb_flags = 0;
};

struct WaveInDev {
  SDL_AudioStream* stream = nullptr;
  bool started = false;
};

SDL_AudioFormat fmt_from_wf(const WAVEFORMATEX_MM* wf) {
  if (!wf) return SDL_AUDIO_S16;
  if (wf->wFormatTag == 3 && wf->wBitsPerSample == 32) return SDL_AUDIO_F32;
  if (wf->wBitsPerSample == 8) return SDL_AUDIO_U8;
  if (wf->wBitsPerSample == 32) return SDL_AUDIO_S32;
  return SDL_AUDIO_S16;
}

// ---------------------------------------------------------------------------
// PE64 winmm.dll waveOut* (10 functions) backed by SDL3 AudioStream
// ---------------------------------------------------------------------------
URN_MS_ABI uint32_t mm_waveOutGetNumDevs() { return 1; }

URN_MS_ABI uint32_t mm_waveOutGetDevCapsA(uintptr_t, void* caps, uint32_t cb) {
  if (!caps || cb < 48) return 11;
  std::memset(caps, 0, cb);
  auto* p = static_cast<uint8_t*>(caps);
  std::strcpy(reinterpret_cast<char*>(p + 8), "Urn SDL3 WaveOut");
  uint32_t fmts = 0x000FFFFFu;
  uint16_t ch = 2;
  std::memcpy(p + 40, &fmts, 4);
  std::memcpy(p + 44, &ch, 2);
  return 0;
}

URN_MS_ABI uint32_t mm_waveOutGetDevCapsW(uintptr_t, void* caps, uint32_t cb) {
  if (!caps || cb < 80) return 11;
  std::memset(caps, 0, cb);
  auto* p = static_cast<uint8_t*>(caps);
  const char16_t nm[] = u"Urn SDL3 WaveOut";
  std::memcpy(p + 8, nm, sizeof(nm));
  uint32_t fmts = 0x000FFFFFu;
  uint16_t ch = 2;
  std::memcpy(p + 72, &fmts, 4);
  std::memcpy(p + 76, &ch, 2);
  return 0;
}

URN_MS_ABI uint32_t mm_waveOutOpen(HANDLE* phwo, uint32_t, const WAVEFORMATEX_MM* wf,
                                   uintptr_t cb, uintptr_t inst, DWORD flags) {
  if (flags & 0x0001u /*WAVE_FORMAT_QUERY*/) return 0;
  if (!phwo) return 11;
  SDL_InitSubSystem(SDL_INIT_AUDIO);
  auto* dev = new WaveOutDev{};
  dev->cb = cb; dev->inst = inst; dev->cb_flags = flags & 0x00070000u;
  if (wf) {
    dev->sample_rate = wf->nSamplesPerSec ? wf->nSamplesPerSec : 44100;
    dev->channels = wf->nChannels ? wf->nChannels : 2;
    dev->bits = wf->wBitsPerSample ? wf->wBitsPerSample : 16;
  }
  SDL_AudioSpec spec{fmt_from_wf(wf), static_cast<int>(dev->channels), static_cast<int>(dev->sample_rate)};
  dev->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
  if (dev->stream) SDL_ResumeAudioStreamDevice(dev->stream);
  *phwo = dev;
  return 0;
}

URN_MS_ABI uint32_t mm_waveOutClose(HANDLE hwo) {
  auto* dev = static_cast<WaveOutDev*>(hwo);
  if (!dev) return 5;
  if (dev->stream) SDL_DestroyAudioStream(dev->stream);
  delete dev;
  return 0;
}

URN_MS_ABI uint32_t mm_waveOutPrepareHeader(HANDLE, WAVEHDR_MM* hdr, uint32_t) {
  if (!hdr) return 11;
  hdr->dwFlags |= 0x00000002u; // WHDR_PREPARED
  return 0;
}

URN_MS_ABI uint32_t mm_waveOutUnprepareHeader(HANDLE, WAVEHDR_MM* hdr, uint32_t) {
  if (!hdr) return 11;
  hdr->dwFlags &= ~0x00000002u;
  return 0;
}

URN_MS_ABI uint32_t mm_waveOutWrite(HANDLE hwo, WAVEHDR_MM* hdr, uint32_t) {
  auto* dev = static_cast<WaveOutDev*>(hwo);
  if (!dev || !hdr) return 5;
  if (dev->stream && hdr->lpData && hdr->dwBufferLength > 0) {
    SDL_PutAudioStreamData(dev->stream, hdr->lpData, static_cast<int>(hdr->dwBufferLength));
  }
  dev->bytes_written += hdr->dwBufferLength;
  hdr->dwFlags |= 0x00000001u; // WHDR_DONE
  if (dev->cb_flags == 0x00030000u /*CALLBACK_FUNCTION*/ && dev->cb) {
    using Cb = void (URN_MS_ABI*)(HANDLE, uint32_t, uintptr_t, uintptr_t, uintptr_t);
    reinterpret_cast<Cb>(dev->cb)(hwo, 0x3BD /*WOM_DONE*/, dev->inst, reinterpret_cast<uintptr_t>(hdr), 0);
  }
  return 0;
}

URN_MS_ABI uint32_t mm_waveOutReset(HANDLE hwo) {
  auto* dev = static_cast<WaveOutDev*>(hwo);
  if (!dev) return 5;
  if (dev->stream) SDL_ClearAudioStream(dev->stream);
  return 0;
}

URN_MS_ABI uint32_t mm_waveOutGetPosition(HANDLE hwo, MMTIME_MM* mmt, uint32_t) {
  auto* dev = static_cast<WaveOutDev*>(hwo);
  if (!dev || !mmt) return 5;
  mmt->wType = 4; // TIME_BYTES
  mmt->val = static_cast<uint32_t>(dev->bytes_written);
  return 0;
}

// ---------------------------------------------------------------------------
// PE64 winmm.dll waveIn* (10 functions) backed by SDL3 AudioStream recording
// ---------------------------------------------------------------------------
URN_MS_ABI uint32_t mm_waveInGetNumDevs() { return 0; }
URN_MS_ABI uint32_t mm_waveInGetDevCapsA(uintptr_t, void*, uint32_t) { return 2; /*MMSYSERR_BADDEVICEID*/ }
URN_MS_ABI uint32_t mm_waveInGetDevCapsW(uintptr_t, void*, uint32_t) { return 2; }

URN_MS_ABI uint32_t mm_waveInOpen(HANDLE* phwi, uint32_t, const WAVEFORMATEX_MM* wf, uintptr_t, uintptr_t, DWORD flags) {
  if (flags & 0x0001u) return 0;
  if (!phwi) return 11;
  SDL_InitSubSystem(SDL_INIT_AUDIO);
  auto* dev = new WaveInDev{};
  SDL_AudioSpec spec{fmt_from_wf(wf), wf && wf->nChannels ? wf->nChannels : 1,
                     wf && wf->nSamplesPerSec ? static_cast<int>(wf->nSamplesPerSec) : 44100};
  dev->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_RECORDING, &spec, nullptr, nullptr);
  *phwi = dev;
  return 0;
}

URN_MS_ABI uint32_t mm_waveInClose(HANDLE hwi) {
  auto* dev = static_cast<WaveInDev*>(hwi);
  if (!dev) return 5;
  if (dev->stream) SDL_DestroyAudioStream(dev->stream);
  delete dev;
  return 0;
}
URN_MS_ABI uint32_t mm_waveInPrepareHeader(HANDLE, WAVEHDR_MM* h, uint32_t) { if (h) h->dwFlags |= 2; return 0; }
URN_MS_ABI uint32_t mm_waveInUnprepareHeader(HANDLE, WAVEHDR_MM* h, uint32_t) { if (h) h->dwFlags &= ~2u; return 0; }
URN_MS_ABI uint32_t mm_waveInAddBuffer(HANDLE hwi, WAVEHDR_MM* h, uint32_t) {
  auto* dev = static_cast<WaveInDev*>(hwi);
  if (dev && dev->stream && h && h->lpData && h->dwBufferLength) {
    int got = SDL_GetAudioStreamData(dev->stream, h->lpData, static_cast<int>(h->dwBufferLength));
    h->dwBytesRecorded = static_cast<DWORD>(got > 0 ? got : 0);
  }
  return 0;
}
URN_MS_ABI uint32_t mm_waveInStart(HANDLE hwi) {
  auto* dev = static_cast<WaveInDev*>(hwi);
  if (dev && dev->stream) { dev->started = true; SDL_ResumeAudioStreamDevice(dev->stream); }
  return 0;
}
URN_MS_ABI uint32_t mm_waveInReset(HANDLE hwi) {
  auto* dev = static_cast<WaveInDev*>(hwi);
  if (dev && dev->stream) { dev->started = false; SDL_ClearAudioStream(dev->stream); }
  return 0;
}

// ---------------------------------------------------------------------------
// PE32 winmm.dll multimedia timers: timeSetEvent / timeKillEvent (2 functions)
// ---------------------------------------------------------------------------
struct MmTimer32 {
  uint32_t id = 0;
  std::atomic<bool> stop{false};
  std::thread th;
};
std::mutex g_mmt_mtx;
std::unordered_map<uint32_t, MmTimer32*> g_mm_timers;
uint32_t g_next_mm_timer = 1;

uint32_t w32_timeSetEvent(const uint32_t* a, cpu::Guest32Regs*) {
  // MMRESULT timeSetEvent(UINT uDelay, UINT uResolution, LPTIMECALLBACK fptc, DWORD_PTR dwUser, UINT fuEvent)
  uint32_t delay = std::max<uint32_t>(1, a[0]);
  uint32_t cb = a[2], user = a[3], flags = a[4];
  bool periodic = (flags & 1u /*TIME_PERIODIC*/) != 0;
  bool is_event = (flags & 0x30u /*TIME_CALLBACK_EVENT_SET/PULSE*/) != 0;
  auto* t = new MmTimer32{};
  {
    std::lock_guard<std::mutex> lock(g_mmt_mtx);
    t->id = g_next_mm_timer++;
    g_mm_timers[t->id] = t;
  }
  uint32_t id = t->id;
  t->th = std::thread([t, id, delay, cb, user, periodic, is_event]() {
    struct Teb32Guard { ~Teb32Guard() { cpu::cleanup_current_thread_teb32(); } } guard;
    while (!t->stop.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(delay));
      if (t->stop.load()) break;
      if (is_event) {
        using SetEvFn = BOOL (URN_MS_ABI*)(HANDLE);
        if (auto* m = Runtime::instance().find_loaded_module("kernel32.dll")) {
          if (auto fn = reinterpret_cast<SetEvFn>(Runtime::instance().get_proc_address(m, "SetEvent", 0, false, false))) {
            fn(unwrap_h32(cb));
          }
        }
      } else if (cb) {
        uint32_t args[5] = {id, 0, user, 0, 0};
        cpu::call_guest32(cb, args, 5);
      }
      if (!periodic) break;
    }
  });
  return id;
}

uint32_t w32_timeKillEvent(const uint32_t* a, cpu::Guest32Regs*) {
  MmTimer32* t = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_mmt_mtx);
    auto it = g_mm_timers.find(a[0]);
    if (it == g_mm_timers.end()) return 11;
    t = it->second;
    g_mm_timers.erase(it);
  }
  t->stop.store(true);
  if (t->th.joinable()) t->th.detach();
  return 0;
}

} // namespace

void register_winmm_sdl(Runtime& rt) {
  rt.register_api("winmm.dll", "waveOutGetNumDevs",       reinterpret_cast<void*>(&mm_waveOutGetNumDevs));
  rt.register_api("winmm.dll", "waveOutGetDevCapsA",      reinterpret_cast<void*>(&mm_waveOutGetDevCapsA));
  rt.register_api("winmm.dll", "waveOutGetDevCapsW",      reinterpret_cast<void*>(&mm_waveOutGetDevCapsW));
  rt.register_api("winmm.dll", "waveOutOpen",             reinterpret_cast<void*>(&mm_waveOutOpen));
  rt.register_api("winmm.dll", "waveOutClose",            reinterpret_cast<void*>(&mm_waveOutClose));
  rt.register_api("winmm.dll", "waveOutPrepareHeader",    reinterpret_cast<void*>(&mm_waveOutPrepareHeader));
  rt.register_api("winmm.dll", "waveOutUnprepareHeader",  reinterpret_cast<void*>(&mm_waveOutUnprepareHeader));
  rt.register_api("winmm.dll", "waveOutWrite",            reinterpret_cast<void*>(&mm_waveOutWrite));
  rt.register_api("winmm.dll", "waveOutReset",            reinterpret_cast<void*>(&mm_waveOutReset));
  rt.register_api("winmm.dll", "waveOutGetPosition",      reinterpret_cast<void*>(&mm_waveOutGetPosition));
  rt.register_api("winmm.dll", "waveInGetNumDevs",        reinterpret_cast<void*>(&mm_waveInGetNumDevs));
  rt.register_api("winmm.dll", "waveInGetDevCapsA",       reinterpret_cast<void*>(&mm_waveInGetDevCapsA));
  rt.register_api("winmm.dll", "waveInGetDevCapsW",       reinterpret_cast<void*>(&mm_waveInGetDevCapsW));
  rt.register_api("winmm.dll", "waveInOpen",              reinterpret_cast<void*>(&mm_waveInOpen));
  rt.register_api("winmm.dll", "waveInClose",             reinterpret_cast<void*>(&mm_waveInClose));
  rt.register_api("winmm.dll", "waveInPrepareHeader",     reinterpret_cast<void*>(&mm_waveInPrepareHeader));
  rt.register_api("winmm.dll", "waveInUnprepareHeader",   reinterpret_cast<void*>(&mm_waveInUnprepareHeader));
  rt.register_api("winmm.dll", "waveInAddBuffer",         reinterpret_cast<void*>(&mm_waveInAddBuffer));
  rt.register_api("winmm.dll", "waveInStart",             reinterpret_cast<void*>(&mm_waveInStart));
  rt.register_api("winmm.dll", "waveInReset",             reinterpret_cast<void*>(&mm_waveInReset));
}

void register_wow32_winmm_extra() {
  reg32_custom("winmm.dll", "timeSetEvent",  5, w32_timeSetEvent);
  reg32_custom("winmm.dll", "timeKillEvent", 1, w32_timeKillEvent);
}

} // namespace urn::win32
