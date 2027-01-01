#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "runtime/win32_types.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/win32_ctx.hpp"
#include "cpu/win32_thunk.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace urn::win32 {

namespace {

// DirectShow Graph / Control / Seeking / Event / Audio / VideoWindow 32-bit COM objects
struct DShowGraph32;

struct DShowSubObj32 {
  uint32_t vtbl32 = 0;
  DShowGraph32* graph = nullptr;
};

struct DShowEvent {
  int32_t  code = 0;
  uint32_t p1 = 0;
  uint32_t p2 = 0;
};

struct DShowSample32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  uint8_t* buf = nullptr;
  int32_t  capacity = 0;
  int32_t  actual_len = 0;
  int64_t  t_start = 0;
  int64_t  t_end = 0;
};

struct DShowGraph32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  std::mutex mtx;
  std::mutex ev_mtx;
  std::deque<DShowEvent> events;
  std::string file_path;
  std::vector<uint8_t> mem_stream;
  size_t mem_pos = 0;
  AVIOContext* avio = nullptr;
  AVFormatContext* fmt = nullptr;
  AVCodecContext* vdec = nullptr;
  AVCodecContext* adec = nullptr;
  SwsContext* sws = nullptr;
  SwrContext* swr = nullptr;
  int vstream = -1;
  int astream = -1;
  int width = 0, height = 0;
  double avg_frame_sec = 1.0 / 30.0;
  int64_t duration_100ns = 0;
  int64_t pos_100ns = 0;
  std::atomic<int64_t> seek_req_100ns{-1};
  int32_t state = 0; // 0=Stopped, 1=Paused, 2=Running
  int32_t volume_mb = 0;
  int32_t balance = 0;
  uint32_t notify_hwnd = 0;
  uint32_t notify_msg = 0;
  uint32_t notify_lparam = 0;
  uint32_t owner_hwnd = 0;
  std::atomic<bool> stop_thread{false};
  std::atomic<bool> completed{false};
  uint32_t event_h32 = 0;
  SDL_AudioStream* audio_stream = nullptr;
  std::thread decode_thread;

  // Guest-provided filters (e.g. KirikiriZ krmovie Stream Reader + Buffer Renderer)
  uint32_t guest_src_filter = 0;
  uint32_t guest_async_reader = 0;
  uint32_t guest_buf_renderer = 0;
  uint32_t guest_buf_in_pin = 0;
  uint32_t guest_buf_mem_pin = 0;
  uint32_t guest_allocator = 0;
  bool     buf_renderer_connected = false;
  DShowSample32* sample32 = nullptr;
  std::vector<std::pair<std::string, uint32_t>> added_filters;

  DShowSubObj32 media_ctrl{};
  DShowSubObj32 media_seek{};
  DShowSubObj32 media_pos{};
  DShowSubObj32 media_event{};
  DShowSubObj32 media_evsink{};
  DShowSubObj32 basic_audio{};
  DShowSubObj32 basic_video{};
  DShowSubObj32 video_win{};
};

uint32_t call_com32(uint32_t obj32, size_t slot, const uint32_t* extra_args, size_t n_extra) {
  if (!obj32) return 0x80004003u;
  uint32_t vtbl32 = *static_cast<const uint32_t*>(p32(obj32));
  if (!vtbl32) return 0x80004003u;
  uint32_t fn32 = static_cast<const uint32_t*>(p32(vtbl32))[slot];
  if (!fn32) return 0x80004001u;
  uint32_t args[10]{};
  args[0] = obj32;
  for (size_t i = 0; i < n_extra && i < 9; ++i) args[i + 1] = extra_args[i];
  return cpu::call_guest32(fn32, args, n_extra + 1);
}

uint32_t build_dshow_vtbl(const char* iface, int num_slots,
                          const std::vector<std::pair<int, std::pair<uint32_t, Custom32Fn>>>& methods) {
  auto* v = static_cast<uint32_t*>(low32_calloc(static_cast<size_t>(num_slots), sizeof(uint32_t)));
  for (int i = 0; i < num_slots; ++i) {
    std::string nm = std::string("__dsg_") + iface + "_slot" + std::to_string(i);
    v[i] = to32(resolve_wow32_import("quartz.dll", nm, 0, false, true));
  }
  for (const auto& [slot, spec] : methods) {
    std::string nm = std::string("__dsg_") + iface + "_m" + std::to_string(slot);
    reg32_custom("quartz.dll", nm, spec.first, spec.second);
    v[slot] = to32(resolve_wow32_import("quartz.dll", nm, 0, false, true));
  }
  return to32(v);
}

DShowGraph32* graph_from_any(uint32_t self32) {
  // Both DShowGraph32 (offset 0 = vtbl_graph) and DShowSubObj32 (offset 4 = graph*) are distinguished cleanly
  auto* sub = static_cast<DShowSubObj32*>(p32(self32));
  return sub ? sub->graph : nullptr;
}

uint32_t get_vtbl_dsg_ctrl();
uint32_t get_vtbl_dsg_seek();
uint32_t get_vtbl_dsg_event();
uint32_t get_vtbl_dsg_audio();
uint32_t get_vtbl_dsg_vwin();

uint32_t dsg_qi_common(DShowGraph32* g, const uint32_t* a) {
  if (!g || !a[2]) return 0x80004003u;
  const auto* iid = static_cast<const uint32_t*>(p32(a[1]));
  if (!iid) return 0x80004002u;
  uint32_t d1 = iid[0];
  // IUnknown (00000000) / IFilterGraph (56a8689f) / IGraphBuilder (56a868a9) / IFilterGraph2 (36b73882)
  if (d1 == 0x00000000u || d1 == 0x56a8689fu || d1 == 0x56a868a9u || d1 == 0x36b73882u) {
    g->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(g);
    return 0;
  }
  // IMediaControl (56a868b1)
  if (d1 == 0x56a868b1u) {
    g->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(&g->media_ctrl);
    return 0;
  }
  // IMediaSeeking (36b73880)
  if (d1 == 0x36b73880u) {
    g->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(&g->media_seek);
    return 0;
  }
  // IMediaPosition (56a868b2)
  if (d1 == 0x56a868b2u) {
    g->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(&g->media_pos);
    return 0;
  }
  // IMediaEvent (56a868b6) / IMediaEventEx (56a868c0)
  if (d1 == 0x56a868b6u || d1 == 0x56a868c0u) {
    g->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(&g->media_event);
    return 0;
  }
  // IMediaEventSink (56a868a2)
  if (d1 == 0x56a868a2u) {
    g->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(&g->media_evsink);
    return 0;
  }
  // IBasicAudio (56a868b3)
  if (d1 == 0x56a868b3u) {
    g->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(&g->basic_audio);
    return 0;
  }
  // IVideoWindow (56a868b4)
  if (d1 == 0x56a868b4u) {
    g->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(&g->video_win);
    return 0;
  }
  // IBasicVideo (56a868b5) / IBasicVideo2 (329bb360)
  if (d1 == 0x56a868b5u || d1 == 0x329bb360u) {
    g->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(&g->basic_video);
    return 0;
  }
  URN_INFO("dshow", "FilterGraph::QueryInterface unknown IID={%08x-%04x-%04x-...} -> E_NOINTERFACE",
           d1, iid[1] & 0xFFFFu, iid[1] >> 16);
  *static_cast<uint32_t*>(p32(a[2])) = 0;
  return 0x80004002u; // E_NOINTERFACE
}

// Persistent single SDL3 playback device shared across all DirectShow audio streams.
// Prevents PipeWire/AAudio device-open/close churn and concurrent SDL_InitSubSystem /
// SDL_DestroyAudioStream races when games play rapid overlapping voice/SE clips via DirectShow.
std::mutex g_dshow_audio_mtx;
SDL_AudioDeviceID g_dshow_audio_dev = 0;
SDL_AudioSpec g_dshow_audio_dev_spec{SDL_AUDIO_S16, 2, 48000};

float dshow_mb_to_gain(int32_t vol_mb) {
  if (vol_mb <= -10000) return 0.0f;
  if (vol_mb >= 0) return 1.0f;
  return std::pow(10.0f, static_cast<float>(vol_mb) / 2000.0f);
}

SDL_AudioStream* create_dshow_audio_stream(int32_t vol_mb) {
  std::lock_guard<std::mutex> lk(g_dshow_audio_mtx);
  SDL_AudioSpec src_spec{SDL_AUDIO_S16, 2, 48000};
  if (g_dshow_audio_dev == 0) {
    if (!SDL_WasInit(SDL_INIT_AUDIO)) SDL_InitSubSystem(SDL_INIT_AUDIO);
    g_dshow_audio_dev = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &src_spec);
    if (g_dshow_audio_dev != 0) {
      SDL_AudioSpec got{};
      if (SDL_GetAudioDeviceFormat(g_dshow_audio_dev, &got, nullptr) && got.freq > 0 && got.channels > 0) {
        g_dshow_audio_dev_spec = got;
      } else {
        g_dshow_audio_dev_spec = src_spec;
      }
      SDL_ResumeAudioDevice(g_dshow_audio_dev);
    }
  }
  if (g_dshow_audio_dev == 0) return nullptr;
  SDL_AudioStream* s = SDL_CreateAudioStream(&src_spec, &g_dshow_audio_dev_spec);
  if (!s) return nullptr;
  SDL_SetAudioStreamGain(s, dshow_mb_to_gain(vol_mb));
  if (!SDL_BindAudioStream(g_dshow_audio_dev, s)) {
    SDL_DestroyAudioStream(s);
    return nullptr;
  }
  return s;
}

void destroy_dshow_audio_stream(SDL_AudioStream*& s) {
  std::lock_guard<std::mutex> lk(g_dshow_audio_mtx);
  if (!s) return;
  SDL_UnbindAudioStream(s);
  SDL_DestroyAudioStream(s);
  s = nullptr;
}

void destroy_dshow_graph(DShowGraph32* g) {
  g->stop_thread.store(true);
  if (g->decode_thread.joinable()) g->decode_thread.join();
  if (g->vstream >= 0) clear_gdi_video_overlay();
  if (g->guest_allocator) {
    call_com32(g->guest_allocator, 6 /*Decommit*/, nullptr, 0);
    call_com32(g->guest_allocator, 2 /*Release*/, nullptr, 0);
  }
  for (auto& [nm, flt32] : g->added_filters) {
    if (flt32) call_com32(flt32, 2 /*Release*/, nullptr, 0);
  }
  g->added_filters.clear();
  if (g->guest_buf_mem_pin) call_com32(g->guest_buf_mem_pin, 2, nullptr, 0);
  if (g->guest_buf_in_pin)  call_com32(g->guest_buf_in_pin, 2, nullptr, 0);
  if (g->guest_async_reader) call_com32(g->guest_async_reader, 2, nullptr, 0);
  if (g->sample32) {
    if (g->sample32->buf) low32_free(g->sample32->buf);
    g->sample32->~DShowSample32();
    low32_free(g->sample32);
    g->sample32 = nullptr;
  }
  destroy_dshow_audio_stream(g->audio_stream);
  if (g->sws) sws_freeContext(g->sws);
  if (g->swr) swr_free(&g->swr);
  if (g->vdec) avcodec_free_context(&g->vdec);
  if (g->adec) avcodec_free_context(&g->adec);
  if (g->fmt) avformat_close_input(&g->fmt);
  if (g->avio) {
    av_freep(&g->avio->buffer);
    avio_context_free(&g->avio);
  }
  g->~DShowGraph32();
  low32_free(g);
}

uint32_t dsg_QI(const uint32_t* a, cpu::Guest32Regs*) {
  return dsg_qi_common(static_cast<DShowGraph32*>(p32(a[0])), a);
}
uint32_t dsg_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<DShowGraph32*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t dsg_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = static_cast<DShowGraph32*>(p32(a[0]));
  uint32_t r = g->refs.fetch_sub(1) - 1;
  if (r == 0) destroy_dshow_graph(g);
  return r;
}

uint32_t dsg_sub_QI(const uint32_t* a, cpu::Guest32Regs*) {
  return dsg_qi_common(graph_from_any(a[0]), a);
}
uint32_t dsg_sub_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  return g ? (g->refs.fetch_add(1) + 1) : 1;
}
uint32_t dsg_sub_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (!g) return 0;
  uint32_t r = g->refs.fetch_sub(1) - 1;
  if (r == 0) destroy_dshow_graph(g);
  return r;
}

// IGraphBuilder / IFilterGraph2 / VMR-7 / VMR-9 / EVR / IBaseFilter / IEnumPins / IPin
struct DShowFilter32;
uint32_t create_dshow_base_filter32(DShowGraph32* g, bool is_source);

struct DShowPin32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  DShowFilter32* filter = nullptr;
  uint32_t dir = 1; // 0=PINDIR_INPUT, 1=PINDIR_OUTPUT
  uint32_t connected_to = 0;
};

struct DShowEnumPins32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  DShowFilter32* filter = nullptr;
  int idx = 0;
};

struct DShowFilterSub32 {
  uint32_t vtbl32 = 0;
  DShowFilter32* flt = nullptr;
};

struct DShowFilter32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  DShowGraph32* graph = nullptr;
  bool is_source = false;
  uint32_t render_mode = 2; // VMRMode_Windowless
  uint32_t clip_hwnd = 0;
  DShowPin32* pins[3]{};
  int num_pins = 0;
  DShowFilterSub32 vmr_cfg{};
  DShowFilterSub32 vmr_wc{};
  DShowFilterSub32 mf_svc{};
  DShowFilterSub32 evr_disp{};
  DShowFilterSub32 stream_sel{};
};

uint32_t dsg_ok0(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t get_vtbl_ds_flt();
uint32_t get_vtbl_ds_pin();

// --- 32-bit IMediaSample COM object (delivers decoded BGRA32 frames to Buffer Renderer) ---
uint32_t smp_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  static_cast<DShowSample32*>(p32(a[0]))->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t smp_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<DShowSample32*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t smp_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<DShowSample32*>(p32(a[0]));
  return s->refs.fetch_sub(1) - 1; // owned by DShowGraph32::sample32
}
uint32_t smp_GetPointer(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<DShowSample32*>(p32(a[0]));
  if (!a[1]) return 0x80004003u;
  *static_cast<uint32_t*>(p32(a[1])) = to32(s->buf);
  return 0;
}
uint32_t smp_GetSize(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<DShowSample32*>(p32(a[0]))->capacity);
}
uint32_t smp_GetTime(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<DShowSample32*>(p32(a[0]));
  if (a[1]) std::memcpy(p32(a[1]), &s->t_start, 8);
  if (a[2]) std::memcpy(p32(a[2]), &s->t_end, 8);
  return 0;
}
uint32_t smp_SetTime(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<DShowSample32*>(p32(a[0]));
  if (a[1]) std::memcpy(&s->t_start, p32(a[1]), 8);
  if (a[2]) std::memcpy(&s->t_end, p32(a[2]), 8);
  return 0;
}
uint32_t smp_IsFalse(const uint32_t*, cpu::Guest32Regs*) { return 1u; } // S_FALSE
uint32_t smp_GetActualLen(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<DShowSample32*>(p32(a[0]))->actual_len);
}
uint32_t smp_SetActualLen(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<DShowSample32*>(p32(a[0]))->actual_len = static_cast<int32_t>(a[1]);
  return 0;
}
uint32_t smp_GetMediaType(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  return 1u; // S_FALSE (no format change)
}
uint32_t get_vtbl_ds_sample() {
  static uint32_t s_v = build_dshow_vtbl("sample", 19, {
    {0,{3,smp_QI}}, {1,{1,smp_AddRef}}, {2,{1,smp_Release}},
    {3,{2,smp_GetPointer}}, {4,{1,smp_GetSize}}, {5,{3,smp_GetTime}}, {6,{3,smp_SetTime}},
    {7,{1,dsg_ok0}}, {8,{2,dsg_ok0}}, {9,{1,smp_IsFalse}}, {10,{2,dsg_ok0}},
    {11,{1,smp_GetActualLen}}, {12,{2,smp_SetActualLen}},
    {13,{2,smp_GetMediaType}}, {14,{2,dsg_ok0}},
    {15,{1,smp_IsFalse}}, {16,{2,dsg_ok0}}, {17,{3,smp_GetTime}}, {18,{3,dsg_ok0}},
  });
  return s_v;
}

// --- Shared FFmpeg stream setup + custom AVIOContext for guest IAsyncReader ---
void init_ffmpeg_streams(DShowGraph32* g) {
  avformat_find_stream_info(g->fmt, nullptr);
  if (g->fmt->duration > 0) {
    g->duration_100ns = g->fmt->duration * 10;
  }
  for (unsigned i = 0; i < g->fmt->nb_streams; ++i) {
    auto* st = g->fmt->streams[i];
    auto* par = st->codecpar;
    if (par->codec_type == AVMEDIA_TYPE_VIDEO && g->vstream < 0) {
      g->vstream = static_cast<int>(i);
      g->width = par->width;
      g->height = par->height;
      AVRational fr = av_guess_frame_rate(g->fmt, st, nullptr);
      if (fr.num > 0 && fr.den > 0) {
        g->avg_frame_sec = static_cast<double>(fr.den) / static_cast<double>(fr.num);
      }
      const AVCodec* dec = avcodec_find_decoder(par->codec_id);
      if (dec) {
        g->vdec = avcodec_alloc_context3(dec);
        avcodec_parameters_to_context(g->vdec, par);
        avcodec_open2(g->vdec, dec, nullptr);
      }
    } else if (par->codec_type == AVMEDIA_TYPE_AUDIO && g->astream < 0) {
      g->astream = static_cast<int>(i);
      const AVCodec* dec = avcodec_find_decoder(par->codec_id);
      if (dec) {
        g->adec = avcodec_alloc_context3(dec);
        avcodec_parameters_to_context(g->adec, par);
        avcodec_open2(g->adec, dec, nullptr);
      }
    }
  }
  URN_INFO("dshow", "FFmpeg opened DirectShow media (%dx%d, %.2f fps, dur=%.2fs, v=%d, a=%d)",
           g->width, g->height, (g->avg_frame_sec > 0.0 ? 1.0 / g->avg_frame_sec : 30.0),
           static_cast<double>(g->duration_100ns) / 1e7, g->vstream, g->astream);
}

int avio_mem_read(void* opaque, uint8_t* buf, int buf_size) {
  auto* g = static_cast<DShowGraph32*>(opaque);
  if (!g || g->mem_pos >= g->mem_stream.size()) return AVERROR_EOF;
  size_t avail = g->mem_stream.size() - g->mem_pos;
  size_t n = std::min<size_t>(static_cast<size_t>(buf_size), avail);
  std::memcpy(buf, g->mem_stream.data() + g->mem_pos, n);
  g->mem_pos += n;
  return static_cast<int>(n);
}

int64_t avio_mem_seek(void* opaque, int64_t offset, int whence) {
  auto* g = static_cast<DShowGraph32*>(opaque);
  if (!g) return -1;
  if (whence == AVSEEK_SIZE) return static_cast<int64_t>(g->mem_stream.size());
  int64_t base = (whence == SEEK_CUR) ? static_cast<int64_t>(g->mem_pos)
               : (whence == SEEK_END) ? static_cast<int64_t>(g->mem_stream.size()) : 0;
  int64_t np = base + offset;
  if (np < 0 || np > static_cast<int64_t>(g->mem_stream.size())) return -1;
  g->mem_pos = static_cast<size_t>(np);
  return np;
}

bool open_ffmpeg_from_async_reader(DShowGraph32* g, uint32_t async_reader32) {
  if (!g || !async_reader32 || g->fmt) return g && g->fmt != nullptr;
  auto* lens = static_cast<int64_t*>(low32_calloc(2, sizeof(int64_t)));
  uint32_t len_args[2] = {to32(&lens[0]), to32(&lens[1])};
  uint32_t hr = call_com32(async_reader32, 8 /*IAsyncReader::Length*/, len_args, 2);
  int64_t total = (hr == 0) ? lens[0] : 0;
  low32_free(lens);
  if (total <= 0 || total > 256LL * 1024 * 1024) {
    URN_WARN("dshow", "IAsyncReader::Length returned hr=0x%x total=%lld", hr, static_cast<long long>(total));
    return false;
  }

  g->mem_stream.resize(static_cast<size_t>(total));
  constexpr size_t kChunk = 256 * 1024;
  auto* tmp = static_cast<uint8_t*>(low32_malloc(kChunk));
  if (!tmp) { g->mem_stream.clear(); return false; }

  int64_t pos = 0;
  while (pos < total) {
    uint32_t req = static_cast<uint32_t>(std::min<int64_t>(kChunk, total - pos));
    uint32_t sr_args[4] = {
      static_cast<uint32_t>(pos & 0xFFFFFFFFULL),
      static_cast<uint32_t>(static_cast<uint64_t>(pos) >> 32),
      req, to32(tmp)
    };
    uint32_t rhr = call_com32(async_reader32, 7 /*IAsyncReader::SyncRead*/, sr_args, 4);
    if (rhr != 0) break;
    std::memcpy(g->mem_stream.data() + pos, tmp, req);
    pos += req;
  }
  low32_free(tmp);
  if (pos < 64) { g->mem_stream.clear(); return false; }
  g->mem_stream.resize(static_cast<size_t>(pos));
  g->mem_pos = 0;

  auto* avio_buf = static_cast<uint8_t*>(av_malloc(65536));
  g->avio = avio_alloc_context(avio_buf, 65536, 0, g, &avio_mem_read, nullptr, &avio_mem_seek);
  g->fmt = avformat_alloc_context();
  g->fmt->pb = g->avio;
  g->fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
  if (avformat_open_input(&g->fmt, "", nullptr, nullptr) < 0) {
    URN_WARN("dshow", "FFmpeg failed to probe IAsyncReader stream (%lld bytes)", static_cast<long long>(pos));
    g->fmt = nullptr;
    return false;
  }
  init_ffmpeg_streams(g);
  return true;
}

void try_connect_buffer_renderer(DShowGraph32* g, uint32_t upstream_pin32) {
  if (!g || g->buf_renderer_connected || !g->guest_buf_in_pin || !g->fmt || g->width <= 0 || g->height <= 0) return;

  // Build 32-bit AM_MEDIA_TYPE (72 bytes) + VIDEOINFOHEADER (88 bytes) in <2 GB memory
  struct VIDEOINFOHEADER32 {
    int32_t  rcSource[4];
    int32_t  rcTarget[4];
    uint32_t dwBitRate;
    uint32_t dwBitErrorRate;
    int64_t  AvgTimePerFrame;
    // BITMAPINFOHEADER (40 bytes)
    uint32_t biSize;
    int32_t  biWidth;
    int32_t  biHeight;
    uint16_t biPlanes;
    uint16_t biBitCount;
    uint32_t biCompression;
    uint32_t biSizeImage;
    int32_t  biXPelsPerMeter;
    int32_t  biYPelsPerMeter;
    uint32_t biClrUsed;
    uint32_t biClrImportant;
  };
  struct AM_MEDIA_TYPE32 {
    uint8_t  majortype[16];
    uint8_t  subtype[16];
    uint32_t bFixedSizeSamples;
    uint32_t bTemporalCompression;
    uint32_t lSampleSize;
    uint8_t  formattype[16];
    uint32_t pUnk;
    uint32_t cbFormat;
    uint32_t pbFormat;
  };
  static_assert(sizeof(VIDEOINFOHEADER32) == 88);
  static_assert(sizeof(AM_MEDIA_TYPE32) == 72);

  // Standard DirectShow GUIDs (little-endian raw bytes)
  static const uint8_t kMajorVideo[16] = {0x76,0x69,0x64,0x73, 0x00,0x00, 0x10,0x00, 0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71};
  static const uint8_t kSubRGB32[16]   = {0x7e,0xeb,0x36,0xe4, 0x4f,0x52, 0xce,0x11, 0x9f,0x53,0x00,0x20,0xaf,0x0b,0xa7,0x70};
  static const uint8_t kFmtVideo[16]   = {0x80,0x9f,0x58,0x05, 0x56,0xc3, 0xce,0x11, 0xbf,0x01,0x00,0xaa,0x00,0x55,0x59,0x5a};

  auto* vih = static_cast<VIDEOINFOHEADER32*>(low32_calloc(1, sizeof(VIDEOINFOHEADER32)));
  auto* mt  = static_cast<AM_MEDIA_TYPE32*>(low32_calloc(1, sizeof(AM_MEDIA_TYPE32)));
  uint32_t img_bytes = static_cast<uint32_t>(g->width) * static_cast<uint32_t>(g->height) * 4u;
  vih->rcSource[2] = g->width;  vih->rcSource[3] = g->height;
  vih->rcTarget[2] = g->width;  vih->rcTarget[3] = g->height;
  vih->AvgTimePerFrame = static_cast<int64_t>(std::llround(g->avg_frame_sec * 1e7));
  vih->biSize = 40;
  vih->biWidth = g->width;
  vih->biHeight = g->height; // positive = bottom-up RGB32 DIB (matches KirikiriZ CBufferRenderer)
  vih->biPlanes = 1;
  vih->biBitCount = 32;
  vih->biCompression = 0; // BI_RGB
  vih->biSizeImage = img_bytes;

  std::memcpy(mt->majortype, kMajorVideo, 16);
  std::memcpy(mt->subtype, kSubRGB32, 16);
  std::memcpy(mt->formattype, kFmtVideo, 16);
  mt->bFixedSizeSamples = 1;
  mt->lSampleSize = img_bytes;
  mt->cbFormat = sizeof(VIDEOINFOHEADER32);
  mt->pbFormat = to32(vih);

  uint32_t peer = upstream_pin32;
  if (!peer) {
    uint32_t f32 = create_dshow_base_filter32(g, true);
    auto* f = static_cast<DShowFilter32*>(p32(f32));
    peer = (f->num_pins > 0) ? to32(f->pins[0]) : 0;
  }
  uint32_t rc_args[2] = {peer, to32(mt)};
  uint32_t hr = call_com32(g->guest_buf_in_pin, 4 /*IPin::ReceiveConnection*/, rc_args, 2);
  URN_INFO("dshow", "BufferRenderer::ReceiveConnection(%dx%d RGB32) -> hr=0x%x", g->width, g->height, hr);
  if (hr == 0) {
    g->buf_renderer_connected = true;
    // Negotiate BufferRenderer's IMemAllocator so decoded frames write straight into its BackBuffer!
    if (g->guest_buf_mem_pin && !g->guest_allocator) {
      auto* out_alloc = static_cast<uint32_t*>(low32_calloc(1, 4));
      uint32_t ga_arg[1] = {to32(out_alloc)};
      if (call_com32(g->guest_buf_mem_pin, 3 /*IMemInputPin::GetAllocator*/, ga_arg, 1) == 0 && *out_alloc) {
        g->guest_allocator = *out_alloc;
        auto* props = static_cast<int32_t*>(low32_calloc(8, sizeof(int32_t)));
        props[0] = 1; // cBuffers
        props[1] = static_cast<int32_t>(img_bytes); // cbBuffer
        props[2] = 1; // cbAlign
        props[3] = 0; // cbPrefix
        uint32_t sp_args[2] = {to32(&props[0]), to32(&props[4])};
        uint32_t sp_hr = call_com32(g->guest_allocator, 3 /*SetProperties*/, sp_args, 2);
        uint32_t na_args[2] = {g->guest_allocator, 0};
        call_com32(g->guest_buf_mem_pin, 4 /*NotifyAllocator*/, na_args, 2);
        URN_INFO("dshow", "Bound BufferRenderer IMemAllocator=0x%08x (SetProperties hr=0x%x cb=%d)",
                 g->guest_allocator, sp_hr, props[5]);
        low32_free(props);
      }
      low32_free(out_alloc);
    }
  }
  low32_free(mt);
  low32_free(vih);
}

void inspect_guest_filter_pins(DShowGraph32* g, uint32_t flt32) {
  static const uint8_t kIidAsyncReader[16] = {0xaa,0x68,0xa8,0x56, 0xd4,0x0a, 0xce,0x11, 0xb0,0x3a,0x00,0x20,0xaf,0x0b,0xa7,0x70};
  static const uint8_t kIidMemInputPin[16] = {0x9d,0x68,0xa8,0x56, 0xd4,0x0a, 0xce,0x11, 0xb0,0x3a,0x00,0x20,0xaf,0x0b,0xa7,0x70};

  auto* out_enum = static_cast<uint32_t*>(low32_calloc(1, 4));
  uint32_t ep_arg[1] = {to32(out_enum)};
  uint32_t hr = call_com32(flt32, 10 /*IBaseFilter::EnumPins*/, ep_arg, 1);
  uint32_t enum32 = (hr == 0) ? *out_enum : 0;
  low32_free(out_enum);
  if (!enum32) return;

  auto* pin_slot = static_cast<uint32_t*>(low32_calloc(2, 4));
  auto* iid_buf  = static_cast<uint8_t*>(low32_calloc(1, 16));
  auto* qi_out   = static_cast<uint32_t*>(low32_calloc(1, 4));

  for (int i = 0; i < 8; ++i) {
    pin_slot[0] = 0; pin_slot[1] = 0;
    uint32_t nx_args[3] = {1u, to32(&pin_slot[0]), to32(&pin_slot[1])};
    if (call_com32(enum32, 3 /*IEnumPins::Next*/, nx_args, 3) != 0 || !pin_slot[0]) break;
    uint32_t pin32 = pin_slot[0];

    if (!g->guest_async_reader) {
      std::memcpy(iid_buf, kIidAsyncReader, 16);
      *qi_out = 0;
      uint32_t qa[2] = {to32(iid_buf), to32(qi_out)};
      if (call_com32(pin32, 0 /*QI*/, qa, 2) == 0 && *qi_out) {
        g->guest_src_filter = flt32;
        g->guest_async_reader = *qi_out;
        URN_INFO("dshow", "Bound guest IAsyncReader=0x%08x from filter 0x%08x", g->guest_async_reader, flt32);
        open_ffmpeg_from_async_reader(g, g->guest_async_reader);
      }
    }
    if (!g->guest_buf_mem_pin) {
      std::memcpy(iid_buf, kIidMemInputPin, 16);
      *qi_out = 0;
      uint32_t qa[2] = {to32(iid_buf), to32(qi_out)};
      if (call_com32(pin32, 0 /*QI*/, qa, 2) == 0 && *qi_out) {
        g->guest_buf_renderer = flt32;
        g->guest_buf_in_pin = pin32;
        call_com32(pin32, 1 /*AddRef*/, nullptr, 0);
        g->guest_buf_mem_pin = *qi_out;
        URN_INFO("dshow", "Bound guest BufferRenderer IMemInputPin=0x%08x (pin=0x%08x)", g->guest_buf_mem_pin, pin32);
      }
    }
    call_com32(pin32, 2 /*Release*/, nullptr, 0);
  }

  low32_free(qi_out);
  low32_free(iid_buf);
  low32_free(pin_slot);
  call_com32(enum32, 2 /*Release*/, nullptr, 0);
}

struct DShowEnumFilters32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  std::vector<uint32_t> items;
  size_t idx = 0;
};

uint32_t eflt_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  static_cast<DShowEnumFilters32*>(p32(a[0]))->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t eflt_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<DShowEnumFilters32*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t eflt_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* e = static_cast<DShowEnumFilters32*>(p32(a[0]));
  uint32_t r = e->refs.fetch_sub(1) - 1;
  if (r == 0) {
    for (uint32_t f : e->items) { if (f) call_com32(f, 2 /*Release*/, nullptr, 0); }
    e->~DShowEnumFilters32();
    low32_free(e);
  }
  return r;
}
uint32_t eflt_Next(const uint32_t* a, cpu::Guest32Regs*) {
  auto* e = static_cast<DShowEnumFilters32*>(p32(a[0]));
  if (a[1] == 0 || !a[2] || e->idx >= e->items.size()) {
    if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0;
    return 1u; // S_FALSE
  }
  auto* out = static_cast<uint32_t*>(p32(a[2]));
  uint32_t fetched = 0;
  while (fetched < a[1] && e->idx < e->items.size()) {
    uint32_t f = e->items[e->idx++];
    call_com32(f, 1 /*AddRef*/, nullptr, 0);
    out[fetched++] = f;
  }
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = fetched;
  return (fetched == a[1]) ? 0u : 1u;
}
uint32_t eflt_Reset(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<DShowEnumFilters32*>(p32(a[0]))->idx = 0;
  return 0;
}
uint32_t get_vtbl_ds_eflt() {
  static uint32_t s_v = build_dshow_vtbl("eflt", 7, {
    {0,{3,eflt_QI}}, {1,{1,eflt_AddRef}}, {2,{1,eflt_Release}},
    {3,{4,eflt_Next}}, {4,{2,dsg_ok0}}, {5,{1,eflt_Reset}}, {6,{2,dsg_ok0}},
  });
  return s_v;
}

uint32_t dsg_AddFilter(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = static_cast<DShowGraph32*>(p32(a[0]));
  std::string nm = wstr32_to_utf8(a[2]);
  URN_INFO("dshow", "IGraphBuilder::AddFilter(filter=0x%08x, name='%s')", a[1], nm.c_str());
  if (a[1] && g) {
    call_com32(a[1], 1 /*AddRef*/, nullptr, 0);
    g->added_filters.emplace_back(nm, a[1]);
    uint32_t vtbl = *static_cast<const uint32_t*>(p32(a[1]));
    if (vtbl == get_vtbl_ds_flt()) {
      static_cast<DShowFilter32*>(p32(a[1]))->graph = g;
    } else {
      // Guest filter (e.g. krmovie Stream Reader / Buffer Renderer): join graph & inspect pins
      uint32_t jg_args[2] = {a[0], a[2]};
      call_com32(a[1], 13 /*IBaseFilter::JoinFilterGraph*/, jg_args, 2);
      inspect_guest_filter_pins(g, a[1]);
    }
  }
  return 0; // S_OK
}
uint32_t dsg_RemoveFilter(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = static_cast<DShowGraph32*>(p32(a[0]));
  if (g && a[1]) {
    for (auto it = g->added_filters.begin(); it != g->added_filters.end(); ++it) {
      if (it->second == a[1]) {
        call_com32(it->second, 2 /*Release*/, nullptr, 0);
        g->added_filters.erase(it);
        break;
      }
    }
  }
  return 0;
}
uint32_t dsg_EnumFilters(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = static_cast<DShowGraph32*>(p32(a[0]));
  if (!g || !a[1]) return 0x80004003u;
  auto* e = new (low32_calloc(1, sizeof(DShowEnumFilters32))) DShowEnumFilters32();
  e->vtbl32 = get_vtbl_ds_eflt();
  for (const auto& [nm, f] : g->added_filters) {
    if (f) {
      call_com32(f, 1 /*AddRef*/, nullptr, 0);
      e->items.push_back(f);
    }
  }
  *static_cast<uint32_t*>(p32(a[1])) = to32(e);
  return 0;
}
uint32_t dsg_FindFilterByName(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = static_cast<DShowGraph32*>(p32(a[0]));
  if (!g || !a[2]) return 0x80004003u;
  std::string want = utf::ascii_lower(wstr32_to_utf8(a[1]));
  for (const auto& [nm, f] : g->added_filters) {
    if (utf::ascii_lower(nm) == want) {
      call_com32(f, 1 /*AddRef*/, nullptr, 0);
      *static_cast<uint32_t*>(p32(a[2])) = f;
      return 0;
    }
  }
  *static_cast<uint32_t*>(p32(a[2])) = 0;
  return 0x80040216u; // VFW_E_NOT_FOUND
}
uint32_t dsg_Connect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = static_cast<DShowGraph32*>(p32(a[0]));
  uint32_t p_out = a[1], p_in = a[2];
  if (p_out && *static_cast<const uint32_t*>(p32(p_out)) == get_vtbl_ds_pin()) {
    static_cast<DShowPin32*>(p32(p_out))->connected_to = p_in;
  }
  if (p_in && *static_cast<const uint32_t*>(p32(p_in)) == get_vtbl_ds_pin()) {
    static_cast<DShowPin32*>(p32(p_in))->connected_to = p_out;
  }
  if (g && g->guest_buf_in_pin && p_in == g->guest_buf_in_pin) {
    try_connect_buffer_renderer(g, p_out);
  }
  return 0;
}
uint32_t dsg_Render(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = static_cast<DShowGraph32*>(p32(a[0]));
  URN_INFO("dshow", "IGraphBuilder::Render(pin=0x%08x)", a[1]);
  if (g && g->guest_buf_in_pin && !g->buf_renderer_connected) {
    try_connect_buffer_renderer(g, a[1]);
  }
  return 0;
}
uint32_t dsg_RenderEx(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = static_cast<DShowGraph32*>(p32(a[0]));
  URN_INFO("dshow", "IFilterGraph2::RenderEx(pin=0x%08x, flags=0x%x)", a[1], a[2]);
  if (g && g->guest_buf_in_pin && !g->buf_renderer_connected) {
    try_connect_buffer_renderer(g, a[1]);
  }
  return 0;
}
uint32_t dsg_RenderFile(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = static_cast<DShowGraph32*>(p32(a[0]));
  if (!a[1]) return 0x80070057u;
  auto* ws = static_cast<LPCWSTR>(p32(a[1]));
  std::string wp = utf::wstr_to_utf8(ws);
  auto hp = Runtime::instance().vfs.to_host_path(wp);
  g->file_path = hp.string();
  URN_INFO("dshow", "IGraphBuilder::RenderFile('%s' -> '%s')", wp.c_str(), g->file_path.c_str());

  if (avformat_open_input(&g->fmt, g->file_path.c_str(), nullptr, nullptr) < 0) {
    URN_WARN("dshow", "FFmpeg failed to open '%s'", g->file_path.c_str());
    return 0x80040218u; // VFW_E_CANNOT_RENDER
  }
  init_ffmpeg_streams(g);
  return 0; // S_OK
}

void push_dshow_event(DShowGraph32* g, int32_t code, uint32_t p1, uint32_t p2) {
  if (!g) return;
  {
    std::lock_guard<std::mutex> lk(g->ev_mtx);
    if (g->events.size() < 256) g->events.push_back(DShowEvent{code, p1, p2});
  }
  if (g->event_h32) {
    using SetEvFn = BOOL (URN_MS_ABI*)(HANDLE);
    if (auto fn = reinterpret_cast<SetEvFn>(Runtime::instance().get_host_proc_address("kernel32.dll", "SetEvent"))) {
      fn(unwrap_h32(g->event_h32));
    }
  }
  if (g->notify_hwnd && g->notify_msg) {
    post_wow32_message(g->notify_hwnd, g->notify_msg, 0, static_cast<int32_t>(g->notify_lparam));
  }
}

void notify_dshow_complete(DShowGraph32* g) {
  g->completed.store(true);
  if (g->vstream >= 0) clear_gdi_video_overlay();
  push_dshow_event(g, 1 /*EC_COMPLETE*/, 0, 0);
}

uint32_t dsg_AddSourceFilter(const uint32_t* a, cpu::Guest32Regs* regs) {
  auto* g = static_cast<DShowGraph32*>(p32(a[0]));
  uint32_t rf_args[3] = {a[0], a[1], 0};
  uint32_t hr = dsg_RenderFile(rf_args, regs);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = (hr == 0) ? create_dshow_base_filter32(g, true) : 0u;
  return hr;
}

// IMediaControl (slots 7..15: Run=7, Pause=8, Stop=9, GetState=10)
uint32_t dsg_ctrl_Run(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (!g) return 0x80004005u;
  if (g->guest_buf_in_pin && !g->buf_renderer_connected) {
    try_connect_buffer_renderer(g, 0);
  }
  if (g->guest_allocator) {
    call_com32(g->guest_allocator, 5 /*IMemAllocator::Commit*/, nullptr, 0);
  }
  if (g->guest_buf_renderer) {
    uint32_t run_args[2] = {0, 0}; // REFERENCE_TIME tStart = 0
    uint32_t rhr = call_com32(g->guest_buf_renderer, 6 /*IBaseFilter::Run*/, run_args, 2);
    URN_INFO("dshow", "IMediaControl::Run() guest_buf_renderer=0x%08x -> hr=0x%x (fmt=%p)",
             g->guest_buf_renderer, rhr, static_cast<void*>(g->fmt));
  }
  g->state = 2;
  if (!g->fmt) {
    notify_dshow_complete(g);
    return 0;
  }
  if (g->decode_thread.joinable() && g->completed.load()) {
    g->stop_thread.store(true);
    g->decode_thread.join();
    g->completed.store(false);
    g->seek_req_100ns.store(g->pos_100ns);
  }
  if (!g->decode_thread.joinable()) {
    g->stop_thread.store(false);
    g->completed.store(false);
    g->decode_thread = std::thread([g]() {
      const bool has_guest_sink = (g->guest_buf_mem_pin != 0);
      if (has_guest_sink) {
        cpu::backend().init_thread_teb64();
        cpu::backend().init_thread_teb32();
      }
      if (g->adec && !g->audio_stream) {
        g->audio_stream = create_dshow_audio_stream(g->volume_mb);
        AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_STEREO;
        swr_alloc_set_opts2(&g->swr, &out_ch, AV_SAMPLE_FMT_S16, 48000,
                            &g->adec->ch_layout, g->adec->sample_fmt, g->adec->sample_rate, 0, nullptr);
        if (g->swr) swr_init(g->swr);
      }
      if (has_guest_sink && !g->sample32 && g->width > 0 && g->height > 0) {
        auto* s = new (low32_calloc(1, sizeof(DShowSample32))) DShowSample32();
        s->vtbl32 = get_vtbl_ds_sample();
        s->capacity = g->width * g->height * 4;
        s->actual_len = s->capacity;
        s->buf = static_cast<uint8_t*>(low32_calloc(1, static_cast<size_t>(s->capacity)));
        g->sample32 = s;
      }
      std::vector<uint8_t> vbgra;
      std::vector<uint8_t> pcm_buf;
      double vtb = (g->vstream >= 0) ? av_q2d(g->fmt->streams[g->vstream]->time_base) : g->avg_frame_sec;
      AVPacket* pkt = av_packet_alloc();
      AVFrame* frm = av_frame_alloc();
      auto t0 = std::chrono::steady_clock::now();
      int64_t base_pos_100ns = g->pos_100ns;
      int64_t first_pts = AV_NOPTS_VALUE;
      int64_t frame_idx = 0;
      const int64_t frame_dur_100ns = std::max<int64_t>(100000, static_cast<int64_t>(std::llround(g->avg_frame_sec * 1e7)));

      bool sent_eos = false;
      bool audio_paused = false;
      while (!g->stop_thread.load()) {
        int64_t req_seek = g->seek_req_100ns.exchange(-1);
        if (req_seek >= 0) {
          if (has_guest_sink && g->guest_buf_in_pin) {
            call_com32(g->guest_buf_in_pin, 15 /*IPin::BeginFlush*/, nullptr, 0);
            call_com32(g->guest_buf_in_pin, 16 /*IPin::EndFlush*/, nullptr, 0);
          }
          int64_t target_us = req_seek / 10;
          av_seek_frame(g->fmt, -1, target_us, AVSEEK_FLAG_BACKWARD);
          if (g->vdec) avcodec_flush_buffers(g->vdec);
          if (g->adec) avcodec_flush_buffers(g->adec);
          if (g->swr) swr_init(g->swr);
          if (g->audio_stream) SDL_ClearAudioStream(g->audio_stream);
          first_pts = AV_NOPTS_VALUE;
          t0 = std::chrono::steady_clock::now();
          base_pos_100ns = req_seek;
          frame_idx = (frame_dur_100ns > 0) ? (req_seek / frame_dur_100ns) : 0;
          g->pos_100ns = req_seek;
          g->completed.store(false);
          sent_eos = false;
        }
        if (g->state == 1) {
          if (!audio_paused && g->audio_stream) {
            SDL_UnbindAudioStream(g->audio_stream);
            audio_paused = true;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
          t0 += std::chrono::milliseconds(10);
          continue;
        }
        if (audio_paused && g->audio_stream) {
          std::lock_guard<std::mutex> lk(g_dshow_audio_mtx);
          if (g_dshow_audio_dev != 0) SDL_BindAudioStream(g_dshow_audio_dev, g->audio_stream);
          audio_paused = false;
        }
        if (sent_eos) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
          continue;
        }
        // Throttle audio-only DirectShow streams (e.g. MP3/WMA/WAV BGM) to ~0.5s lookahead
        // so we neither decode the entire song into RAM at once nor fire EC_COMPLETE prematurely.
        if (g->vstream < 0 && g->audio_stream) {
          constexpr int kMaxQueuedBytes = 48000 * 4 / 2; // 0.5s of 48kHz stereo S16
          while (!g->stop_thread.load() && g->seek_req_100ns.load() < 0 && g->state != 1 &&
                 SDL_GetAudioStreamQueued(g->audio_stream) > kMaxQueuedBytes) {
            auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                  std::chrono::steady_clock::now() - t0).count();
            int64_t pos = base_pos_100ns + std::max<int64_t>(0, elapsed_us) * 10;
            g->pos_100ns = (g->duration_100ns > 0) ? std::min(pos, g->duration_100ns) : pos;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
          }
          if (g->stop_thread.load() || g->seek_req_100ns.load() >= 0 || g->state == 1) continue;
        }
        if (av_read_frame(g->fmt, pkt) < 0) {
          // Wait for any queued audio to finish playing before signaling EC_COMPLETE!
          if (g->vstream < 0 && g->audio_stream) {
            while (!g->stop_thread.load() && g->seek_req_100ns.load() < 0 && g->state != 1 &&
                   SDL_GetAudioStreamQueued(g->audio_stream) > 0) {
              auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now() - t0).count();
              int64_t pos = base_pos_100ns + std::max<int64_t>(0, elapsed_us) * 10;
              g->pos_100ns = (g->duration_100ns > 0) ? std::min(pos, g->duration_100ns) : pos;
              std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            if (g->stop_thread.load() || g->seek_req_100ns.load() >= 0 || g->state == 1) continue;
          }
          g->pos_100ns = g->duration_100ns;
          if (has_guest_sink && g->guest_buf_in_pin) {
            call_com32(g->guest_buf_in_pin, 14 /*IPin::EndOfStream*/, nullptr, 0);
          }
          notify_dshow_complete(g);
          sent_eos = true;
          continue;
        }
        if (pkt->stream_index == g->vstream && g->vdec && g->width > 0 && g->height > 0) {
          if (avcodec_send_packet(g->vdec, pkt) >= 0) {
            while (!g->stop_thread.load() && avcodec_receive_frame(g->vdec, frm) >= 0) {
              if (!g->sws) {
                g->sws = sws_getContext(g->width, g->height, static_cast<AVPixelFormat>(frm->format),
                                        g->width, g->height, AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
                if (!has_guest_sink) {
                  vbgra.resize(static_cast<size_t>(g->width) * static_cast<size_t>(g->height) * 4);
                }
              }
              if (g->sws) {
                int64_t pts = (frm->best_effort_timestamp != AV_NOPTS_VALUE) ? frm->best_effort_timestamp : frm->pts;
                double target_sec = static_cast<double>(frame_idx) * g->avg_frame_sec;
                if (pts != AV_NOPTS_VALUE) {
                  if (first_pts == AV_NOPTS_VALUE) first_pts = pts;
                  target_sec = std::max(0.0, (pts - first_pts) * vtb);
                }
                auto target_t = t0 + std::chrono::microseconds(static_cast<int64_t>(target_sec * 1e6));
                while (!g->stop_thread.load() && g->seek_req_100ns.load() < 0 &&
                       std::chrono::steady_clock::now() < target_t) {
                  std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
                if (g->stop_thread.load() || g->seek_req_100ns.load() >= 0) break;

                if (has_guest_sink) {
                  int64_t ts_start = static_cast<int64_t>(std::llround(target_sec * 1e7));
                  int64_t ts_end = ts_start + frame_dur_100ns;
                  g->pos_100ns = ts_start;
                  uint32_t deliver_sample = 0;
                  uint8_t* dst_buf = nullptr;
                  bool release_sample = false;

                  if (g->guest_allocator) {
                    auto* scratch = static_cast<uint32_t*>(low32_calloc(6, 4));
                    std::memcpy(&scratch[2], &ts_start, 8);
                    std::memcpy(&scratch[4], &ts_end, 8);
                    uint32_t gb_args[4] = {to32(&scratch[0]), to32(&scratch[2]), to32(&scratch[4]), 0};
                    if (call_com32(g->guest_allocator, 7 /*GetBuffer*/, gb_args, 4) == 0 && scratch[0]) {
                      deliver_sample = scratch[0];
                      release_sample = true;
                      scratch[1] = 0;
                      uint32_t gp_arg[1] = {to32(&scratch[1])};
                      if (call_com32(deliver_sample, 3 /*GetPointer*/, gp_arg, 1) == 0 && scratch[1]) {
                        dst_buf = static_cast<uint8_t*>(p32(scratch[1]));
                      }
                      uint32_t sal_arg[1] = {static_cast<uint32_t>(g->width * g->height * 4)};
                      call_com32(deliver_sample, 12 /*SetActualDataLength*/, sal_arg, 1);
                      uint32_t st_args[2] = {to32(&scratch[2]), to32(&scratch[4])};
                      call_com32(deliver_sample, 6 /*SetTime*/, st_args, 2);
                      int64_t mf0 = frame_idx, mf1 = frame_idx + 1;
                      std::memcpy(&scratch[2], &mf0, 8);
                      std::memcpy(&scratch[4], &mf1, 8);
                      call_com32(deliver_sample, 18 /*SetMediaTime*/, st_args, 2);
                    }
                    low32_free(scratch);
                  } else if (g->sample32 && g->sample32->buf) {
                    deliver_sample = to32(g->sample32);
                    dst_buf = g->sample32->buf;
                    g->sample32->t_start = ts_start;
                    g->sample32->t_end = ts_end;
                  }

                  if (deliver_sample && dst_buf) {
                    int stride = g->width * 4;
                    uint8_t* dst_s[4] = {dst_buf + static_cast<size_t>(g->height - 1) * stride, nullptr, nullptr, nullptr};
                    int dst_l[4] = {-stride, 0, 0, 0};
                    sws_scale(g->sws, frm->data, frm->linesize, 0, g->height, dst_s, dst_l);
                    uint32_t rcv_arg[1] = {deliver_sample};
                    uint32_t rhr = call_com32(g->guest_buf_mem_pin, 6 /*IMemInputPin::Receive*/, rcv_arg, 1);
                    if (frame_idx == 0) {
                      URN_INFO("dshow", "BufferRenderer::Receive frame #1 (alloc=%d) -> hr=0x%x",
                               g->guest_allocator ? 1 : 0, rhr);
                    }
                  }
                  if (release_sample && deliver_sample) {
                    call_com32(deliver_sample, 2 /*Release*/, nullptr, 0);
                  }
                } else {
                  uint8_t* dst_s[4] = {vbgra.data(), nullptr, nullptr, nullptr};
                  int dst_l[4] = {g->width * 4, 0, 0, 0};
                  sws_scale(g->sws, frm->data, frm->linesize, 0, g->height, dst_s, dst_l);
                  g->pos_100ns = static_cast<int64_t>(std::llround(target_sec * 1e7));
                  if (!present_d3d9_video_frame_bgra(vbgra.data(), g->width, g->height)) {
                    present_gdi_video_frame_bgra(g->owner_hwnd, vbgra.data(), g->width, g->height);
                  }
                }
                ++frame_idx;
              }
            }
          }
        } else if (pkt->stream_index == g->astream && g->adec && g->swr && g->audio_stream) {
          if (avcodec_send_packet(g->adec, pkt) >= 0) {
            while (avcodec_receive_frame(g->adec, frm) >= 0) {
              // WMA superframes (e.g. wmav2 in .wmv) commonly decode 24k–32k+ samples per AVFrame;
              // size the resampler output dynamically via swr_get_out_samples so nothing is truncated.
              int max_out = swr_get_out_samples(g->swr, frm->nb_samples);
              if (max_out < 4096) max_out = 4096;
              size_t need = static_cast<size_t>(max_out) * 4u;
              if (pcm_buf.size() < need) pcm_buf.resize(need);
              uint8_t* out_p[1] = {pcm_buf.data()};
              int n = swr_convert(g->swr, out_p, max_out,
                                  const_cast<const uint8_t**>(frm->extended_data), frm->nb_samples);
              if (n > 0) SDL_PutAudioStreamData(g->audio_stream, pcm_buf.data(), n * 4);
            }
          }
        }
        av_packet_unref(pkt);
        if (g->vstream >= 0 && g->duration_100ns > 0 && g->pos_100ns >= g->duration_100ns && g->seek_req_100ns.load() < 0) {
          g->pos_100ns = g->duration_100ns;
          if (has_guest_sink && g->guest_buf_in_pin) {
            call_com32(g->guest_buf_in_pin, 14 /*IPin::EndOfStream*/, nullptr, 0);
          }
          notify_dshow_complete(g);
          sent_eos = true;
        }
      }
      av_frame_free(&frm);
      av_packet_free(&pkt);
      if (has_guest_sink) {
        cpu::cleanup_current_thread_teb32();
      }
    });
  }
  return 0;
}
uint32_t dsg_ctrl_Pause(const uint32_t* a, cpu::Guest32Regs*) {
  if (auto* g = graph_from_any(a[0])) {
    g->state = 1;
    if (g->guest_buf_renderer) call_com32(g->guest_buf_renderer, 5 /*IBaseFilter::Pause*/, nullptr, 0);
  }
  return 0;
}
uint32_t dsg_ctrl_Stop(const uint32_t* a, cpu::Guest32Regs*) {
  if (auto* g = graph_from_any(a[0])) {
    g->state = 0;
    g->stop_thread.store(true);
    if (g->decode_thread.joinable()) g->decode_thread.join();
    if (g->vstream >= 0) clear_gdi_video_overlay();
    if (g->guest_allocator) call_com32(g->guest_allocator, 6 /*IMemAllocator::Decommit*/, nullptr, 0);
    if (g->guest_buf_renderer) call_com32(g->guest_buf_renderer, 4 /*IBaseFilter::Stop*/, nullptr, 0);
  }
  return 0;
}
uint32_t dsg_ctrl_GetState(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (a[2] && g) *static_cast<int32_t*>(p32(a[2])) = g->state;
  return 0;
}

// IMediaSeeking
uint32_t dsg_seek_GetCapabilities(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0x3Fu; // CanSeekAbsolute|Forwards|Backwards|GetCurrentPos|GetStopPos|GetDuration
  return 0;
}
uint32_t dsg_seek_GetTimeFormat(const uint32_t* a, cpu::Guest32Regs*) {
  // TIME_FORMAT_MEDIA_TIME {7b785574-8c82-11cf-bc0c-00aa00ac74f6}
  static const uint8_t kMediaTime[16] = {0x74,0x55,0x78,0x7b, 0x82,0x8c, 0xcf,0x11, 0xbc,0x0c,0x00,0xaa,0x00,0xac,0x74,0xf6};
  if (a[1]) std::memcpy(p32(a[1]), kMediaTime, 16);
  return 0;
}
uint32_t dsg_seek_GetDuration(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (a[1] && g) std::memcpy(p32(a[1]), &g->duration_100ns, 8);
  return 0;
}
uint32_t dsg_seek_GetCurrentPosition(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (a[1] && g) std::memcpy(p32(a[1]), &g->pos_100ns, 8);
  return 0;
}
uint32_t dsg_seek_GetPositions(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (a[1] && g) std::memcpy(p32(a[1]), &g->pos_100ns, 8);
  if (a[2] && g) std::memcpy(p32(a[2]), &g->duration_100ns, 8);
  return 0;
}
uint32_t dsg_seek_GetAvailable(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  int64_t zero = 0;
  if (a[1]) std::memcpy(p32(a[1]), &zero, 8);
  if (a[2] && g) std::memcpy(p32(a[2]), &g->duration_100ns, 8);
  return 0;
}
uint32_t dsg_seek_SetPositions(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (g && a[1] && (a[2] & 0x07u)) {
    int64_t np = 0;
    std::memcpy(&np, p32(a[1]), 8);
    g->pos_100ns = std::max<int64_t>(0, np);
    g->seek_req_100ns.store(g->pos_100ns);
  }
  return 0;
}
uint32_t dsg_seek_GetRate(const uint32_t* a, cpu::Guest32Regs*) {
  double r = 1.0;
  if (a[1]) std::memcpy(p32(a[1]), &r, 8);
  return 0;
}
uint32_t dsg_seek_IsFormatSupported(const uint32_t*, cpu::Guest32Regs*) { return 0; }

// IMediaPosition (slots 7..17, REFTIME = double seconds)
uint32_t dsg_pos_get_Duration(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  double sec = g ? (static_cast<double>(g->duration_100ns) / 1e7) : 0.0;
  if (a[1]) std::memcpy(p32(a[1]), &sec, 8);
  return 0;
}
uint32_t dsg_pos_put_CurrentPosition(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (g) {
    double sec = 0.0;
    std::memcpy(&sec, &a[1], 8);
    int64_t np = std::max<int64_t>(0, static_cast<int64_t>(std::llround(sec * 1e7)));
    g->pos_100ns = np;
    g->seek_req_100ns.store(np);
  }
  return 0;
}
uint32_t dsg_pos_get_CurrentPosition(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  double sec = g ? (static_cast<double>(g->pos_100ns) / 1e7) : 0.0;
  if (a[1]) std::memcpy(p32(a[1]), &sec, 8);
  return 0;
}
uint32_t dsg_pos_CanSeek(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<int32_t*>(p32(a[1])) = -1; // OATRUE
  return 0;
}

// IBasicVideo (slots 7..38)
uint32_t dsg_bv_get_AvgTimePerFrame(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  double v = (g && g->avg_frame_sec > 0.0) ? g->avg_frame_sec : (1.0 / 30.0);
  if (a[1]) std::memcpy(p32(a[1]), &v, 8);
  return 0;
}
uint32_t dsg_bv_get_Zero(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<int32_t*>(p32(a[1])) = 0;
  return 0;
}
uint32_t dsg_bv_get_VideoWidth(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (a[1]) *static_cast<int32_t*>(p32(a[1])) = (g && g->width > 0) ? g->width : 1280;
  return 0;
}
uint32_t dsg_bv_get_VideoHeight(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (a[1]) *static_cast<int32_t*>(p32(a[1])) = (g && g->height > 0) ? g->height : 720;
  return 0;
}
uint32_t dsg_bv_GetVideoSize(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (a[1]) *static_cast<int32_t*>(p32(a[1])) = (g && g->width > 0) ? g->width : 1280;
  if (a[2]) *static_cast<int32_t*>(p32(a[2])) = (g && g->height > 0) ? g->height : 720;
  return 0;
}
uint32_t dsg_bv_GetRectPos(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (a[1]) *static_cast<int32_t*>(p32(a[1])) = 0;
  if (a[2]) *static_cast<int32_t*>(p32(a[2])) = 0;
  if (a[3]) *static_cast<int32_t*>(p32(a[3])) = (g && g->width > 0) ? g->width : 1280;
  if (a[4]) *static_cast<int32_t*>(p32(a[4])) = (g && g->height > 0) ? g->height : 720;
  return 0;
}

// IMediaEventEx (slots 0..15)
uint32_t dsg_ev_GetEventHandle(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (!g || !a[1]) return 0x80004003u;
  if (!g->event_h32) {
    using EvFn = HANDLE (URN_MS_ABI*)(void*, BOOL, BOOL, LPCWSTR);
    if (auto fn = reinterpret_cast<EvFn>(Runtime::instance().get_host_proc_address("kernel32.dll", "CreateEventW"))) {
      g->event_h32 = wrap_h32(fn(nullptr, 1, g->completed.load() ? 1 : 0, nullptr));
    }
  }
  *static_cast<uint32_t*>(p32(a[1])) = g->event_h32;
  return 0;
}
uint32_t dsg_ev_GetEvent(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (!g) return 0x80004004u;
  DShowEvent ev{};
  bool has = false;
  {
    std::lock_guard<std::mutex> lk(g->ev_mtx);
    if (!g->events.empty()) {
      ev = g->events.front();
      g->events.pop_front();
      has = true;
    }
  }
  if (has) {
    if (a[1]) *static_cast<int32_t*>(p32(a[1])) = ev.code;
    if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = ev.p1;
    if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = ev.p2;
    return 0;
  }
  return 0x80004004u; // E_ABORT (no event)
}
uint32_t dsg_evsink_Notify(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  push_dshow_event(g, static_cast<int32_t>(a[1]), a[2], a[3]);
  return 0;
}
uint32_t dsg_ev_WaitForCompletion(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (!g) return 0x80004005u;
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::min<uint32_t>(a[1], 5000u));
  while (!g->completed.load() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  if (a[2]) *static_cast<int32_t*>(p32(a[2])) = g->completed.load() ? 1 : 0;
  return g->completed.load() ? 0u : 0x80004004u;
}
uint32_t dsg_ev_FreeEventParams(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t dsg_ev_SetNotifyWindow(const uint32_t* a, cpu::Guest32Regs*) {
  if (auto* g = graph_from_any(a[0])) {
    g->notify_hwnd = a[1]; g->notify_msg = a[2]; g->notify_lparam = a[3];
  }
  return 0;
}

// IBasicAudio
uint32_t dsg_aud_put_Volume(const uint32_t* a, cpu::Guest32Regs*) {
  if (auto* g = graph_from_any(a[0])) {
    g->volume_mb = static_cast<int32_t>(a[1]);
    std::lock_guard<std::mutex> lk(g_dshow_audio_mtx);
    if (g->audio_stream) SDL_SetAudioStreamGain(g->audio_stream, dshow_mb_to_gain(g->volume_mb));
  }
  return 0;
}
uint32_t dsg_aud_get_Volume(const uint32_t* a, cpu::Guest32Regs*) {
  if (auto* g = graph_from_any(a[0]); g && a[1]) *static_cast<int32_t*>(p32(a[1])) = g->volume_mb;
  return 0;
}
uint32_t dsg_aud_put_Balance(const uint32_t* a, cpu::Guest32Regs*) {
  if (auto* g = graph_from_any(a[0])) g->balance = static_cast<int32_t>(a[1]);
  return 0;
}
uint32_t dsg_aud_get_Balance(const uint32_t* a, cpu::Guest32Regs*) {
  if (auto* g = graph_from_any(a[0]); g && a[1]) *static_cast<int32_t*>(p32(a[1])) = g->balance;
  return 0;
}

// IVideoWindow
uint32_t dsg_vwin_put_Owner(const uint32_t* a, cpu::Guest32Regs*) {
  if (auto* g = graph_from_any(a[0])) g->owner_hwnd = a[1];
  return 0;
}
uint32_t dsg_vwin_ok0(const uint32_t*, cpu::Guest32Regs*) { return 0; }

uint32_t get_vtbl_dsg_ctrl() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_dshow_vtbl("ctrl", 17, {
      {0,  {3, dsg_sub_QI}}, {1, {1, dsg_sub_AddRef}}, {2, {1, dsg_sub_Release}},
      {7,  {1, dsg_ctrl_Run}},
      {8,  {1, dsg_ctrl_Pause}},
      {9,  {1, dsg_ctrl_Stop}},
      {10, {3, dsg_ctrl_GetState}},
      {11, {2, dsg_ok0}},
      {12, {3, dsg_ok0}},
      {13, {2, dsg_ok0}},
      {14, {2, dsg_ok0}},
      {15, {1, dsg_ctrl_Stop}}, // StopWhenReady
    });
  }
  return s_v;
}
uint32_t get_vtbl_dsg_seek() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_dshow_vtbl("seek", 20, {
      {0,  {3, dsg_sub_QI}}, {1, {1, dsg_sub_AddRef}}, {2, {1, dsg_sub_Release}},
      {3,  {2, dsg_seek_GetCapabilities}},
      {4,  {2, dsg_seek_GetCapabilities}},
      {5,  {2, dsg_seek_IsFormatSupported}},
      {6,  {2, dsg_seek_GetTimeFormat}},
      {7,  {2, dsg_seek_GetTimeFormat}},
      {8,  {2, dsg_seek_IsFormatSupported}},
      {9,  {2, dsg_ok0}},
      {10, {2, dsg_seek_GetDuration}},
      {11, {2, dsg_seek_GetDuration}},
      {12, {2, dsg_seek_GetCurrentPosition}},
      {14, {5, dsg_seek_SetPositions}},
      {15, {3, dsg_seek_GetPositions}},
      {16, {3, dsg_seek_GetAvailable}},
      {17, {3, dsg_ok0}},
      {18, {2, dsg_seek_GetRate}},
      {19, {2, dsg_ok0}},
    });
  }
  return s_v;
}
uint32_t get_vtbl_dsg_pos() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_dshow_vtbl("mpos", 18, {
      {0,  {3, dsg_sub_QI}}, {1, {1, dsg_sub_AddRef}}, {2, {1, dsg_sub_Release}},
      {7,  {2, dsg_pos_get_Duration}},
      {8,  {3, dsg_pos_put_CurrentPosition}},
      {9,  {2, dsg_pos_get_CurrentPosition}},
      {10, {2, dsg_pos_get_Duration}},
      {11, {3, dsg_ok0}},
      {12, {2, dsg_ok0}}, {13, {3, dsg_ok0}},
      {14, {3, dsg_ok0}}, {15, {2, dsg_seek_GetRate}},
      {16, {2, dsg_pos_CanSeek}}, {17, {2, dsg_pos_CanSeek}},
    });
  }
  return s_v;
}
uint32_t get_vtbl_dsg_bvideo() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_dshow_vtbl("bvid", 39, {
      {0,  {3, dsg_sub_QI}}, {1, {1, dsg_sub_AddRef}}, {2, {1, dsg_sub_Release}},
      {7,  {2, dsg_bv_get_AvgTimePerFrame}},
      {8,  {2, dsg_ok0}}, {9, {2, dsg_ok0}},
      {10, {2, dsg_bv_get_VideoWidth}},
      {11, {2, dsg_bv_get_VideoHeight}},
      {12, {2, dsg_ok0}}, {13, {2, dsg_bv_get_Zero}},
      {14, {2, dsg_ok0}}, {15, {2, dsg_bv_get_VideoWidth}},
      {16, {2, dsg_ok0}}, {17, {2, dsg_bv_get_Zero}},
      {18, {2, dsg_ok0}}, {19, {2, dsg_bv_get_VideoHeight}},
      {20, {2, dsg_ok0}}, {21, {2, dsg_bv_get_Zero}},
      {22, {2, dsg_ok0}}, {23, {2, dsg_bv_get_VideoWidth}},
      {24, {2, dsg_ok0}}, {25, {2, dsg_bv_get_Zero}},
      {26, {2, dsg_ok0}}, {27, {2, dsg_bv_get_VideoHeight}},
      {28, {5, dsg_ok0}}, {29, {5, dsg_bv_GetRectPos}}, {30, {1, dsg_ok0}},
      {31, {5, dsg_ok0}}, {32, {5, dsg_bv_GetRectPos}}, {33, {1, dsg_ok0}},
      {34, {3, dsg_bv_GetVideoSize}},
      {35, {5, dsg_ok0}}, {36, {3, dsg_ok0}},
      {37, {1, dsg_ok0}}, {38, {1, dsg_ok0}},
    });
  }
  return s_v;
}
uint32_t get_vtbl_dsg_event() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_dshow_vtbl("ev", 16, {
      {0,  {3, dsg_sub_QI}}, {1, {1, dsg_sub_AddRef}}, {2, {1, dsg_sub_Release}},
      {7,  {2, dsg_ev_GetEventHandle}},
      {8,  {5, dsg_ev_GetEvent}},
      {9,  {3, dsg_ev_WaitForCompletion}},
      {12, {4, dsg_ev_FreeEventParams}},
      {13, {4, dsg_ev_SetNotifyWindow}},
    });
  }
  return s_v;
}
uint32_t get_vtbl_dsg_evsink() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_dshow_vtbl("evsink", 4, {
      {0, {3, dsg_sub_QI}}, {1, {1, dsg_sub_AddRef}}, {2, {1, dsg_sub_Release}},
      {3, {4, dsg_evsink_Notify}},
    });
  }
  return s_v;
}
uint32_t get_vtbl_dsg_audio() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_dshow_vtbl("aud", 12, {
      {0,  {3, dsg_sub_QI}}, {1, {1, dsg_sub_AddRef}}, {2, {1, dsg_sub_Release}},
      {7,  {2, dsg_aud_put_Volume}},
      {8,  {2, dsg_aud_get_Volume}},
      {9,  {2, dsg_aud_put_Balance}},
      {10, {2, dsg_aud_get_Balance}},
    });
  }
  return s_v;
}
uint32_t get_vtbl_dsg_vwin() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_dshow_vtbl("vwin", 46, {
      {0,  {3, dsg_sub_QI}}, {1, {1, dsg_sub_AddRef}}, {2, {1, dsg_sub_Release}},
      {7,  {2, dsg_vwin_ok0}}, {8,  {2, dsg_bv_get_Zero}},
      {9,  {2, dsg_vwin_ok0}}, {10, {2, dsg_bv_get_Zero}},
      {11, {2, dsg_vwin_ok0}}, {12, {2, dsg_bv_get_Zero}},
      {13, {2, dsg_vwin_ok0}}, {14, {2, dsg_bv_get_Zero}},
      {15, {2, dsg_vwin_ok0}}, {16, {2, dsg_bv_get_Zero}},
      {17, {2, dsg_vwin_ok0}}, {18, {2, dsg_bv_get_Zero}},
      {19, {2, dsg_vwin_ok0}}, {20, {2, dsg_bv_get_Zero}},
      {21, {2, dsg_vwin_ok0}}, {22, {2, dsg_bv_get_Zero}},
      {23, {2, dsg_vwin_ok0}}, {24, {2, dsg_bv_get_VideoWidth}},
      {25, {2, dsg_vwin_ok0}}, {26, {2, dsg_bv_get_Zero}},
      {27, {2, dsg_vwin_ok0}}, {28, {2, dsg_bv_get_VideoHeight}},
      {29, {2, dsg_vwin_put_Owner}}, {30, {2, dsg_bv_get_Zero}},
      {31, {2, dsg_vwin_ok0}}, {32, {2, dsg_bv_get_Zero}},
      {33, {2, dsg_bv_get_Zero}}, {34, {2, dsg_vwin_ok0}},
      {35, {2, dsg_bv_get_Zero}}, {36, {2, dsg_vwin_ok0}}, // get/put_FullScreenMode
      {37, {2, dsg_vwin_ok0}}, // SetWindowForeground
      {38, {5, dsg_vwin_ok0}}, // NotifyOwnerMessage
      {39, {5, dsg_vwin_ok0}}, // SetWindowPosition
      {40, {5, dsg_bv_GetRectPos}}, // GetWindowPosition
      {41, {3, dsg_bv_GetVideoSize}}, // GetMinIdealImageSize
      {42, {3, dsg_bv_GetVideoSize}}, // GetMaxIdealImageSize
      {43, {5, dsg_bv_GetRectPos}}, // GetRestorePosition
      {44, {2, dsg_vwin_ok0}}, {45, {2, dsg_bv_get_Zero}}, // HideCursor / IsCursorHidden
    });
  }
  return s_v;
}
uint32_t get_vtbl_dsg_graph() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_dshow_vtbl("graph", 22, {
      {0,  {3, dsg_QI}}, {1, {1, dsg_AddRef}}, {2, {1, dsg_Release}},
      {3,  {3, dsg_AddFilter}},
      {4,  {2, dsg_RemoveFilter}},
      {5,  {2, dsg_EnumFilters}},
      {6,  {3, dsg_FindFilterByName}},
      {7,  {4, dsg_Connect}},  // ConnectDirect
      {8,  {2, dsg_ok0}},
      {9,  {2, dsg_ok0}},
      {10, {1, dsg_ok0}},
      {11, {3, dsg_Connect}},  // Connect
      {12, {2, dsg_Render}},   // Render
      {13, {3, dsg_RenderFile}},
      {14, {4, dsg_AddSourceFilter}},
      {15, {2, dsg_ok0}}, {16, {1, dsg_ok0}}, {17, {1, dsg_ok0}},
      {18, {5, dsg_ok0}}, {19, {3, dsg_ok0}},
      {20, {4, dsg_RenderEx}},
    });
  }
  return s_v;
}

// --- IBaseFilter / VMR-7 / VMR-9 / EVR / IEnumPins / IPin ---
DShowFilter32* filter_from_any(uint32_t s32, uint32_t vtbl_flt) {
  auto* raw = p32(s32);
  if (!raw) return nullptr;
  if (*static_cast<uint32_t*>(raw) == vtbl_flt) return static_cast<DShowFilter32*>(raw);
  return static_cast<DShowFilterSub32*>(raw)->flt;
}
uint32_t get_vtbl_ds_flt();

uint32_t dsf_qi_common(DShowFilter32* f, const uint32_t* a) {
  if (!f || !a[2]) return 0x80004003u;
  const auto* iid = static_cast<const uint32_t*>(p32(a[1]));
  if (!iid) return 0x80004002u;
  uint32_t d1 = iid[0];
  // IUnknown / IPersist / IMediaFilter / IBaseFilter
  if (d1 == 0x00000000u || d1 == 0x0000010cu || d1 == 0x56a86899u || d1 == 0x56a86895u) {
    f->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(f);
    return 0;
  }
  // IVMRFilterConfig (9e5530c5) / IVMRFilterConfig9 (5a804648)
  if (d1 == 0x9e5530c5u || d1 == 0x5a804648u) {
    f->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(&f->vmr_cfg);
    return 0;
  }
  // IVMRWindowlessControl (0eb1088c) / IVMRWindowlessControl9 (8f537d09)
  if (d1 == 0x0eb1088cu || d1 == 0x8f537d09u) {
    f->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(&f->vmr_wc);
    return 0;
  }
  // IMFGetService (fa993888)
  if (d1 == 0xfa993888u) {
    f->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(&f->mf_svc);
    return 0;
  }
  // IMFVideoDisplayControl (a490b1e4)
  if (d1 == 0xa490b1e4u) {
    f->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(&f->evr_disp);
    return 0;
  }
  // IAMStreamSelect (c1960960)
  if (d1 == 0xc1960960u) {
    f->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(&f->stream_sel);
    return 0;
  }
  URN_INFO("dshow", "Filter::QueryInterface unknown IID={%08x-%04x-%04x-...} -> E_NOINTERFACE",
           d1, iid[1] & 0xFFFFu, iid[1] >> 16);
  *static_cast<uint32_t*>(p32(a[2])) = 0;
  return 0x80004002u;
}
uint32_t dsf_QI(const uint32_t* a, cpu::Guest32Regs*) { return dsf_qi_common(filter_from_any(a[0], get_vtbl_ds_flt()), a); }
uint32_t dsf_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  auto* f = filter_from_any(a[0], get_vtbl_ds_flt());
  return f ? (f->refs.fetch_add(1) + 1) : 1;
}
uint32_t dsf_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* f = filter_from_any(a[0], get_vtbl_ds_flt());
  if (!f) return 0;
  uint32_t r = f->refs.fetch_sub(1) - 1;
  if (r == 0) {
    for (int i = 0; i < f->num_pins; ++i) {
      if (f->pins[i]) { f->pins[i]->filter = nullptr; }
    }
    f->~DShowFilter32();
    low32_free(f);
  }
  return r;
}

uint32_t pin_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  const auto* iid = static_cast<const uint32_t*>(p32(a[1]));
  if (iid && (iid[0] == 0x00000000u || iid[0] == 0x56a86891u)) {
    static_cast<DShowPin32*>(p32(a[0]))->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = a[0];
    return 0;
  }
  *static_cast<uint32_t*>(p32(a[2])) = 0;
  return 0x80004002u;
}
uint32_t pin_AddRef(const uint32_t* a, cpu::Guest32Regs*)  { return static_cast<DShowPin32*>(p32(a[0]))->refs.fetch_add(1) + 1; }
uint32_t pin_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<DShowPin32*>(p32(a[0]));
  uint32_t r = p->refs.fetch_sub(1) - 1;
  if (r == 0) { p->~DShowPin32(); low32_free(p); }
  return r;
}
uint32_t pin_ConnectedTo(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<DShowPin32*>(p32(a[0]));
  if (!a[1]) return 0x80004003u;
  if (p->connected_to) {
    *static_cast<uint32_t*>(p32(a[1])) = p->connected_to;
    if (*static_cast<const uint32_t*>(p32(p->connected_to)) == get_vtbl_ds_pin()) {
      static_cast<DShowPin32*>(p32(p->connected_to))->refs.fetch_add(1);
    } else {
      call_com32(p->connected_to, 1 /*AddRef*/, nullptr, 0);
    }
    return 0;
  }
  *static_cast<uint32_t*>(p32(a[1])) = 0;
  return 0x80040209u; // VFW_E_NOT_CONNECTED
}
uint32_t pin_QueryPinInfo(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<DShowPin32*>(p32(a[0]));
  if (a[1]) {
    std::memset(p32(a[1]), 0, 264);
    auto* pi = static_cast<uint32_t*>(p32(a[1]));
    if (p->filter) { p->filter->refs.fetch_add(1); pi[0] = to32(p->filter); }
    pi[1] = p->dir;
  }
  return 0;
}
uint32_t pin_QueryDir(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<DShowPin32*>(p32(a[0]));
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = p->dir;
  return 0;
}
uint32_t get_vtbl_ds_pin() {
  static uint32_t s_v = build_dshow_vtbl("pin", 18, {
    {0,{3,pin_QI}}, {1,{1,pin_AddRef}}, {2,{1,pin_Release}},
    {3,{3,dsg_ok0}}, {4,{3,dsg_ok0}}, {5,{1,dsg_ok0}}, {6,{2,pin_ConnectedTo}},
    {8,{2,pin_QueryPinInfo}}, {9,{2,pin_QueryDir}}, {11,{2,dsg_ok0}},
    {14,{1,dsg_ok0}}, {15,{1,dsg_ok0}}, {16,{1,dsg_ok0}}, {17,{7,dsg_ok0}},
  });
  return s_v;
}

uint32_t epin_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  static_cast<DShowEnumPins32*>(p32(a[0]))->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t epin_AddRef(const uint32_t* a, cpu::Guest32Regs*)  { return static_cast<DShowEnumPins32*>(p32(a[0]))->refs.fetch_add(1) + 1; }
uint32_t epin_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* e = static_cast<DShowEnumPins32*>(p32(a[0]));
  uint32_t r = e->refs.fetch_sub(1) - 1;
  if (r == 0) { e->~DShowEnumPins32(); low32_free(e); }
  return r;
}
uint32_t epin_Next(const uint32_t* a, cpu::Guest32Regs*) {
  auto* e = static_cast<DShowEnumPins32*>(p32(a[0]));
  if (!e->filter || e->idx >= e->filter->num_pins || a[1] == 0 || !a[2]) {
    if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0;
    return 1u; // S_FALSE
  }
  uint32_t fetched = 0;
  auto* out = static_cast<uint32_t*>(p32(a[2]));
  while (fetched < a[1] && e->idx < e->filter->num_pins) {
    DShowPin32* pin = e->filter->pins[e->idx++];
    pin->refs.fetch_add(1);
    out[fetched++] = to32(pin);
  }
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = fetched;
  return (fetched == a[1]) ? 0u : 1u;
}
uint32_t epin_Reset(const uint32_t* a, cpu::Guest32Regs*) { static_cast<DShowEnumPins32*>(p32(a[0]))->idx = 0; return 0; }
uint32_t get_vtbl_ds_epin() {
  static uint32_t s_v = build_dshow_vtbl("epin", 7, {
    {0,{3,epin_QI}}, {1,{1,epin_AddRef}}, {2,{1,epin_Release}},
    {3,{4,epin_Next}}, {4,{2,dsg_ok0}}, {5,{1,epin_Reset}}, {6,{2,dsg_ok0}},
  });
  return s_v;
}

uint32_t dsf_EnumPins(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80004003u;
  auto* e = new (low32_calloc(1, sizeof(DShowEnumPins32))) DShowEnumPins32();
  e->vtbl32 = get_vtbl_ds_epin();
  e->filter = filter_from_any(a[0], get_vtbl_ds_flt());
  *static_cast<uint32_t*>(p32(a[1])) = to32(e);
  return 0;
}
uint32_t dsf_JoinGraph(const uint32_t* a, cpu::Guest32Regs*) {
  auto* f = filter_from_any(a[0], get_vtbl_ds_flt());
  if (f && a[1]) f->graph = static_cast<DShowGraph32*>(p32(a[1]));
  return 0;
}
uint32_t vmr_SetMode(const uint32_t* a, cpu::Guest32Regs*) {
  if (auto* f = filter_from_any(a[0], get_vtbl_ds_flt())) f->render_mode = a[1];
  return 0;
}
uint32_t vmr_GetMode(const uint32_t* a, cpu::Guest32Regs*) {
  if (auto* f = filter_from_any(a[0], get_vtbl_ds_flt()); f && a[1]) *static_cast<uint32_t*>(p32(a[1])) = f->render_mode;
  return 0;
}
uint32_t vmr_GetNativeSize(const uint32_t* a, cpu::Guest32Regs*) {
  auto* f = filter_from_any(a[0], get_vtbl_ds_flt());
  int32_t w = (f && f->graph && f->graph->width > 0) ? f->graph->width : 800;
  int32_t h = (f && f->graph && f->graph->height > 0) ? f->graph->height : 600;
  if (a[1]) *static_cast<int32_t*>(p32(a[1])) = w;
  if (a[2]) *static_cast<int32_t*>(p32(a[2])) = h;
  if (a[3]) *static_cast<int32_t*>(p32(a[3])) = w;
  if (a[4]) *static_cast<int32_t*>(p32(a[4])) = h;
  return 0;
}
uint32_t vmr_SetClipWin(const uint32_t* a, cpu::Guest32Regs*) {
  if (auto* f = filter_from_any(a[0], get_vtbl_ds_flt())) f->clip_hwnd = a[1];
  return 0;
}
uint32_t evr_GetService_fixed(const uint32_t* a, cpu::Guest32Regs*) {
  auto* f = filter_from_any(a[0], get_vtbl_ds_flt());
  if (!f || !a[2] || !a[3]) return 0x80004003u;
  uint32_t qa[3] = {a[0], a[2], a[3]};
  return dsf_qi_common(f, qa);
}
uint32_t evr_GetNativeSize(const uint32_t* a, cpu::Guest32Regs*) {
  auto* f = filter_from_any(a[0], get_vtbl_ds_flt());
  int32_t w = (f && f->graph && f->graph->width > 0) ? f->graph->width : 800;
  int32_t h = (f && f->graph && f->graph->height > 0) ? f->graph->height : 600;
  if (a[1]) { auto* s = static_cast<int32_t*>(p32(a[1])); s[0] = w; s[1] = h; }
  if (a[2]) { auto* s = static_cast<int32_t*>(p32(a[2])); s[0] = w; s[1] = h; }
  return 0;
}

uint32_t get_vtbl_ds_flt() {
  static uint32_t s_v = build_dshow_vtbl("flt", 15, {
    {0,{3,dsf_QI}}, {1,{1,dsf_AddRef}}, {2,{1,dsf_Release}},
    {3,{2,dsg_ok0}}, {4,{1,dsg_ok0}}, {5,{1,dsg_ok0}}, {6,{3,dsg_ok0}},
    {7,{3,dsg_ok0}}, {8,{2,dsg_ok0}}, {9,{2,dsg_ok0}},
    {10,{2,dsf_EnumPins}}, {11,{3,dsg_ok0}}, {12,{2,dsg_ok0}},
    {13,{3,dsf_JoinGraph}}, {14,{2,dsg_ok0}},
  });
  return s_v;
}
uint32_t get_vtbl_vmr_cfg() {
  static uint32_t s_v = build_dshow_vtbl("vmrcfg", 10, {
    {0,{3,dsf_QI}}, {1,{1,dsf_AddRef}}, {2,{1,dsf_Release}},
    {3,{2,dsg_ok0}}, {4,{2,dsg_ok0}}, {5,{2,dsg_ok0}}, {6,{2,dsg_ok0}}, {7,{2,dsg_ok0}},
    {8,{2,vmr_SetMode}}, {9,{2,vmr_GetMode}},
  });
  return s_v;
}
uint32_t get_vtbl_vmr_wc() {
  static uint32_t s_v = build_dshow_vtbl("vmrwc", 18, {
    {0,{3,dsf_QI}}, {1,{1,dsf_AddRef}}, {2,{1,dsf_Release}},
    {3,{5,vmr_GetNativeSize}}, {4,{3,dsg_ok0}}, {5,{3,dsg_ok0}},
    {6,{3,dsg_ok0}}, {7,{3,dsg_ok0}}, {8,{2,dsg_ok0}}, {9,{2,dsg_ok0}},
    {10,{2,vmr_SetClipWin}}, {11,{3,dsg_ok0}}, {12,{1,dsg_ok0}},
    {13,{2,dsg_ok0}}, {14,{2,dsg_ok0}}, {15,{2,dsg_ok0}}, {16,{2,dsg_ok0}}, {17,{2,dsg_ok0}},
  });
  return s_v;
}
uint32_t get_vtbl_mf_svc() {
  static uint32_t s_v = build_dshow_vtbl("mfsvc", 4, {
    {0,{3,dsf_QI}}, {1,{1,dsf_AddRef}}, {2,{1,dsf_Release}}, {3,{4,evr_GetService_fixed}},
  });
  return s_v;
}
uint32_t get_vtbl_evr_disp() {
  static uint32_t s_v = build_dshow_vtbl("evrdisp", 19, {
    {0,{3,dsf_QI}}, {1,{1,dsf_AddRef}}, {2,{1,dsf_Release}},
    {3,{3,evr_GetNativeSize}}, {4,{3,dsg_ok0}}, {5,{3,dsg_ok0}}, {6,{3,dsg_ok0}},
    {7,{2,dsg_ok0}}, {8,{2,dsg_ok0}}, {9,{2,vmr_SetClipWin}}, {10,{2,dsg_ok0}},
    {11,{1,dsg_ok0}}, {12,{5,dsg_ok0}}, {13,{2,dsg_ok0}}, {14,{2,dsg_ok0}},
    {15,{2,dsg_ok0}}, {16,{2,dsg_ok0}}, {17,{2,dsg_ok0}}, {18,{2,dsg_ok0}},
  });
  return s_v;
}

uint32_t ssel_Count(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  return 0;
}
uint32_t get_vtbl_stream_sel() {
  static uint32_t s_v = build_dshow_vtbl("ssel", 6, {
    {0,{3,dsf_QI}}, {1,{1,dsf_AddRef}}, {2,{1,dsf_Release}},
    {3,{2,ssel_Count}}, {4,{9,dsg_ok0}}, {5,{3,dsg_ok0}},
  });
  return s_v;
}

uint32_t create_dshow_base_filter32(DShowGraph32* g, bool is_source) {
  auto* f = new (low32_calloc(1, sizeof(DShowFilter32))) DShowFilter32();
  f->vtbl32    = get_vtbl_ds_flt();
  f->graph     = g;
  f->is_source = is_source;
  f->vmr_cfg    = DShowFilterSub32{get_vtbl_vmr_cfg(),    f};
  f->vmr_wc     = DShowFilterSub32{get_vtbl_vmr_wc(),     f};
  f->mf_svc     = DShowFilterSub32{get_vtbl_mf_svc(),     f};
  f->evr_disp   = DShowFilterSub32{get_vtbl_evr_disp(),   f};
  f->stream_sel = DShowFilterSub32{get_vtbl_stream_sel(), f};
  auto add_pin = [&](uint32_t dir) {
    auto* p = new (low32_calloc(1, sizeof(DShowPin32))) DShowPin32();
    p->vtbl32 = get_vtbl_ds_pin();
    p->filter = f;
    p->dir = dir;
    f->pins[f->num_pins++] = p;
  };
  if (is_source) {
    add_pin(1u); // Output
  } else {
    // Provide 1 input + 2 output pins so splitters, codecs, and renderers all connect cleanly
    add_pin(0u); // Input
    add_pin(1u); // Output 0 (video)
    add_pin(1u); // Output 1 (audio)
  }
  return to32(f);
}

URN_MS_ABI DWORD qz_AMGetErrorTextA(uint32_t hr, LPSTR dst, DWORD max_len) {
  if (!dst || max_len == 0) return 0;
  char tmp[128];
  const char* msg = nullptr;
  switch (hr) {
    case 0x00000000u: msg = "S_OK"; break;
    case 0x80040154u: msg = "Class not registered"; break;
    case 0x80040218u: msg = "No combination of filters could be found to render the stream"; break;
    case 0x8007007eu: msg = "The specified module could not be found"; break;
    default:
      std::snprintf(tmp, sizeof(tmp), "DirectShow error 0x%08X", hr);
      msg = tmp;
      break;
  }
  size_t len = std::min<size_t>(std::strlen(msg), max_len - 1);
  std::memcpy(dst, msg, len);
  dst[len] = '\0';
  return static_cast<DWORD>(len);
}

URN_MS_ABI DWORD qz_AMGetErrorTextW(uint32_t hr, LPWSTR dst, DWORD max_len) {
  if (!dst || max_len == 0) return 0;
  char tmp[128];
  std::snprintf(tmp, sizeof(tmp), "DirectShow error 0x%08X", hr);
  std::u16string w = utf::utf8_to_utf16(tmp);
  size_t len = std::min<size_t>(w.size(), max_len - 1);
  std::memcpy(dst, w.data(), len * sizeof(char16_t));
  dst[len] = 0;
  return static_cast<DWORD>(len);
}

} // namespace

void register_wow32_dshow() {
  Runtime::instance().register_api_both<&qz_AMGetErrorTextA>("quartz.dll", "AMGetErrorTextA");
  Runtime::instance().register_api_both<&qz_AMGetErrorTextW>("quartz.dll", "AMGetErrorTextW");
}

uint32_t create_dshow_filter_graph32(uint32_t riid32, uint32_t ppv32) {
  auto* g = new (low32_calloc(1, sizeof(DShowGraph32))) DShowGraph32();
  g->vtbl32 = get_vtbl_dsg_graph();
  g->media_ctrl   = DShowSubObj32{get_vtbl_dsg_ctrl(),   g};
  g->media_seek   = DShowSubObj32{get_vtbl_dsg_seek(),   g};
  g->media_pos    = DShowSubObj32{get_vtbl_dsg_pos(),    g};
  g->media_event  = DShowSubObj32{get_vtbl_dsg_event(),  g};
  g->media_evsink = DShowSubObj32{get_vtbl_dsg_evsink(), g};
  g->basic_audio  = DShowSubObj32{get_vtbl_dsg_audio(),  g};
  g->basic_video = DShowSubObj32{get_vtbl_dsg_bvideo(), g};
  g->video_win   = DShowSubObj32{get_vtbl_dsg_vwin(),   g};

  uint32_t qi_args[3] = {to32(g), riid32, ppv32};
  uint32_t hr = dsg_qi_common(g, qi_args);
  // Balance initial refcount=1
  if (hr == 0) g->refs.fetch_sub(1);
  else destroy_dshow_graph(g);
  URN_INFO("dshow", "CoCreateInstance(CLSID_FilterGraph) -> hr=0x%x obj=0x%08x", hr, to32(g));
  return hr;
}

uint32_t create_dshow_renderer_filter32(uint32_t clsid_d1, uint32_t riid32, uint32_t ppv32) {
  uint32_t f32 = create_dshow_base_filter32(nullptr, false);
  auto* f = static_cast<DShowFilter32*>(p32(f32));
  uint32_t qa[3] = {f32, riid32, ppv32};
  uint32_t hr = dsf_qi_common(f, qa);
  if (hr == 0) f->refs.fetch_sub(1);
  else { f->~DShowFilter32(); low32_free(f); }
  URN_INFO("dshow", "CoCreateInstance(CLSID_VideoRenderer 0x%08x) -> hr=0x%x obj=0x%08x", clsid_d1, hr, f32);
  return hr;
}

} // namespace urn::win32
