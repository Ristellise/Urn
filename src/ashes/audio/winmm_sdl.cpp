#include "runtime/win32_types.hpp"
#include "omg64/bridge.hpp"
#include "omg64/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/win32_ctx.hpp"
#include "cpu/win32_thunk.hpp"
#include "ashes/kernel/object_table.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"
#include "common/win_clock.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <sys/prctl.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

int get_fd_for_file_handle(HANDLE h);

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

struct WAVEHDR32_MM {
  uint32_t lpData;
  uint32_t dwBufferLength;
  uint32_t dwBytesRecorded;
  uint32_t dwUser;
  uint32_t dwFlags;
  uint32_t dwLoops;
  uint32_t lpNext;
  uint32_t reserved;
};
static_assert(sizeof(WAVEHDR32_MM) == 32);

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
  bool is32 = false;
  bool paused = false;
};

std::mutex g_wo_mtx;
SDL_AudioDeviceID g_wo_sdl_dev = 0;
std::unordered_map<uint32_t, WaveOutDev*> g_wo_devs;
std::atomic<uint32_t> g_next_wo_id{0x04D60001u};

WaveOutDev* lookup_wo(uint32_t id) {
  std::lock_guard<std::mutex> lk(g_wo_mtx);
  auto it = g_wo_devs.find(id);
  return (it != g_wo_devs.end()) ? it->second : nullptr;
}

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

URN_MS_ABI uint32_t mm_waveOutGetDevCapsA(HANDLE, void* caps, uint32_t cb) {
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

URN_MS_ABI uint32_t mm_waveOutGetDevCapsW(HANDLE, void* caps, uint32_t cb) {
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

uint32_t waveout_open_core(uint32_t* out_id, const WAVEFORMATEX_MM* wf,
                           uintptr_t cb, uintptr_t inst, DWORD flags, bool is32) {
  if (flags & 0x0001u /*WAVE_FORMAT_QUERY*/) return 0;
  if (!out_id) return 11;
  auto* dev = new WaveOutDev{};
  dev->cb = cb; dev->inst = inst; dev->cb_flags = flags & 0x00070000u; dev->is32 = is32;
  if (wf) {
    dev->sample_rate = wf->nSamplesPerSec ? wf->nSamplesPerSec : 44100;
    dev->channels = wf->nChannels ? wf->nChannels : 2;
    dev->bits = wf->wBitsPerSample ? wf->wBitsPerSample : 16;
  }
  SDL_AudioSpec src_spec{fmt_from_wf(wf), static_cast<int>(dev->channels), static_cast<int>(dev->sample_rate)};
  SDL_AudioSpec dst_spec{SDL_AUDIO_S16, 2, 48000};
  uint32_t id = g_next_wo_id.fetch_add(1);
  {
    std::lock_guard<std::mutex> lk(g_wo_mtx);
    if (g_wo_sdl_dev == 0) {
      if (!SDL_WasInit(SDL_INIT_AUDIO)) SDL_InitSubSystem(SDL_INIT_AUDIO);
      g_wo_sdl_dev = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &dst_spec);
      if (g_wo_sdl_dev != 0) SDL_ResumeAudioDevice(g_wo_sdl_dev);
    }
    if (g_wo_sdl_dev != 0) {
      dev->stream = SDL_CreateAudioStream(&src_spec, &dst_spec);
      if (dev->stream && !SDL_BindAudioStream(g_wo_sdl_dev, dev->stream)) {
        SDL_DestroyAudioStream(dev->stream);
        dev->stream = nullptr;
      }
    }
    g_wo_devs[id] = dev;
  }
  *out_id = id;
  if (dev->cb_flags == 0x00050000u /*CALLBACK_EVENT*/ && dev->cb) {
    HANDLE evh = is32 ? unwrap_h32(static_cast<uint32_t>(dev->cb)) : reinterpret_cast<HANDLE>(dev->cb);
    kernel::set_event(evh);
  }
  return 0;
}

URN_MS_ABI uint32_t mm_waveOutOpen(HANDLE* phwo, uint32_t, const WAVEFORMATEX_MM* wf,
                                   HANDLE cb, HANDLE inst, DWORD flags) {
  uint32_t id = 0;
  uint32_t rc = waveout_open_core(phwo ? &id : nullptr, wf,
                                  reinterpret_cast<uintptr_t>(cb),
                                  reinterpret_cast<uintptr_t>(inst),
                                  flags, Runtime::instance().is_32bit_process());
  if (rc == 0 && phwo && !(flags & 0x0001u)) {
    *phwo = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(id));
  }
  return rc;
}

URN_MS_ABI uint32_t mm_waveOutClose(HANDLE hwo) {
  uint32_t id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hwo));
  WaveOutDev* dev = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_wo_mtx);
    auto it = g_wo_devs.find(id);
    if (it != g_wo_devs.end()) {
      dev = it->second;
      g_wo_devs.erase(it);
      if (dev->stream) {
        SDL_UnbindAudioStream(dev->stream);
        SDL_DestroyAudioStream(dev->stream);
        dev->stream = nullptr;
      }
    }
  }
  if (!dev) return 5;
  delete dev;
  return 0;
}

URN_MS_ABI uint32_t mm_waveOutPause(HANDLE hwo) {
  auto* dev = lookup_wo(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hwo)));
  if (!dev) return 5;
  dev->paused = true;
  return 0;
}

URN_MS_ABI uint32_t mm_waveOutRestart(HANDLE hwo) {
  auto* dev = lookup_wo(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hwo)));
  if (!dev) return 5;
  dev->paused = false;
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
  uint32_t id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hwo));
  auto* dev = lookup_wo(id);
  if (!dev || !hdr) return 5;
  if (dev->stream && hdr->lpData && hdr->dwBufferLength > 0) {
    SDL_PutAudioStreamData(dev->stream, hdr->lpData, static_cast<int>(hdr->dwBufferLength));
  }
  dev->bytes_written += hdr->dwBufferLength;
  hdr->dwFlags |= 0x00000001u; // WHDR_DONE
  if (dev->cb_flags == 0x00030000u /*CALLBACK_FUNCTION*/ && dev->cb) {
    cpu::backend().call_guest64(
        static_cast<uint64_t>(dev->cb),
        reinterpret_cast<uint64_t>(hwo),
        0x3BDULL /*WOM_DONE*/,
        static_cast<uint64_t>(dev->inst),
        reinterpret_cast<uint64_t>(hdr),
        0ULL);
  } else if (dev->cb_flags == 0x00050000u /*CALLBACK_EVENT*/ && dev->cb) {
    kernel::set_event(reinterpret_cast<HANDLE>(dev->cb));
  }
  return 0;
}

URN_MS_ABI uint32_t mm_waveOutReset(HANDLE hwo) {
  auto* dev = lookup_wo(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hwo)));
  if (!dev) return 5;
  if (dev->stream) SDL_ClearAudioStream(dev->stream);
  return 0;
}

URN_MS_ABI uint32_t mm_waveOutGetPosition(HANDLE hwo, MMTIME_MM* mmt, uint32_t) {
  auto* dev = lookup_wo(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hwo)));
  if (!dev || !mmt) return 5;
  mmt->wType = 4; // TIME_BYTES
  mmt->val = static_cast<uint32_t>(dev->bytes_written);
  return 0;
}

uint32_t w32_waveOutPrepareHeader(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 11;
  static_cast<WAVEHDR32_MM*>(p32(a[1]))->dwFlags |= 0x00000002u;
  return 0;
}
uint32_t w32_waveOutUnprepareHeader(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 11;
  static_cast<WAVEHDR32_MM*>(p32(a[1]))->dwFlags &= ~0x00000002u;
  return 0;
}
uint32_t w32_waveOutWrite(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = lookup_wo(a[0]);
  if (!dev || !a[1]) return 5;
  auto* hdr = static_cast<WAVEHDR32_MM*>(p32(a[1]));
  if (dev->stream && hdr->lpData && hdr->dwBufferLength > 0) {
    SDL_PutAudioStreamData(dev->stream, p32(hdr->lpData), static_cast<int>(hdr->dwBufferLength));
  }
  dev->bytes_written += hdr->dwBufferLength;
  hdr->dwFlags |= 0x00000001u; // WHDR_DONE
  if (dev->cb_flags == 0x00030000u /*CALLBACK_FUNCTION*/ && dev->cb) {
    uint32_t cb_args[5] = {a[0], 0x3BDu /*WOM_DONE*/, static_cast<uint32_t>(dev->inst), a[1], 0u};
    cpu::backend().call_guest32(static_cast<uint32_t>(dev->cb), cb_args, 5);
  } else if (dev->cb_flags == 0x00050000u /*CALLBACK_EVENT*/ && dev->cb) {
    kernel::set_event(unwrap_h32(static_cast<uint32_t>(dev->cb)));
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Unified winmm.dll waveIn* (10 functions) backed by SDL3 AudioStream recording
// ---------------------------------------------------------------------------
std::mutex g_wi_mtx;
std::unordered_map<uint32_t, WaveInDev*> g_wi_devs;
std::atomic<uint32_t> g_next_wi_id{0x77100001u};

WaveInDev* lookup_wi(uint32_t id) {
  std::lock_guard<std::mutex> lk(g_wi_mtx);
  auto it = g_wi_devs.find(id);
  return (it != g_wi_devs.end()) ? it->second : nullptr;
}

URN_MS_ABI uint32_t mm_waveInGetNumDevs() { return 0; }
URN_MS_ABI uint32_t mm_waveInGetDevCapsA(HANDLE, void*, uint32_t) { return 2; /*MMSYSERR_BADDEVICEID*/ }
URN_MS_ABI uint32_t mm_waveInGetDevCapsW(HANDLE, void*, uint32_t) { return 2; }

uint32_t wavein_open_core(uint32_t* out_id, const WAVEFORMATEX_MM* wf, DWORD flags) {
  if (flags & 0x0001u) return 0;
  if (!out_id) return 11;
  SDL_InitSubSystem(SDL_INIT_AUDIO);
  auto* dev = new WaveInDev{};
  SDL_AudioSpec spec{fmt_from_wf(wf), wf && wf->nChannels ? wf->nChannels : 1,
                     wf && wf->nSamplesPerSec ? static_cast<int>(wf->nSamplesPerSec) : 44100};
  dev->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_RECORDING, &spec, nullptr, nullptr);
  uint32_t id = g_next_wi_id.fetch_add(1, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> lk(g_wi_mtx);
    g_wi_devs[id] = dev;
  }
  *out_id = id;
  return 0;
}

URN_MS_ABI uint32_t mm_waveInOpen(HANDLE* phwi, uint32_t, const WAVEFORMATEX_MM* wf, HANDLE, HANDLE, DWORD flags) {
  uint32_t id = 0;
  uint32_t rc = wavein_open_core(phwi ? &id : nullptr, wf, flags);
  if (rc == 0 && phwi && !(flags & 0x0001u)) *phwi = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(id));
  return rc;
}

URN_MS_ABI uint32_t mm_waveInClose(HANDLE hwi) {
  uint32_t id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hwi));
  WaveInDev* dev = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_wi_mtx);
    auto it = g_wi_devs.find(id);
    if (it != g_wi_devs.end()) { dev = it->second; g_wi_devs.erase(it); }
  }
  if (!dev) return 5;
  if (dev->stream) SDL_DestroyAudioStream(dev->stream);
  delete dev;
  return 0;
}
URN_MS_ABI uint32_t mm_waveInPrepareHeader(HANDLE, WAVEHDR_MM* h, uint32_t) { if (h) h->dwFlags |= 2; return 0; }
URN_MS_ABI uint32_t mm_waveInUnprepareHeader(HANDLE, WAVEHDR_MM* h, uint32_t) { if (h) h->dwFlags &= ~2u; return 0; }
URN_MS_ABI uint32_t mm_waveInAddBuffer(HANDLE hwi, WAVEHDR_MM* h, uint32_t) {
  auto* dev = lookup_wi(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hwi)));
  if (dev && dev->stream && h && h->lpData && h->dwBufferLength) {
    int got = SDL_GetAudioStreamData(dev->stream, h->lpData, static_cast<int>(h->dwBufferLength));
    h->dwBytesRecorded = static_cast<DWORD>(got > 0 ? got : 0);
  }
  return 0;
}
uint32_t w32_waveInPrepareHeader(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) static_cast<WAVEHDR32_MM*>(p32(a[1]))->dwFlags |= 2u;
  return 0;
}
uint32_t w32_waveInUnprepareHeader(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) static_cast<WAVEHDR32_MM*>(p32(a[1]))->dwFlags &= ~2u;
  return 0;
}
uint32_t w32_waveInAddBuffer(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = lookup_wi(a[0]);
  auto* h = a[1] ? static_cast<WAVEHDR32_MM*>(p32(a[1])) : nullptr;
  if (dev && dev->stream && h && h->lpData && h->dwBufferLength) {
    int got = SDL_GetAudioStreamData(dev->stream, p32(h->lpData), static_cast<int>(h->dwBufferLength));
    h->dwBytesRecorded = static_cast<DWORD>(got > 0 ? got : 0);
  }
  return 0;
}
URN_MS_ABI uint32_t mm_waveInStart(HANDLE hwi) {
  auto* dev = lookup_wi(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hwi)));
  if (dev && dev->stream) { dev->started = true; SDL_ResumeAudioStreamDevice(dev->stream); }
  return 0;
}
URN_MS_ABI uint32_t mm_waveInReset(HANDLE hwi) {
  auto* dev = lookup_wi(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hwi)));
  if (dev && dev->stream) { dev->started = false; SDL_ClearAudioStream(dev->stream); }
  return 0;
}

// ---------------------------------------------------------------------------
// Unified PE64/PE32 winmm.dll multimedia timers: timeSetEvent / timeKillEvent
// Uses a single persistent multimedia timer worker thread (matching Windows
// winmm semantics and avoiding per-frame thread/TEB/stack creation storms).
// ---------------------------------------------------------------------------
struct MmTimerEntry {
  uint32_t  id = 0;
  uint32_t  delay_ms = 1;
  uintptr_t cb = 0;
  uintptr_t user = 0;
  bool      periodic = false;
  bool      is_event = false;
  bool      is32 = false;
  std::chrono::steady_clock::time_point next_fire{};
};

std::mutex g_mmt_mtx;
std::condition_variable g_mmt_cv;
std::unordered_map<uint32_t, MmTimerEntry> g_mm_timers;
uint32_t g_next_mm_timer = 1;
bool g_mmt_started = false;

void mmt_worker_loop() {
  urn::ensure_low_timerslack();
  bool teb64_inited = false;
  bool teb32_inited = false;
  while (true) {
    std::vector<MmTimerEntry> due;
    {
      std::unique_lock<std::mutex> lock(g_mmt_mtx);
      if (g_mm_timers.empty()) {
        g_mmt_cv.wait(lock, [] { return !g_mm_timers.empty(); });
      }
      auto now = std::chrono::steady_clock::now();
      auto earliest = std::chrono::steady_clock::time_point::max();
      for (auto it = g_mm_timers.begin(); it != g_mm_timers.end();) {
        if (it->second.next_fire <= now) {
          due.push_back(it->second);
          if (it->second.periodic) {
            auto step = std::chrono::milliseconds(it->second.delay_ms);
            it->second.next_fire += step;
            if (it->second.next_fire + step <= now) {
              it->second.next_fire = now + step;
            }
            if (it->second.next_fire < earliest) earliest = it->second.next_fire;
            ++it;
          } else {
            it = g_mm_timers.erase(it);
          }
        } else {
          if (it->second.next_fire < earliest) earliest = it->second.next_fire;
          ++it;
        }
      }
      if (due.empty()) {
        if (earliest != std::chrono::steady_clock::time_point::max()) {
          g_mmt_cv.wait_until(lock, earliest);
        }
        continue;
      }
    }
    for (const auto& t : due) {
      if (t.is_event) {
        HANDLE evh = t.is32 ? unwrap_h32(static_cast<uint32_t>(t.cb)) : reinterpret_cast<HANDLE>(t.cb);
        kernel::set_event(evh);
      } else if (t.cb) {
        if (!teb64_inited) {
          (void)cpu::backend().init_thread_teb64();
          teb64_inited = true;
        }
        if (t.is32) {
          if (!teb32_inited) {
            (void)cpu::backend().init_thread_teb32();
            teb32_inited = true;
          }
          uint32_t args[5] = {t.id, 0, static_cast<uint32_t>(t.user), 0, 0};
          cpu::call_guest32(static_cast<uint32_t>(t.cb), args, 5);
        } else {
          cpu::backend().call_guest64(static_cast<uint64_t>(t.cb), t.id, 0,
                                      static_cast<uint64_t>(t.user), 0, 0);
        }
      }
    }
  }
}

URN_MS_ABI uint32_t mm_timeSetEvent(uint32_t delay_ms, uint32_t /*res*/, void* cb,
                                    HANDLE user, uint32_t flags) {
  if (!cb) return 0;
  uint32_t delay = std::max<uint32_t>(1, delay_ms);
  MmTimerEntry e{};
  e.delay_ms  = delay;
  e.cb        = reinterpret_cast<uintptr_t>(cb);
  e.user      = reinterpret_cast<uintptr_t>(user);
  e.periodic  = (flags & 1u /*TIME_PERIODIC*/) != 0;
  e.is_event  = (flags & 0x30u /*TIME_CALLBACK_EVENT_SET/PULSE*/) != 0;
  e.is32      = Runtime::instance().is_32bit_process();
  e.next_fire = std::chrono::steady_clock::now() + std::chrono::milliseconds(delay);
  uint32_t id = 0;
  {
    std::lock_guard<std::mutex> lock(g_mmt_mtx);
    id = g_next_mm_timer++;
    if (id == 0) id = g_next_mm_timer++;
    e.id = id;
    g_mm_timers[id] = e;
    if (!g_mmt_started) {
      g_mmt_started = true;
      std::thread(mmt_worker_loop).detach();
    }
  }
  g_mmt_cv.notify_one();
  return id;
}

URN_MS_ABI uint32_t mm_timeKillEvent(uint32_t id) {
  std::lock_guard<std::mutex> lock(g_mmt_mtx);
  return g_mm_timers.erase(id) ? 0u : 11u;
}

// ---------------------------------------------------------------------------
// PE32 winmm.dll mmio* (file & FOURCC_MEM WAV I/O) + joy* (SDL3 Gamepad)
// ---------------------------------------------------------------------------
struct MmioObj32 {
  int fd = -1;
  const uint8_t* mem_ptr = nullptr;
  size_t mem_len = 0;
  size_t mem_pos = 0;
  uint32_t io_proc = 0;     // Guest 32-bit stdcall LPMMIOPROC
  uint32_t info32_copy = 0; // Persistent <2GB copy of 72-byte 32-bit MMIOINFO for io_proc
  uint32_t owned_h32 = 0;   // Pre-opened Win32 HANDLE passed via adwInfo[0]; closed by mmioClose unless MMIO_FHOPEN
  uint64_t io_proc64 = 0;   // Guest 64-bit LPMMIOPROC
  uint8_t* info64_copy = nullptr; // Persistent copy of 100-byte packed-1 64-bit MMIOINFO
  HANDLE   owned_h64 = nullptr;
  ~MmioObj32() {
    if (fd >= 0) ::close(fd);
    if (info32_copy) low32_free(p32(info32_copy));
    if (info64_copy) std::free(info64_copy);
  }
};
std::mutex g_mmio_mtx;
std::unordered_map<uint32_t, MmioObj32*> g_mmio_objs;
std::atomic<uint32_t> g_next_mmio{0x04D40001u};

uint32_t w32_mmioOpenW(const uint32_t* a, cpu::Guest32Regs*) {
  // HMMIO mmioOpenW(LPWSTR pszFileName, LPMMIOINFO pmmioinfo, DWORD fdwOpen)
  // 32-bit MMIOINFO (72B): +0 dwFlags, +4 fccIOProc, +8 pIOProc, +12 wErrorRet,
  // +20 cchBuffer, +24 pchBuffer, +48 adwInfo[0..2], +68 hmmio.
  uint32_t fname32 = a[0], info32 = a[1], fdw = a[2];
  if (info32) {
    // Clear wErrorRet at offset +12 (NOT +48, which is adwInfo[0]!)
    *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(p32(info32)) + 12) = 0;
  }
  if (info32) {
    const auto* inf = static_cast<const uint8_t*>(p32(info32));
    uint32_t io_proc = 0, cch = 0, pch = 0, adw0 = 0;
    std::memcpy(&io_proc, inf + 8,  4);
    std::memcpy(&cch,     inf + 20, 4);
    std::memcpy(&pch,     inf + 24, 4);
    std::memcpy(&adw0,    inf + 48, 4);

    // 1. Custom guest LPMMIOPROC callback (e.g. RGSS3 / encrypted archive streams)
    if (io_proc != 0) {
      void* copy = low32_calloc(1, 72);
      if (!copy) return 0;
      std::memcpy(copy, inf, 72);
      uint32_t h = g_next_mmio.fetch_add(1);
      auto* cp = static_cast<uint8_t*>(copy);
      std::memcpy(cp + 0,  &fdw, 4);
      std::memcpy(cp + 68, &h,   4);
      uint32_t copy32 = to32(copy);
      uint32_t cb_args[4] = {copy32, 3u /*MMIOM_OPEN*/, fname32, 0u};
      uint32_t rc = cpu::backend().call_guest32(io_proc, cb_args, 4);
      if (rc != 0) {
        *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(p32(info32)) + 12) = rc;
        low32_free(copy);
        return 0;
      }
      auto* m = new MmioObj32{};
      m->io_proc = io_proc;
      m->info32_copy = copy32;
      std::lock_guard<std::mutex> lock(g_mmio_mtx);
      g_mmio_objs[h] = m;
      return h;
    }

    if (!fname32) {
      // 2. Memory MMIO (`FOURCC_MEM`, pchBuffer != NULL)
      if (pch != 0) {
        auto* m = new MmioObj32{};
        m->mem_ptr = static_cast<const uint8_t*>(p32(pch));
        m->mem_len = cch;
        uint32_t h = g_next_mmio.fetch_add(1);
        std::lock_guard<std::mutex> lock(g_mmio_mtx);
        g_mmio_objs[h] = m;
        return h;
      }
      // 3. Pre-opened Win32 file HANDLE in adwInfo[0] (`FOURCC_DOS` / CreateFileW)
      if (adw0 != 0) {
        int src_fd = get_fd_for_file_handle(unwrap_h32(adw0));
        if (src_fd >= 0) {
          int dup_fd = ::dup(src_fd);
          if (dup_fd >= 0) {
            auto* m = new MmioObj32{};
            m->fd = dup_fd;
            m->owned_h32 = adw0;
            uint32_t h = g_next_mmio.fetch_add(1);
            std::lock_guard<std::mutex> lock(g_mmio_mtx);
            g_mmio_objs[h] = m;
            return h;
          }
        }
      }
      return 0;
    }
  }
  if (!fname32) return 0;
  const auto* ws = static_cast<LPCWSTR>(p32(fname32));
  std::string upath = utf::wstr_to_utf8(ws);
  auto hp = Runtime::instance().vfs.to_host_path(upath, (fdw & 0x1003u) != 0);
  int flags = ((fdw & 3u) == 1u) ? (O_WRONLY | O_CREAT) : ((fdw & 3u) == 2u) ? (O_RDWR | O_CREAT) : O_RDONLY;
  if (fdw & 0x1000u /*MMIO_CREATE*/) flags = O_RDWR | O_CREAT | O_TRUNC;
  int fd = ::open(hp.c_str(), flags, 0644);
  if (fd < 0) {
    if (info32) *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(p32(info32)) + 12) = 257u; // MMIOERR_FILENOTFOUND
    return 0;
  }
  if (fdw & 0x4000u /*MMIO_EXIST*/) { ::close(fd); return 1; }
  auto* m = new MmioObj32{};
  m->fd = fd;
  uint32_t h = g_next_mmio.fetch_add(1);
  std::lock_guard<std::mutex> lock(g_mmio_mtx);
  g_mmio_objs[h] = m;
  return h;
}

uint32_t w32_mmioOpenA(const uint32_t* a, cpu::Guest32Regs* r) {
  if (!a[0]) return w32_mmioOpenW(a, r);
  std::u16string w = utf::ansi_to_utf16(static_cast<const char*>(p32(a[0])));
  void* mem = low32_malloc((w.size() + 1) * 2);
  if (!mem) return 0;
  std::memcpy(mem, w.data(), (w.size() + 1) * 2);
  uint32_t wa[3] = {to32(mem), a[1], a[2]};
  uint32_t h = w32_mmioOpenW(wa, r);
  low32_free(mem);
  return h;
}

uint32_t w32_mmioClose(const uint32_t* a, cpu::Guest32Regs*) {
  MmioObj32* m = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_mmio_mtx);
    auto it = g_mmio_objs.find(a[0]);
    if (it != g_mmio_objs.end()) { m = it->second; g_mmio_objs.erase(it); }
  }
  if (m && m->io_proc && m->info32_copy) {
    uint32_t cb_args[4] = {m->info32_copy, 4u /*MMIOM_CLOSE*/, a[1], 0u};
    cpu::backend().call_guest32(m->io_proc, cb_args, 4);
  }
  // Per Win32 MMIO semantics, mmioClose closes a pre-opened adwInfo[0] HANDLE unless MMIO_FHOPEN (0x0010) is set.
  if (m && m->owned_h32 != 0 && (a[1] & 0x0010u /*MMIO_FHOPEN*/) == 0) {
    HANDLE h = unwrap_h32(m->owned_h32);
    release_h32(m->owned_h32);
    using CloseFn = BOOL (URN_MS_ABI *)(HANDLE);
    if (auto fn = reinterpret_cast<CloseFn>(Runtime::instance().get_host_proc_address("kernel32.dll", "CloseHandle"))) {
      fn(h);
    }
  }
  delete m;
  return 0;
}

uint32_t w32_mmioRead(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t io_proc = 0, info32_copy = 0;
  {
    std::lock_guard<std::mutex> lock(g_mmio_mtx);
    auto it = g_mmio_objs.find(a[0]);
    if (it == g_mmio_objs.end() || !a[1]) return 0xFFFFFFFFu;
    MmioObj32* m = it->second;
    if (m->io_proc) {
      io_proc = m->io_proc;
      info32_copy = m->info32_copy;
    } else {
      size_t want = a[2];
      if (m->mem_ptr) {
        size_t avail = (m->mem_pos < m->mem_len) ? (m->mem_len - m->mem_pos) : 0;
        size_t n = std::min(want, avail);
        if (n > 0) std::memcpy(p32(a[1]), m->mem_ptr + m->mem_pos, n);
        m->mem_pos += n;
        return static_cast<uint32_t>(n);
      }
      ssize_t r = ::read(m->fd, p32(a[1]), want);
      return (r < 0) ? 0xFFFFFFFFu : static_cast<uint32_t>(r);
    }
  }
  uint32_t cb_args[4] = {info32_copy, 0u /*MMIOM_READ*/, a[1], a[2]};
  return cpu::backend().call_guest32(io_proc, cb_args, 4);
}

uint32_t w32_mmioSeek(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t io_proc = 0, info32_copy = 0;
  {
    std::lock_guard<std::mutex> lock(g_mmio_mtx);
    auto it = g_mmio_objs.find(a[0]);
    if (it == g_mmio_objs.end()) return 0xFFFFFFFFu;
    MmioObj32* m = it->second;
    if (m->io_proc) {
      io_proc = m->io_proc;
      info32_copy = m->info32_copy;
    } else {
      int32_t off = static_cast<int32_t>(a[1]);
      int origin  = static_cast<int32_t>(a[2]);
      if (m->mem_ptr) {
        int64_t base = (origin == 1) ? static_cast<int64_t>(m->mem_pos)
                     : (origin == 2) ? static_cast<int64_t>(m->mem_len) : 0;
        int64_t np = std::clamp<int64_t>(base + off, 0, static_cast<int64_t>(m->mem_len));
        m->mem_pos = static_cast<size_t>(np);
        return static_cast<uint32_t>(m->mem_pos);
      }
      int wh = (origin == 1) ? SEEK_CUR : (origin == 2) ? SEEK_END : SEEK_SET;
      off_t pos = ::lseek(m->fd, off, wh);
      return (pos < 0) ? 0xFFFFFFFFu : static_cast<uint32_t>(pos);
    }
  }
  uint32_t cb_args[4] = {info32_copy, 2u /*MMIOM_SEEK*/, a[1], a[2]};
  return cpu::backend().call_guest32(io_proc, cb_args, 4);
}

SDL_Gamepad* open_joy_gamepad(uint32_t joy_id) {
  SDL_InitSubSystem(SDL_INIT_GAMEPAD);
  int count = 0;
  SDL_JoystickID* ids = SDL_GetGamepads(&count);
  SDL_Gamepad* gp = nullptr;
  if (ids && static_cast<int>(joy_id) < count) {
    gp = SDL_OpenGamepad(ids[joy_id]);
  }
  if (ids) SDL_free(ids);
  return gp;
}

URN_MS_ABI uint32_t mm_joyGetNumDevs() { return 16u; }

URN_MS_ABI uint32_t mm_joyGetDevCapsW(uint32_t joy_id, void* pjc, uint32_t cbjc) {
  if (!pjc || cbjc < 728) return 165u;
  SDL_Gamepad* gp = open_joy_gamepad(joy_id);
  if (!gp) return 167u; // JOYERR_UNPLUGGED
  auto* p = static_cast<uint8_t*>(pjc);
  std::memset(p, 0, 728);
  const char16_t nm[] = u"SDL3 Gamepad";
  std::memcpy(p + 4, nm, sizeof(nm));
  uint32_t umax = 65535u, nbtn = 16u, max_ax = 6u, n_ax = 4u, max_btn = 32u, caps = 16u /*JOYCAPS_HASPOV*/;
  std::memcpy(p + 72,  &umax,   4); // wXmax
  std::memcpy(p + 80,  &umax,   4); // wYmax
  std::memcpy(p + 88,  &umax,   4); // wZmax
  std::memcpy(p + 92,  &nbtn,   4); // wNumButtons
  std::memcpy(p + 128, &caps,   4); // wCaps
  std::memcpy(p + 132, &max_ax, 4); // wMaxAxes
  std::memcpy(p + 136, &n_ax,   4); // wNumAxes
  std::memcpy(p + 140, &max_btn,4); // wMaxButtons
  SDL_CloseGamepad(gp);
  return 0;
}

URN_MS_ABI uint32_t mm_joyGetDevCapsA(uint32_t joy_id, void* pjc, uint32_t cbjc) {
  if (!pjc || cbjc < 404) return 165u;
  SDL_Gamepad* gp = open_joy_gamepad(joy_id);
  if (!gp) return 167u;
  auto* p = static_cast<uint8_t*>(pjc);
  std::memset(p, 0, 404);
  std::memcpy(p + 4, "SDL3 Gamepad", 13);
  uint32_t umax = 65535u, nbtn = 16u, max_ax = 6u, n_ax = 4u, max_btn = 32u, caps = 16u;
  std::memcpy(p + 40,  &umax,   4);
  std::memcpy(p + 48,  &umax,   4);
  std::memcpy(p + 56,  &umax,   4);
  std::memcpy(p + 60,  &nbtn,   4);
  std::memcpy(p + 96,  &caps,   4);
  std::memcpy(p + 100, &max_ax, 4);
  std::memcpy(p + 104, &n_ax,   4);
  std::memcpy(p + 108, &max_btn,4);
  SDL_CloseGamepad(gp);
  return 0;
}

URN_MS_ABI uint32_t mm_joyGetPosEx(uint32_t joy_id, void* pji) {
  if (!pji) return 165u;
  SDL_Gamepad* gp = open_joy_gamepad(joy_id);
  if (!gp) return 167u; // JOYERR_UNPLUGGED
  auto* j = static_cast<uint32_t*>(pji);
  auto norm_ax = [](Sint16 v) -> uint32_t {
    return static_cast<uint32_t>(std::clamp<int32_t>(static_cast<int32_t>(v) + 32768, 0, 65535));
  };
  j[2] = norm_ax(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX));
  j[3] = norm_ax(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY));
  j[4] = 32768u;
  j[5] = norm_ax(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTX));
  j[6] = norm_ax(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTY));
  j[7] = 0;
  uint32_t btns = 0;
  const SDL_GamepadButton map[10] = {
    SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_WEST, SDL_GAMEPAD_BUTTON_NORTH,
    SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER,
    SDL_GAMEPAD_BUTTON_BACK, SDL_GAMEPAD_BUTTON_START,
    SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK,
  };
  for (int i = 0; i < 10; ++i) {
    if (SDL_GetGamepadButton(gp, map[i])) btns |= (1u << i);
  }
  j[8] = btns;
  j[9] = static_cast<uint32_t>(__builtin_popcount(btns));
  bool u = SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_UP);
  bool d = SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_DOWN);
  bool l = SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_LEFT);
  bool r = SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
  uint32_t pov = 65535u;
  if (u && r) pov = 4500u; else if (d && r) pov = 13500u;
  else if (d && l) pov = 22500u; else if (u && l) pov = 31500u;
  else if (u) pov = 0u; else if (r) pov = 9000u; else if (d) pov = 18000u; else if (l) pov = 27000u;
  j[10] = pov;
  SDL_CloseGamepad(gp);
  return 0;
}

URN_MS_ABI uint32_t mm_joyGetPos(uint32_t joy_id, void* pji) {
  if (!pji) return 165u;
  uint32_t ex[13]{};
  ex[0] = sizeof(ex);
  ex[1] = 0xFFu;
  uint32_t rc = mm_joyGetPosEx(joy_id, ex);
  if (rc != 0) return rc;
  auto* j = static_cast<uint32_t*>(pji);
  j[0] = ex[2]; j[1] = ex[3]; j[2] = ex[4]; j[3] = ex[8];
  return 0;
}

URN_MS_ABI uint32_t mm_mmioStringToFOURCCA(const char* s, uint32_t flags) {
  if (!s) return 0;
  uint8_t b[4] = {' ', ' ', ' ', ' '};
  for (int i = 0; i < 4 && s[i]; ++i) {
    char c = s[i];
    if ((flags & 0x10u /*MMIO_TOUPPER*/) && c >= 'a' && c <= 'z') c = static_cast<char>(c - 32);
    b[i] = static_cast<uint8_t>(c);
  }
  return static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) |
         (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24);
}

URN_MS_ABI uint32_t mm_mmioStringToFOURCCW(LPCWSTR ws, uint32_t flags) {
  if (!ws) return 0;
  char tmp[5]{};
  for (int i = 0; i < 4 && ws[i]; ++i) tmp[i] = static_cast<char>(ws[i] & 0x7Fu);
  return mm_mmioStringToFOURCCA(tmp, flags);
}

URN_MS_ABI uint32_t mm_ret0_0() { return 0; }
URN_MS_ABI uint32_t mm_ret0_1(HANDLE) { return 0; }
URN_MS_ABI uint32_t mm_ret0_2(HANDLE, HANDLE) { return 0; }
URN_MS_ABI uint32_t mm_ret0_3(HANDLE, HANDLE, HANDLE) { return 0; }
URN_MS_ABI uint32_t mm_ret0_4(HANDLE, HANDLE, HANDLE, HANDLE) { return 0; }
URN_MS_ABI uint32_t mm_ret1_2(HANDLE, HANDLE) { return 1; }
URN_MS_ABI uint32_t mm_ret1_3(HANDLE, HANDLE, HANDLE) { return 1; }
URN_MS_ABI uint32_t mm_reterr_3(HANDLE, HANDLE, HANDLE) { return 1; }
URN_MS_ABI uint32_t mm_reterr_5(HANDLE, HANDLE, HANDLE, HANDLE, HANDLE) { return 1; }
URN_MS_ABI uint32_t mm_reterr_6(HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE) { return 1; }

URN_MS_ABI DWORD mm_timeGetTime() {
  return urn::win_tick_ms32();
}
URN_MS_ABI DWORD mm_timeBeginPeriod(DWORD) { return 0; }
URN_MS_ABI DWORD mm_timeEndPeriod(DWORD)   { return 0; }

URN_MS_ABI uint32_t mm_timeGetDevCaps(uint32_t* ptc, uint32_t cbtc) {
  if (!ptc || cbtc < 8) return 11u;
  ptc[0] = 1;
  ptc[1] = 1000000;
  return 0;
}

#pragma pack(push, 1)
struct MMIOINFO64 {
  uint32_t dwFlags;      // +0
  uint32_t fccIOProc;    // +4
  uint64_t pIOProc;      // +8
  uint32_t wErrorRet;    // +16
  uint64_t htask;        // +20
  int32_t  cchBuffer;    // +28
  uint8_t* pchBuffer;    // +32
  uint8_t* pchNext;      // +40
  uint8_t* pchEndRead;   // +48
  uint8_t* pchEndWrite;  // +56
  int32_t  lBufOffset;   // +64
  int32_t  lDiskOffset;  // +68
  uint32_t adwInfo[3];   // +72
  uint32_t dwReserved1;  // +84
  uint32_t dwReserved2;  // +88
  uint64_t hmmio;        // +92
};
static_assert(sizeof(MMIOINFO64) == 100);
#pragma pack(pop)

URN_MS_ABI HANDLE mm_mmioOpenW(LPCWSTR fname, void* pmmioinfo, DWORD fdw) {
  auto* inf = static_cast<MMIOINFO64*>(pmmioinfo);
  if (inf) inf->wErrorRet = 0;
  if (inf) {
    if (inf->pIOProc != 0) {
      auto* copy = static_cast<MMIOINFO64*>(std::calloc(1, sizeof(MMIOINFO64)));
      if (!copy) return nullptr;
      *copy = *inf;
      uint32_t h = g_next_mmio.fetch_add(1);
      copy->dwFlags = fdw;
      copy->hmmio   = h;
      uint64_t rc = cpu::backend().call_guest64(
          inf->pIOProc, reinterpret_cast<uint64_t>(copy), 3ULL /*MMIOM_OPEN*/,
          reinterpret_cast<uint64_t>(fname), 0ULL);
      if (rc != 0) {
        inf->wErrorRet = static_cast<uint32_t>(rc);
        std::free(copy);
        return nullptr;
      }
      auto* m = new MmioObj32{};
      m->io_proc64   = inf->pIOProc;
      m->info64_copy = reinterpret_cast<uint8_t*>(copy);
      std::lock_guard<std::mutex> lock(g_mmio_mtx);
      g_mmio_objs[h] = m;
      return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(h));
    }
    if (!fname) {
      if (inf->pchBuffer && inf->cchBuffer > 0) {
        auto* m = new MmioObj32{};
        m->mem_ptr = inf->pchBuffer;
        m->mem_len = static_cast<size_t>(inf->cchBuffer);
        uint32_t h = g_next_mmio.fetch_add(1);
        std::lock_guard<std::mutex> lock(g_mmio_mtx);
        g_mmio_objs[h] = m;
        return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(h));
      }
      if (inf->adwInfo[0] != 0) {
        HANDLE hfile = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(inf->adwInfo[0]));
        int src_fd = get_fd_for_file_handle(hfile);
        if (src_fd >= 0) {
          int dup_fd = ::dup(src_fd);
          if (dup_fd >= 0) {
            auto* m = new MmioObj32{};
            m->fd = dup_fd;
            m->owned_h64 = hfile;
            uint32_t h = g_next_mmio.fetch_add(1);
            std::lock_guard<std::mutex> lock(g_mmio_mtx);
            g_mmio_objs[h] = m;
            return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(h));
          }
        }
      }
      return nullptr;
    }
  }
  if (!fname) return nullptr;
  std::string upath = utf::wstr_to_utf8(fname);
  auto hp = Runtime::instance().vfs.to_host_path(upath, (fdw & 0x1003u) != 0);
  int flags = ((fdw & 3u) == 1u) ? (O_WRONLY | O_CREAT) : ((fdw & 3u) == 2u) ? (O_RDWR | O_CREAT) : O_RDONLY;
  if (fdw & 0x1000u) flags = O_RDWR | O_CREAT | O_TRUNC;
  int fd = ::open(hp.c_str(), flags, 0644);
  if (fd < 0) {
    if (inf) inf->wErrorRet = 257u; // MMIOERR_FILENOTFOUND
    return nullptr;
  }
  if (fdw & 0x4000u) { ::close(fd); return reinterpret_cast<HANDLE>(1); }
  auto* m = new MmioObj32{};
  m->fd = fd;
  uint32_t h = g_next_mmio.fetch_add(1);
  std::lock_guard<std::mutex> lock(g_mmio_mtx);
  g_mmio_objs[h] = m;
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(h));
}
URN_MS_ABI HANDLE mm_mmioOpenA(LPCSTR fname, void* pmmioinfo, DWORD fdw) {
  if (!fname) return mm_mmioOpenW(nullptr, pmmioinfo, fdw);
  std::u16string w = utf::ansi_to_utf16(fname);
  return mm_mmioOpenW(w.c_str(), pmmioinfo, fdw);
}
URN_MS_ABI uint32_t mm_mmioClose(HANDLE hmmio, uint32_t flags) {
  uint32_t hid = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hmmio));
  MmioObj32* m = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_mmio_mtx);
    auto it = g_mmio_objs.find(hid);
    if (it != g_mmio_objs.end()) { m = it->second; g_mmio_objs.erase(it); }
  }
  if (m && m->io_proc64) {
    cpu::backend().call_guest64(m->io_proc64, reinterpret_cast<uint64_t>(m->info64_copy),
                                4ULL /*MMIOM_CLOSE*/, flags, 0ULL);
  }
  if (m && m->owned_h64 && (flags & 0x0010u /*MMIO_FHOPEN*/) == 0) {
    using CloseFn = BOOL (URN_MS_ABI *)(HANDLE);
    if (auto fn = reinterpret_cast<CloseFn>(Runtime::instance().get_host_proc_address("kernel32.dll", "CloseHandle"))) {
      fn(m->owned_h64);
    }
  }
  delete m;
  return 0;
}
URN_MS_ABI int32_t mm_mmioRead(HANDLE hmmio, char* pch, int32_t cch) {
  uint32_t hid = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hmmio));
  uint64_t io_proc = 0;
  uint8_t* info_cp = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_mmio_mtx);
    auto it = g_mmio_objs.find(hid);
    if (it == g_mmio_objs.end() || !pch || cch < 0) return -1;
    MmioObj32* m = it->second;
    if (m->io_proc64) {
      io_proc = m->io_proc64;
      info_cp = m->info64_copy;
    } else if (m->mem_ptr) {
      size_t avail = (m->mem_pos < m->mem_len) ? (m->mem_len - m->mem_pos) : 0;
      size_t n = std::min<size_t>(static_cast<size_t>(cch), avail);
      if (n > 0) std::memcpy(pch, m->mem_ptr + m->mem_pos, n);
      m->mem_pos += n;
      return static_cast<int32_t>(n);
    } else {
      ssize_t r = ::read(m->fd, pch, static_cast<size_t>(cch));
      return (r < 0) ? -1 : static_cast<int32_t>(r);
    }
  }
  return static_cast<int32_t>(cpu::backend().call_guest64(
      io_proc, reinterpret_cast<uint64_t>(info_cp), 0ULL /*MMIOM_READ*/,
      reinterpret_cast<uint64_t>(pch), static_cast<uint64_t>(cch)));
}
URN_MS_ABI int32_t mm_mmioSeek(HANDLE hmmio, int32_t off, int32_t origin) {
  uint32_t hid = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hmmio));
  uint64_t io_proc = 0;
  uint8_t* info_cp = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_mmio_mtx);
    auto it = g_mmio_objs.find(hid);
    if (it == g_mmio_objs.end()) return -1;
    MmioObj32* m = it->second;
    if (m->io_proc64) {
      io_proc = m->io_proc64;
      info_cp = m->info64_copy;
    } else if (m->mem_ptr) {
      int64_t base = (origin == 1) ? static_cast<int64_t>(m->mem_pos)
                   : (origin == 2) ? static_cast<int64_t>(m->mem_len) : 0;
      int64_t np = std::clamp<int64_t>(base + off, 0, static_cast<int64_t>(m->mem_len));
      m->mem_pos = static_cast<size_t>(np);
      return static_cast<int32_t>(np);
    } else {
      off_t r = ::lseek(m->fd, off, (origin == 1) ? SEEK_CUR : (origin == 2) ? SEEK_END : SEEK_SET);
      return (r < 0) ? -1 : static_cast<int32_t>(r);
    }
  }
  return static_cast<int32_t>(cpu::backend().call_guest64(
      io_proc, reinterpret_cast<uint64_t>(info_cp), 2ULL /*MMIOM_SEEK*/,
      static_cast<uint64_t>(static_cast<int64_t>(off)),
      static_cast<uint64_t>(static_cast<int64_t>(origin))));
}
URN_MS_ABI uint32_t mm_mmioDescend(HANDLE hmmio, uint32_t* ck, const uint32_t* par, uint32_t flags) {
  if (!ck) return 256u;
  uint32_t hid = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hmmio));
  uint32_t want_id = ck[0], want_type = ck[2];
  std::lock_guard<std::mutex> lock(g_mmio_mtx);
  auto it = g_mmio_objs.find(hid);
  if (it == g_mmio_objs.end()) return 256u;
  MmioObj32* m = it->second;
  auto read_u32 = [&](uint32_t* out) -> bool {
    if (m->mem_ptr) {
      if (m->mem_pos + 4 > m->mem_len) return false;
      std::memcpy(out, m->mem_ptr + m->mem_pos, 4);
      m->mem_pos += 4;
      return true;
    }
    return ::read(m->fd, out, 4) == 4;
  };
  auto cur_pos = [&]() -> int64_t {
    return m->mem_ptr ? static_cast<int64_t>(m->mem_pos) : static_cast<int64_t>(::lseek(m->fd, 0, SEEK_CUR));
  };
  auto seek_to = [&](int64_t p) {
    if (m->mem_ptr) m->mem_pos = static_cast<size_t>(std::clamp<int64_t>(p, 0, static_cast<int64_t>(m->mem_len)));
    else ::lseek(m->fd, static_cast<off_t>(p), SEEK_SET);
  };
  int64_t limit = par ? (static_cast<int64_t>(par[3]) + static_cast<int64_t>(par[1])) : INT64_MAX;
  while (cur_pos() + 8 <= limit) {
    uint32_t id = 0, sz = 0;
    if (!read_u32(&id) || !read_u32(&sz)) return 265u;
    uint32_t data_off = static_cast<uint32_t>(cur_pos());
    uint32_t fcc = 0;
    if (id == 0x46464952u || id == 0x5453494Cu) {
      if (!read_u32(&fcc)) return 265u;
    }
    bool match = true;
    if ((flags & 0x10u) && id != want_id) match = false;
    if ((flags & 0x20u) && (id != 0x46464952u || (want_type && fcc != want_type))) match = false;
    if ((flags & 0x40u) && (id != 0x5453494Cu || (want_type && fcc != want_type))) match = false;
    if (match) {
      ck[0] = id; ck[1] = sz; ck[2] = fcc; ck[3] = data_off; ck[4] = 0;
      return 0;
    }
    seek_to(static_cast<int64_t>(data_off) + static_cast<int64_t>((sz + 1u) & ~1u));
  }
  return 265u;
}
URN_MS_ABI uint32_t mm_mmioAscend(HANDLE hmmio, const uint32_t* ck, uint32_t) {
  if (!ck) return 0;
  uint32_t hid = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hmmio));
  int64_t end_pos = static_cast<int64_t>(ck[3]) + static_cast<int64_t>((ck[1] + 1u) & ~1u);
  std::lock_guard<std::mutex> lock(g_mmio_mtx);
  auto it = g_mmio_objs.find(hid);
  if (it == g_mmio_objs.end()) return 256u;
  if (it->second->mem_ptr) {
    it->second->mem_pos = static_cast<size_t>(std::clamp<int64_t>(end_pos, 0, static_cast<int64_t>(it->second->mem_len)));
  } else {
    ::lseek(it->second->fd, static_cast<off_t>(end_pos), SEEK_SET);
  }
  return 0;
}

uint32_t w32_mmioDescend(const uint32_t* a, cpu::Guest32Regs*) {
  return mm_mmioDescend(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(a[0])),
                        static_cast<uint32_t*>(p32(a[1])),
                        static_cast<const uint32_t*>(p32(a[2])), a[3]);
}
uint32_t w32_mmioAscend(const uint32_t* a, cpu::Guest32Regs*) {
  return mm_mmioAscend(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(a[0])),
                       static_cast<const uint32_t*>(p32(a[1])), a[2]);
}

} // namespace

void register_winmm_sdl(Runtime& rt) {
  rt.register_api_both("winmm.dll",    "timeGetTime",             &mm_timeGetTime);
  rt.register_api_both("winmm.dll",    "timeBeginPeriod",         &mm_timeBeginPeriod);
  rt.register_api_both("winmm.dll",    "timeEndPeriod",           &mm_timeEndPeriod);
  rt.register_api_both<&mm_timeGetDevCaps>("winmm.dll",           "timeGetDevCaps");
  rt.register_api_both<&mm_timeSetEvent>("winmm.dll",             "timeSetEvent");
  rt.register_api_both<&mm_timeKillEvent>("winmm.dll",            "timeKillEvent");
  rt.register_api_both("winmm.dll",    "waveOutGetNumDevs",       &mm_waveOutGetNumDevs);
  rt.register_api_both("winmm.dll",    "waveOutGetDevCapsA",      &mm_waveOutGetDevCapsA);
  rt.register_api_both("winmm.dll",    "waveOutGetDevCapsW",      &mm_waveOutGetDevCapsW);
  rt.register_api_both<&mm_waveOutOpen>("winmm.dll",              "waveOutOpen");
  rt.register_api_both("winmm.dll",    "waveOutClose",            &mm_waveOutClose);
  rt.register_api_both("winmm.dll",    "waveOutPause",            &mm_waveOutPause);
  rt.register_api_both("winmm.dll",    "waveOutRestart",          &mm_waveOutRestart);
  rt.register_api_with_32("winmm.dll", "waveOutPrepareHeader",    &mm_waveOutPrepareHeader,    3, w32_waveOutPrepareHeader);
  rt.register_api_with_32("winmm.dll", "waveOutUnprepareHeader",  &mm_waveOutUnprepareHeader,  3, w32_waveOutUnprepareHeader);
  rt.register_api_with_32("winmm.dll", "waveOutWrite",            &mm_waveOutWrite,            3, w32_waveOutWrite);
  rt.register_api_both("winmm.dll",    "waveOutReset",            &mm_waveOutReset);
  rt.register_api_both("winmm.dll",    "waveOutGetPosition",      &mm_waveOutGetPosition);
  rt.register_api_both("winmm.dll",    "waveInGetNumDevs",        &mm_waveInGetNumDevs);
  rt.register_api_both("winmm.dll",    "waveInGetDevCapsA",       &mm_waveInGetDevCapsA);
  rt.register_api_both("winmm.dll",    "waveInGetDevCapsW",       &mm_waveInGetDevCapsW);
  rt.register_api_both<&mm_waveInOpen>("winmm.dll",               "waveInOpen");
  rt.register_api_both("winmm.dll",    "waveInClose",             &mm_waveInClose);
  rt.register_api_with_32("winmm.dll", "waveInPrepareHeader",     &mm_waveInPrepareHeader,     3, w32_waveInPrepareHeader);
  rt.register_api_with_32("winmm.dll", "waveInUnprepareHeader",   &mm_waveInUnprepareHeader,   3, w32_waveInUnprepareHeader);
  rt.register_api_with_32("winmm.dll", "waveInAddBuffer",         &mm_waveInAddBuffer,         3, w32_waveInAddBuffer);
  rt.register_api_both("winmm.dll",    "waveInStart",             &mm_waveInStart);
  rt.register_api_both("winmm.dll",    "waveInReset",             &mm_waveInReset);

  rt.register_api_both("winmm.dll",    "joyGetNumDevs",           &mm_joyGetNumDevs);
  rt.register_api_both("winmm.dll",    "joyGetDevCapsW",          &mm_joyGetDevCapsW);
  rt.register_api_both("winmm.dll",    "joyGetDevCapsA",          &mm_joyGetDevCapsA);
  rt.register_api_both("winmm.dll",    "joyGetPos",               &mm_joyGetPos);
  rt.register_api_both("winmm.dll",    "joyGetPosEx",             &mm_joyGetPosEx);
  rt.register_api_with_32("winmm.dll", "mmioOpenW",               &mm_mmioOpenW,               3, w32_mmioOpenW);
  rt.register_api_with_32("winmm.dll", "mmioOpenA",               &mm_mmioOpenA,               3, w32_mmioOpenA);
  rt.register_api_with_32("winmm.dll", "mmioClose",               &mm_mmioClose,               2, w32_mmioClose);
  rt.register_api_with_32("winmm.dll", "mmioRead",                &mm_mmioRead,                3, w32_mmioRead);
  rt.register_api_with_32("winmm.dll", "mmioSeek",                &mm_mmioSeek,                3, w32_mmioSeek);
  rt.register_api_with_32("winmm.dll", "mmioDescend",             &mm_mmioDescend,             4, w32_mmioDescend);
  rt.register_api_with_32("winmm.dll", "mmioAscend",              &mm_mmioAscend,              3, w32_mmioAscend);
  rt.register_api_both<&mm_ret0_3>("winmm.dll",                   "mmioGetInfo");
  rt.register_api_both<&mm_ret0_3>("winmm.dll",                   "mmioSetInfo");
  rt.register_api_both<&mm_ret0_3>("winmm.dll",                   "mmioAdvance");
  rt.register_api_both("winmm.dll",    "mmioStringToFOURCCA",     &mm_mmioStringToFOURCCA);
  rt.register_api_both("winmm.dll",    "mmioStringToFOURCCW",     &mm_mmioStringToFOURCCW);
  rt.register_api_both("winmm.dll",    "PlaySoundA",              &mm_ret1_3);
  rt.register_api_both("winmm.dll",    "PlaySoundW",              &mm_ret1_3);
  rt.register_api_both("winmm.dll",    "sndPlaySoundA",           &mm_ret1_2);
  rt.register_api_both("winmm.dll",    "sndPlaySoundW",           &mm_ret1_2);
  rt.register_api_both("winmm.dll",    "mciSendCommandA",         &mm_ret0_4);
  rt.register_api_both("winmm.dll",    "mciSendCommandW",         &mm_ret0_4);
  rt.register_api_both("winmm.dll",    "mciSendStringA",          &mm_ret0_4);
  rt.register_api_both("winmm.dll",    "mciSendStringW",          &mm_ret0_4);
  rt.register_api_both("winmm.dll",    "mixerGetNumDevs",         &mm_ret0_0);
  rt.register_api_both("winmm.dll",    "mixerOpen",               &mm_reterr_5);
  rt.register_api_both("winmm.dll",    "mixerClose",              &mm_ret0_1);
  rt.register_api_both("winmm.dll",    "mixerGetID",              &mm_reterr_3);
  rt.register_api_both("winmm.dll",    "mixerGetDevCapsA",        &mm_reterr_3);
  rt.register_api_both("winmm.dll",    "mixerGetDevCapsW",        &mm_reterr_3);
  rt.register_api_both("winmm.dll",    "mixerGetLineInfoA",       &mm_reterr_3);
  rt.register_api_both("winmm.dll",    "mixerGetLineInfoW",       &mm_reterr_3);
  rt.register_api_both("winmm.dll",    "mixerGetLineControlsA",   &mm_reterr_3);
  rt.register_api_both("winmm.dll",    "mixerGetLineControlsW",   &mm_reterr_3);
  rt.register_api_both("winmm.dll",    "mixerGetControlDetailsA", &mm_reterr_3);
  rt.register_api_both("winmm.dll",    "mixerGetControlDetailsW", &mm_reterr_3);
  rt.register_api_both("winmm.dll",    "mixerSetControlDetails",  &mm_reterr_3);
  rt.register_api_both("winmm.dll",    "midiOutGetNumDevs",       &mm_ret0_0);
  rt.register_api_both("winmm.dll",    "midiOutGetDevCapsA",      &mm_reterr_3);
  rt.register_api_both("winmm.dll",    "midiOutGetDevCapsW",      &mm_reterr_3);
  rt.register_api_both("winmm.dll",    "midiOutOpen",             &mm_reterr_5);
  rt.register_api_both("winmm.dll",    "midiOutClose",            &mm_ret0_1);
  rt.register_api_both("winmm.dll",    "midiOutReset",            &mm_ret0_1);
  rt.register_api_both("winmm.dll",    "midiOutShortMsg",         &mm_ret0_2);
  rt.register_api_both("winmm.dll",    "midiOutLongMsg",          &mm_ret0_3);
  rt.register_api_both("winmm.dll",    "midiOutPrepareHeader",    &mm_ret0_3);
  rt.register_api_both("winmm.dll",    "midiOutUnprepareHeader",  &mm_ret0_3);
  rt.register_api_both("winmm.dll",    "midiOutSetVolume",        &mm_ret0_2);
  rt.register_api_both("winmm.dll",    "midiOutGetVolume",        &mm_ret0_2);
  rt.register_api_both("winmm.dll",    "midiStreamOpen",          &mm_reterr_6);
  rt.register_api_both("winmm.dll",    "midiStreamClose",         &mm_ret0_1);
  rt.register_api_both("winmm.dll",    "midiStreamOut",           &mm_ret0_3);
  rt.register_api_both("winmm.dll",    "midiStreamProperty",      &mm_ret0_3);
  rt.register_api_both("winmm.dll",    "midiStreamRestart",       &mm_ret0_1);
  rt.register_api_both("winmm.dll",    "midiStreamStop",          &mm_ret0_1);
  rt.register_api_both("winmm.dll",    "midiStreamPause",         &mm_ret0_1);
  rt.register_api_both("winmm.dll",    "midiStreamPosition",      &mm_ret0_3);
  rt.register_api_both("winmm.dll",    "midiInGetNumDevs",        &mm_ret0_0);
  rt.register_api_both("winmm.dll",    "midiInGetDevCapsA",       &mm_reterr_3);
  rt.register_api_both("winmm.dll",    "midiInGetDevCapsW",       &mm_reterr_3);
  rt.register_api_both("winmm.dll",    "midiInOpen",              &mm_reterr_5);
  rt.register_api_both("winmm.dll",    "midiInClose",             &mm_ret0_1);
  rt.register_api_both("winmm.dll",    "midiInStart",             &mm_ret0_1);
  rt.register_api_both("winmm.dll",    "midiInStop",              &mm_ret0_1);
  rt.register_api_both("winmm.dll",    "midiInReset",             &mm_ret0_1);
  rt.register_api_both("winmm.dll",    "midiInPrepareHeader",     &mm_ret0_3);
  rt.register_api_both("winmm.dll",    "midiInUnprepareHeader",   &mm_ret0_3);
  rt.register_api_both("winmm.dll",    "midiInAddBuffer",         &mm_ret0_3);
}

} // namespace urn::win32
