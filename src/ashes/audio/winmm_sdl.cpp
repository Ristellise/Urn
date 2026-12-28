#include "runtime/win32_types.hpp"
#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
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
    cpu::backend().call_guest64(
        static_cast<uint64_t>(dev->cb),
        reinterpret_cast<uint64_t>(hwo),
        0x3BDULL /*WOM_DONE*/,
        static_cast<uint64_t>(dev->inst),
        reinterpret_cast<uint64_t>(hdr),
        0ULL);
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
// Uses a single persistent multimedia timer worker thread (matching Windows
// winmm semantics and avoiding per-frame thread/TEB/stack creation storms).
// ---------------------------------------------------------------------------
struct MmTimerEntry32 {
  uint32_t id = 0;
  uint32_t delay_ms = 1;
  uint32_t cb = 0;
  uint32_t user = 0;
  bool     periodic = false;
  bool     is_event = false;
  std::chrono::steady_clock::time_point next_fire{};
};

std::mutex g_mmt_mtx;
std::condition_variable g_mmt_cv;
std::unordered_map<uint32_t, MmTimerEntry32> g_mm_timers;
uint32_t g_next_mm_timer = 1;
bool g_mmt_started = false;

void mmt_worker_loop() {
  urn::ensure_low_timerslack();
  bool teb_inited = false;
  while (true) {
    std::vector<MmTimerEntry32> due;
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
            // Phase-locked periodic advance (prevents cumulative drift from wakeup/callback latency!)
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
        using SetEvFn = BOOL (URN_MS_ABI*)(HANDLE);
        if (auto fn = reinterpret_cast<SetEvFn>(Runtime::instance().get_host_proc_address("kernel32.dll", "SetEvent"))) {
          fn(unwrap_h32(t.cb));
        }
      } else if (t.cb) {
        if (!teb_inited) {
          cpu::backend().init_thread_teb64();
          cpu::backend().init_thread_teb32();
          teb_inited = true;
        }
        uint32_t args[5] = {t.id, 0, t.user, 0, 0};
        cpu::call_guest32(t.cb, args, 5);
      }
    }
  }
}

uint32_t w32_timeSetEvent(const uint32_t* a, cpu::Guest32Regs*) {
  // MMRESULT timeSetEvent(UINT uDelay, UINT uResolution, LPTIMECALLBACK fptc, DWORD_PTR dwUser, UINT fuEvent)
  uint32_t delay = std::max<uint32_t>(1, a[0]);
  MmTimerEntry32 e{};
  e.delay_ms  = delay;
  e.cb        = a[2];
  e.user      = a[3];
  e.periodic  = (a[4] & 1u /*TIME_PERIODIC*/) != 0;
  e.is_event  = (a[4] & 0x30u /*TIME_CALLBACK_EVENT_SET/PULSE*/) != 0;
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

uint32_t w32_timeKillEvent(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_mmt_mtx);
  return g_mm_timers.erase(a[0]) ? 0u : 11u;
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
  ~MmioObj32() {
    if (fd >= 0) ::close(fd);
    if (info32_copy) low32_free(p32(info32_copy));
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

uint32_t w32_joyGetNumDevs(const uint32_t*, cpu::Guest32Regs*) { return 16u; }

uint32_t w32_joyGetDevCapsW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || a[2] < 728) return 165u;
  SDL_Gamepad* gp = open_joy_gamepad(a[0]);
  if (!gp) return 167u; // JOYERR_UNPLUGGED
  auto* p = static_cast<uint8_t*>(p32(a[1]));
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

uint32_t w32_joyGetPosEx(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 165u;
  SDL_Gamepad* gp = open_joy_gamepad(a[0]);
  if (!gp) return 167u; // JOYERR_UNPLUGGED
  auto* j = static_cast<uint32_t*>(p32(a[1]));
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

URN_MS_ABI DWORD mm_timeGetTime() {
  return urn::win_tick_ms32();
}
URN_MS_ABI DWORD mm_timeBeginPeriod(DWORD) { return 0; }
URN_MS_ABI DWORD mm_timeEndPeriod(DWORD)   { return 0; }

uint32_t w32_timeGetDevCaps(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || a[1] < 8) return 11u;
  auto* caps = static_cast<uint32_t*>(p32(a[0]));
  caps[0] = 1; caps[1] = 1000000;
  return 0;
}

URN_MS_ABI uint32_t mm_timeGetDevCaps(uint32_t* ptc, uint32_t cbtc) {
  if (!ptc || cbtc < 8) return 11u;
  ptc[0] = 1;
  ptc[1] = 1000000;
  return 0;
}

std::mutex g_mm64_timer_mtx;
std::unordered_map<uint32_t, std::shared_ptr<std::atomic<bool>>> g_mm64_timers;
std::atomic<uint32_t> g_next_mm64_timer{0x4000};

URN_MS_ABI uint32_t mm_timeSetEvent(uint32_t delay_ms, uint32_t /*res*/, void* cb,
                                    uint64_t user, uint32_t flags) {
  if (!cb) return 0;
  uint32_t id = g_next_mm64_timer.fetch_add(1, std::memory_order_relaxed);
  auto cancel = std::make_shared<std::atomic<bool>>(false);
  {
    std::lock_guard<std::mutex> lk(g_mm64_timer_mtx);
    g_mm64_timers[id] = cancel;
  }
  uint32_t period = std::max<uint32_t>(1u, delay_ms);
  bool periodic = (flags & 0x0001u) != 0;
  uint32_t cb_type = flags & 0x0030u;
  std::thread([id, period, periodic, cb_type, cb, user, cancel]() {
    urn::ensure_low_timerslack();
    if (cb_type == 0) (void)cpu::backend().init_thread_teb64();
    auto step = std::chrono::milliseconds(period);
    auto next_fire = std::chrono::steady_clock::now() + step;
    do {
      std::this_thread::sleep_until(next_fire);
      if (cancel->load(std::memory_order_acquire)) break;
      if (cb_type == 0) {
        cpu::backend().call_guest64(reinterpret_cast<uint64_t>(cb), id, 0, user, 0, 0);
      } else {
        kernel::set_event(cb);
      }
      if (!periodic) break;
      auto now = std::chrono::steady_clock::now();
      next_fire += step;
      if (next_fire + step <= now) next_fire = now + step;
    } while (!cancel->load(std::memory_order_acquire));
  }).detach();
  return id;
}

URN_MS_ABI uint32_t mm_timeKillEvent(uint32_t id) {
  std::lock_guard<std::mutex> lk(g_mm64_timer_mtx);
  auto it = g_mm64_timers.find(id);
  if (it == g_mm64_timers.end()) return 11u;
  it->second->store(true, std::memory_order_release);
  g_mm64_timers.erase(it);
  return 0;
}

} // namespace

void register_winmm_sdl(Runtime& rt) {
  rt.register_api("winmm.dll", "timeGetTime",             &mm_timeGetTime);
  rt.register_api("winmm.dll", "timeBeginPeriod",         &mm_timeBeginPeriod);
  rt.register_api("winmm.dll", "timeEndPeriod",           &mm_timeEndPeriod);
  rt.register_api("winmm.dll", "timeGetDevCaps",          &mm_timeGetDevCaps);
  rt.register_api("winmm.dll", "timeSetEvent",            &mm_timeSetEvent);
  rt.register_api("winmm.dll", "timeKillEvent",           &mm_timeKillEvent);
  rt.register_api("winmm.dll", "waveOutGetNumDevs",       &mm_waveOutGetNumDevs);
  rt.register_api("winmm.dll", "waveOutGetDevCapsA",      &mm_waveOutGetDevCapsA);
  rt.register_api("winmm.dll", "waveOutGetDevCapsW",      &mm_waveOutGetDevCapsW);
  rt.register_api("winmm.dll", "waveOutOpen",             &mm_waveOutOpen);
  rt.register_api("winmm.dll", "waveOutClose",            &mm_waveOutClose);
  rt.register_api("winmm.dll", "waveOutPrepareHeader",    &mm_waveOutPrepareHeader);
  rt.register_api("winmm.dll", "waveOutUnprepareHeader",  &mm_waveOutUnprepareHeader);
  rt.register_api("winmm.dll", "waveOutWrite",            &mm_waveOutWrite);
  rt.register_api("winmm.dll", "waveOutReset",            &mm_waveOutReset);
  rt.register_api("winmm.dll", "waveOutGetPosition",      &mm_waveOutGetPosition);
  rt.register_api("winmm.dll", "waveInGetNumDevs",        &mm_waveInGetNumDevs);
  rt.register_api("winmm.dll", "waveInGetDevCapsA",       &mm_waveInGetDevCapsA);
  rt.register_api("winmm.dll", "waveInGetDevCapsW",       &mm_waveInGetDevCapsW);
  rt.register_api("winmm.dll", "waveInOpen",              &mm_waveInOpen);
  rt.register_api("winmm.dll", "waveInClose",             &mm_waveInClose);
  rt.register_api("winmm.dll", "waveInPrepareHeader",     &mm_waveInPrepareHeader);
  rt.register_api("winmm.dll", "waveInUnprepareHeader",   &mm_waveInUnprepareHeader);
  rt.register_api("winmm.dll", "waveInAddBuffer",         &mm_waveInAddBuffer);
  rt.register_api("winmm.dll", "waveInStart",             &mm_waveInStart);
  rt.register_api("winmm.dll", "waveInReset",             &mm_waveInReset);
  rt.register_soft_stub("dsound.dll", "DirectSoundCreate", StubBehavior::ReturnZero);
}

uint32_t w32_joyGetPos(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 165u;
  SDL_Gamepad* gp = open_joy_gamepad(a[0]);
  if (!gp) return 167u; // JOYERR_UNPLUGGED
  auto* j = static_cast<uint32_t*>(p32(a[1]));
  j[0] = 32768u; j[1] = 32768u; j[2] = 32768u; j[3] = 0u;
  SDL_CloseGamepad(gp);
  return 0;
}

uint32_t w32_mmioDescend(const uint32_t* a, cpu::Guest32Regs*) {
  // MMRESULT mmioDescend(HMMIO hmmio, LPMMCKINFO pmmcki, const MMCKINFO* pmmckiParent, UINT fuDescend)
  if (!a[1]) return 256u;
  auto* ck = static_cast<uint32_t*>(p32(a[1]));
  uint32_t want_id = ck[0];
  uint32_t want_type = ck[2];
  uint32_t flags = a[3];
  std::lock_guard<std::mutex> lock(g_mmio_mtx);
  auto it = g_mmio_objs.find(a[0]);
  if (it == g_mmio_objs.end()) return 256u;
  auto* m = it->second;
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
  int64_t limit = INT64_MAX;
  if (a[2]) {
    const auto* par = static_cast<const uint32_t*>(p32(a[2]));
    limit = static_cast<int64_t>(par[3]) + static_cast<int64_t>(par[1]);
  }
  while (cur_pos() + 8 <= limit) {
    uint32_t id = 0, sz = 0;
    if (!read_u32(&id) || !read_u32(&sz)) return 265u; // MMIOERR_CHUNKNOTFOUND
    uint32_t data_off = static_cast<uint32_t>(cur_pos());
    uint32_t fcc = 0;
    bool is_riff_or_list = (id == 0x46464952u /*RIFF*/ || id == 0x5453494Cu /*LIST*/);
    if (is_riff_or_list) {
      if (!read_u32(&fcc)) return 265u;
    }
    bool match = true;
    if ((flags & 0x10u /*MMIO_FINDCHUNK*/) && id != want_id) match = false;
    if ((flags & 0x20u /*MMIO_FINDRIFF*/) && (id != 0x46464952u || (want_type && fcc != want_type))) match = false;
    if ((flags & 0x40u /*MMIO_FINDLIST*/) && (id != 0x5453494Cu || (want_type && fcc != want_type))) match = false;
    if (match) {
      ck[0] = id; ck[1] = sz; ck[2] = fcc; ck[3] = data_off; ck[4] = 0;
      return 0; // MMSYSERR_NOERROR
    }
    seek_to(static_cast<int64_t>(data_off) + static_cast<int64_t>((sz + 1u) & ~1u));
  }
  return 265u;
}

uint32_t w32_mmioAscend(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  const auto* ck = static_cast<const uint32_t*>(p32(a[1]));
  int64_t end_pos = static_cast<int64_t>(ck[3]) + static_cast<int64_t>((ck[1] + 1u) & ~1u);
  std::lock_guard<std::mutex> lock(g_mmio_mtx);
  auto it = g_mmio_objs.find(a[0]);
  if (it == g_mmio_objs.end()) return 256u;
  if (it->second->mem_ptr) {
    it->second->mem_pos = static_cast<size_t>(std::clamp<int64_t>(end_pos, 0, static_cast<int64_t>(it->second->mem_len)));
  } else {
    ::lseek(it->second->fd, static_cast<off_t>(end_pos), SEEK_SET);
  }
  return 0;
}

uint32_t w32_mmioStringToFOURCCA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  const char* s = static_cast<const char*>(p32(a[0]));
  uint8_t b[4] = {' ', ' ', ' ', ' '};
  for (int i = 0; i < 4 && s[i]; ++i) {
    char c = s[i];
    if ((a[1] & 0x10u /*MMIO_TOUPPER*/) && c >= 'a' && c <= 'z') c = static_cast<char>(c - 32);
    b[i] = static_cast<uint8_t>(c);
  }
  return static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) |
         (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24);
}

uint32_t w32_mmRet0(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t w32_mmRetErr(const uint32_t*, cpu::Guest32Regs*) { return 1u; /*MMSYSERR_ERROR*/ }

void register_wow32_winmm_extra() {
  reg32_custom("winmm.dll", "timeGetDevCaps",    2, w32_timeGetDevCaps);
  reg32_custom("winmm.dll", "timeSetEvent",      5, w32_timeSetEvent);
  reg32_custom("winmm.dll", "timeKillEvent",     1, w32_timeKillEvent);
  reg32_custom("winmm.dll", "mmioOpenW",         3, w32_mmioOpenW);
  reg32_custom("winmm.dll", "mmioOpenA",         3, w32_mmioOpenA);
  reg32_custom("winmm.dll", "mmioClose",         2, w32_mmioClose);
  reg32_custom("winmm.dll", "mmioRead",          3, w32_mmioRead);
  reg32_custom("winmm.dll", "mmioSeek",          3, w32_mmioSeek);
  reg32_custom("winmm.dll", "mmioDescend",       4, w32_mmioDescend);
  reg32_custom("winmm.dll", "mmioAscend",        3, w32_mmioAscend);
  reg32_custom("winmm.dll", "mmioStringToFOURCCA", 2, w32_mmioStringToFOURCCA);
  reg32_fwd("winmm.dll",    "waveOutGetNumDevs", 0);
  reg32_fwd("winmm.dll",    "waveOutGetDevCapsA", 3);
  reg32_fwd("winmm.dll",    "waveOutGetDevCapsW", 3);
  reg32_fwd("winmm.dll",    "waveInGetNumDevs",  0);
  reg32_fwd("winmm.dll",    "waveInGetDevCapsA", 3);
  reg32_fwd("winmm.dll",    "waveInGetDevCapsW", 3);
  reg32_custom("winmm.dll", "mciSendCommandA",   4, w32_mmRet0);
  reg32_custom("winmm.dll", "mciSendCommandW",   4, w32_mmRet0);
  reg32_custom("winmm.dll", "PlaySoundW",        3, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 1u; });
  reg32_custom("winmm.dll", "PlaySoundA",        3, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 1u; });
  reg32_custom("winmm.dll", "sndPlaySoundW",     2, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 1u; });
  reg32_custom("winmm.dll", "sndPlaySoundA",     2, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 1u; });
  reg32_custom("winmm.dll", "mciSendStringA",    4, w32_mmRet0);
  reg32_custom("winmm.dll", "mciSendStringW",    4, w32_mmRet0);
  reg32_custom("winmm.dll", "mixerGetNumDevs",   0, w32_mmRet0);
  reg32_custom("winmm.dll", "mixerOpen",         5, w32_mmRetErr);
  reg32_custom("winmm.dll", "mixerClose",        1, w32_mmRet0);
  reg32_custom("winmm.dll", "mixerGetID",        3, w32_mmRetErr);
  reg32_custom("winmm.dll", "mixerGetDevCapsA",  3, w32_mmRetErr);
  reg32_custom("winmm.dll", "mixerGetDevCapsW",  3, w32_mmRetErr);
  reg32_custom("winmm.dll", "mixerGetLineInfoA", 3, w32_mmRetErr);
  reg32_custom("winmm.dll", "mixerGetLineInfoW", 3, w32_mmRetErr);
  reg32_custom("winmm.dll", "mixerGetLineControlsA", 3, w32_mmRetErr);
  reg32_custom("winmm.dll", "mixerGetLineControlsW", 3, w32_mmRetErr);
  reg32_custom("winmm.dll", "mixerGetControlDetailsA", 3, w32_mmRetErr);
  reg32_custom("winmm.dll", "mixerGetControlDetailsW", 3, w32_mmRetErr);
  reg32_custom("winmm.dll", "mixerSetControlDetails",  3, w32_mmRetErr);
  reg32_custom("winmm.dll", "midiOutGetNumDevs",       0, w32_mmRet0);
  reg32_custom("winmm.dll", "midiOutGetDevCapsA",      3, w32_mmRetErr);
  reg32_custom("winmm.dll", "midiOutGetDevCapsW",      3, w32_mmRetErr);
  reg32_custom("winmm.dll", "midiOutOpen",             5, w32_mmRetErr);
  reg32_custom("winmm.dll", "midiOutClose",            1, w32_mmRet0);
  reg32_custom("winmm.dll", "midiOutReset",            1, w32_mmRet0);
  reg32_custom("winmm.dll", "midiOutShortMsg",         2, w32_mmRet0);
  reg32_custom("winmm.dll", "midiOutLongMsg",          3, w32_mmRet0);
  reg32_custom("winmm.dll", "midiOutPrepareHeader",    3, w32_mmRet0);
  reg32_custom("winmm.dll", "midiOutUnprepareHeader",  3, w32_mmRet0);
  reg32_custom("winmm.dll", "midiOutSetVolume",        2, w32_mmRet0);
  reg32_custom("winmm.dll", "midiOutGetVolume",        2, w32_mmRet0);
  reg32_custom("winmm.dll", "midiStreamOpen",          6, w32_mmRetErr);
  reg32_custom("winmm.dll", "midiStreamClose",         1, w32_mmRet0);
  reg32_custom("winmm.dll", "midiStreamOut",           3, w32_mmRet0);
  reg32_custom("winmm.dll", "midiStreamProperty",      3, w32_mmRet0);
  reg32_custom("winmm.dll", "midiStreamRestart",       1, w32_mmRet0);
  reg32_custom("winmm.dll", "midiStreamStop",          1, w32_mmRet0);
  reg32_custom("winmm.dll", "midiStreamPause",         1, w32_mmRet0);
  reg32_custom("winmm.dll", "midiStreamPosition",      3, w32_mmRet0);
  reg32_custom("winmm.dll", "joyGetNumDevs",  0, w32_joyGetNumDevs);
  reg32_custom("winmm.dll", "joyGetDevCapsW", 3, w32_joyGetDevCapsW);
  reg32_custom("winmm.dll", "joyGetDevCapsA", 3, w32_joyGetDevCapsW);
  reg32_custom("winmm.dll", "joyGetPos",      2, w32_joyGetPos);
  reg32_custom("winmm.dll", "joyGetPosEx",    2, w32_joyGetPosEx);
  reg32_custom("winmm.dll", "mmioStringToFOURCCW", 2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    if (!a[0]) return 0;
    const auto* w = static_cast<const char16_t*>(p32(a[0]));
    bool upper = (a[1] & 0x10u /*MMIO_TOUPPER*/) != 0;
    uint8_t ch[4] = {' ', ' ', ' ', ' '};
    for (int i = 0; i < 4 && w[i]; ++i) {
      uint8_t c = static_cast<uint8_t>(w[i] & 0xFFu);
      if (upper && c >= 'a' && c <= 'z') c = static_cast<uint8_t>(c - 32);
      ch[i] = c;
    }
    return static_cast<uint32_t>(ch[0]) | (static_cast<uint32_t>(ch[1]) << 8) |
           (static_cast<uint32_t>(ch[2]) << 16) | (static_cast<uint32_t>(ch[3]) << 24);
  });
}

} // namespace urn::win32
