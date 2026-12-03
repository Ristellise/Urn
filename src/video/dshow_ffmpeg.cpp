#include "win32/wow32_bridge.hpp"
#include "win32/lowmem32.hpp"
#include "win32/runtime.hpp"
#include "win32/win32_types.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <SDL3/SDL.h>
#include <atomic>
#include <chrono>
#include <cstring>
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

struct DShowGraph32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  std::mutex mtx;
  std::string file_path;
  AVFormatContext* fmt = nullptr;
  AVCodecContext* vdec = nullptr;
  AVCodecContext* adec = nullptr;
  SwsContext* sws = nullptr;
  SwrContext* swr = nullptr;
  int vstream = -1;
  int astream = -1;
  int width = 0, height = 0;
  int64_t duration_100ns = 0;
  int64_t pos_100ns = 0;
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

  DShowSubObj32 media_ctrl{};
  DShowSubObj32 media_seek{};
  DShowSubObj32 media_event{};
  DShowSubObj32 basic_audio{};
  DShowSubObj32 video_win{};
};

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
  // IMediaSeeking (36b73880) / IMediaPosition (56a868b2)
  if (d1 == 0x36b73880u || d1 == 0x56a868b2u) {
    g->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(&g->media_seek);
    return 0;
  }
  // IMediaEvent (56a868b6) / IMediaEventEx (56a868c0)
  if (d1 == 0x56a868b6u || d1 == 0x56a868c0u) {
    g->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(&g->media_event);
    return 0;
  }
  // IBasicAudio (56a868b3)
  if (d1 == 0x56a868b3u) {
    g->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(&g->basic_audio);
    return 0;
  }
  // IVideoWindow (56a868b4) / IBasicVideo (56a868b5)
  if (d1 == 0x56a868b4u || d1 == 0x56a868b5u) {
    g->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(&g->video_win);
    return 0;
  }
  URN_INFO("dshow", "FilterGraph::QueryInterface unknown IID={%08x-%04x-%04x-...} -> E_NOINTERFACE",
           d1, iid[1] & 0xFFFFu, iid[1] >> 16);
  *static_cast<uint32_t*>(p32(a[2])) = 0;
  return 0x80004002u; // E_NOINTERFACE
}

void destroy_dshow_graph(DShowGraph32* g) {
  g->stop_thread.store(true);
  if (g->decode_thread.joinable()) g->decode_thread.join();
  if (g->audio_stream) SDL_DestroyAudioStream(g->audio_stream);
  if (g->sws) sws_freeContext(g->sws);
  if (g->swr) swr_free(&g->swr);
  if (g->vdec) avcodec_free_context(&g->vdec);
  if (g->adec) avcodec_free_context(&g->adec);
  if (g->fmt) avformat_close_input(&g->fmt);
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

// IGraphBuilder methods
uint32_t dsg_AddFilter(const uint32_t* a, cpu::Guest32Regs*) {
  std::string nm = a[2] ? utf::utf16_to_utf8(std::u16string_view(static_cast<LPCWSTR>(p32(a[2])),
                                                                  w16len(static_cast<LPCWSTR>(p32(a[2]))))) : "";
  URN_INFO("dshow", "IGraphBuilder::AddFilter(filter=0x%08x, name='%s')", a[1], nm.c_str());
  return 0; // S_OK
}
uint32_t dsg_RemoveFilter(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t dsg_Connect(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t dsg_Render(const uint32_t* a, cpu::Guest32Regs*) {
  URN_INFO("dshow", "IGraphBuilder::Render(pin=0x%08x)", a[1]);
  return 0;
}
uint32_t dsg_RenderFile(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = static_cast<DShowGraph32*>(p32(a[0]));
  if (!a[1]) return 0x80070057u;
  auto* ws = static_cast<LPCWSTR>(p32(a[1]));
  std::string wp = utf::utf16_to_utf8(std::u16string_view(ws, w16len(ws)));
  auto hp = Runtime::instance().vfs.to_host_path(wp);
  g->file_path = hp.string();
  URN_INFO("dshow", "IGraphBuilder::RenderFile('%s' -> '%s')", wp.c_str(), g->file_path.c_str());

  if (avformat_open_input(&g->fmt, g->file_path.c_str(), nullptr, nullptr) < 0) {
    URN_WARN("dshow", "FFmpeg failed to open '%s'", g->file_path.c_str());
    return 0x80040218u; // VFW_E_CANNOT_RENDER
  }
  avformat_find_stream_info(g->fmt, nullptr);
  if (g->fmt->duration > 0) {
    g->duration_100ns = g->fmt->duration * 10; // AV_TIME_BASE (us) -> 100ns
  }
  for (unsigned i = 0; i < g->fmt->nb_streams; ++i) {
    auto* par = g->fmt->streams[i]->codecpar;
    if (par->codec_type == AVMEDIA_TYPE_VIDEO && g->vstream < 0) {
      g->vstream = static_cast<int>(i);
      g->width = par->width;
      g->height = par->height;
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
  URN_INFO("dshow", "FFmpeg opened DirectShow media (%dx%d, dur=%.2fs)",
           g->width, g->height, static_cast<double>(g->duration_100ns) / 1e7);
  return 0; // S_OK
}

void notify_dshow_complete(DShowGraph32* g) {
  g->completed.store(true);
  if (g->event_h32) {
    using SetEvFn = BOOL (URN_MS_ABI*)(HANDLE);
    if (auto* m = Runtime::instance().find_loaded_module("kernel32.dll")) {
      if (auto fn = reinterpret_cast<SetEvFn>(Runtime::instance().get_host_proc_address("kernel32.dll", "SetEvent"))) {
        fn(unwrap_h32(g->event_h32));
      }
    }
  }
  if (g->notify_hwnd && g->notify_msg) {
    post_wow32_message(g->notify_hwnd, g->notify_msg, 0, static_cast<int32_t>(g->notify_lparam));
  }
}

uint32_t dsg_AddSourceFilter(const uint32_t* a, cpu::Guest32Regs* regs) {
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0;
  uint32_t rf_args[3] = {a[0], a[1], 0};
  return dsg_RenderFile(rf_args, regs);
}

// IMediaControl (slots 7..15: Run=7, Pause=8, Stop=9, GetState=10)
uint32_t dsg_ctrl_Run(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (!g) return 0x80004005u;
  g->state = 2;
  if (!g->fmt) {
    notify_dshow_complete(g);
    return 0;
  }
  if (!g->decode_thread.joinable()) {
    g->stop_thread.store(false);
    g->decode_thread = std::thread([g]() {
      if (g->adec) {
        SDL_InitSubSystem(SDL_INIT_AUDIO);
        SDL_AudioSpec spec{SDL_AUDIO_S16, 2, 48000};
        g->audio_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
        if (g->audio_stream) SDL_ResumeAudioStreamDevice(g->audio_stream);
        AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_STEREO;
        swr_alloc_set_opts2(&g->swr, &out_ch, AV_SAMPLE_FMT_S16, 48000,
                            &g->adec->ch_layout, g->adec->sample_fmt, g->adec->sample_rate, 0, nullptr);
        if (g->swr) swr_init(g->swr);
      }
      AVPacket* pkt = av_packet_alloc();
      AVFrame* frm = av_frame_alloc();
      auto t0 = std::chrono::steady_clock::now();
      while (!g->stop_thread.load()) {
        if (g->state == 1) {
          std::this_thread::sleep_for(std::chrono::milliseconds(16));
          t0 += std::chrono::milliseconds(16);
          continue;
        }
        if (av_read_frame(g->fmt, pkt) < 0) break;
        if (pkt->stream_index == g->astream && g->adec && g->swr && g->audio_stream) {
          if (avcodec_send_packet(g->adec, pkt) >= 0) {
            while (avcodec_receive_frame(g->adec, frm) >= 0) {
              uint8_t s16[16384];
              uint8_t* out_p[1] = {s16};
              int n = swr_convert(g->swr, out_p, 4096, const_cast<const uint8_t**>(frm->extended_data), frm->nb_samples);
              if (n > 0) SDL_PutAudioStreamData(g->audio_stream, s16, n * 4);
            }
          }
        }
        av_packet_unref(pkt);
        auto now = std::chrono::steady_clock::now();
        g->pos_100ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - t0).count() / 100;
        if (g->duration_100ns > 0 && g->pos_100ns >= g->duration_100ns) break;
      }
      av_frame_free(&frm);
      av_packet_free(&pkt);
      if (!g->stop_thread.load()) {
        g->pos_100ns = g->duration_100ns;
        notify_dshow_complete(g);
      }
    });
  }
  return 0;
}
uint32_t dsg_ctrl_Pause(const uint32_t* a, cpu::Guest32Regs*) {
  if (auto* g = graph_from_any(a[0])) g->state = 1;
  return 0;
}
uint32_t dsg_ctrl_Stop(const uint32_t* a, cpu::Guest32Regs*) {
  if (auto* g = graph_from_any(a[0])) {
    g->state = 0;
    g->stop_thread.store(true);
  }
  return 0;
}
uint32_t dsg_ctrl_GetState(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (a[2] && g) *static_cast<int32_t*>(p32(a[2])) = g->state;
  return 0;
}

// IMediaSeeking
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
uint32_t dsg_seek_SetPositions(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (g && a[1]) std::memcpy(&g->pos_100ns, p32(a[1]), 8);
  return 0;
}
uint32_t dsg_seek_IsFormatSupported(const uint32_t*, cpu::Guest32Regs*) { return 0; }

// IMediaEventEx (slots 0..15)
uint32_t dsg_ev_GetEventHandle(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (!g || !a[1]) return 0x80004003u;
  if (!g->event_h32) {
    using EvFn = HANDLE (URN_MS_ABI*)(void*, BOOL, BOOL, LPCWSTR);
    if (auto* m = Runtime::instance().find_loaded_module("kernel32.dll")) {
      if (auto fn = reinterpret_cast<EvFn>(Runtime::instance().get_host_proc_address("kernel32.dll", "CreateEventW"))) {
        g->event_h32 = wrap_h32(fn(nullptr, 1, g->completed.load() ? 1 : 0, nullptr));
      }
    }
  }
  *static_cast<uint32_t*>(p32(a[1])) = g->event_h32;
  return 0;
}
uint32_t dsg_ev_GetEvent(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = graph_from_any(a[0]);
  if (g && g->completed.exchange(false)) {
    if (a[1]) *static_cast<int32_t*>(p32(a[1])) = 1; // EC_COMPLETE
    if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0;
    if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0;
    return 0;
  }
  return 0x80004004u; // E_ABORT (no event)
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
  if (auto* g = graph_from_any(a[0])) g->volume_mb = static_cast<int32_t>(a[1]);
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
    });
  }
  return s_v;
}
uint32_t get_vtbl_dsg_seek() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_dshow_vtbl("seek", 24, {
      {0,  {3, dsg_sub_QI}}, {1, {1, dsg_sub_AddRef}}, {2, {1, dsg_sub_Release}},
      {5,  {2, dsg_seek_IsFormatSupported}},
      {10, {2, dsg_seek_GetDuration}},
      {12, {2, dsg_seek_GetCurrentPosition}},
      {14, {5, dsg_seek_SetPositions}},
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
      {9,  {2, dsg_vwin_ok0}}, // put_WindowStyle
      {19, {2, dsg_vwin_ok0}}, // put_Visible
      {29, {2, dsg_vwin_put_Owner}},
      {31, {2, dsg_vwin_ok0}}, // put_MessageDrain
      {39, {5, dsg_vwin_ok0}}, // SetWindowPosition
    });
  }
  return s_v;
}
uint32_t get_vtbl_dsg_graph() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_dshow_vtbl("graph", 20, {
      {0,  {3, dsg_QI}}, {1, {1, dsg_AddRef}}, {2, {1, dsg_Release}},
      {3,  {3, dsg_AddFilter}},
      {4,  {2, dsg_RemoveFilter}},
      {7,  {4, dsg_Connect}},  // ConnectDirect
      {11, {3, dsg_Connect}},  // Connect
      {12, {2, dsg_Render}},   // Render
      {13, {3, dsg_RenderFile}},
      {14, {4, dsg_AddSourceFilter}},
    });
  }
  return s_v;
}

uint32_t qz_AMGetErrorTextA(const uint32_t* a, cpu::Guest32Regs*) {
  // DWORD AMGetErrorTextA(HRESULT hr, char* pbuffer, DWORD MaxLen)
  uint32_t hr = a[0], max_len = a[2];
  if (!a[1] || max_len == 0) return 0;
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
  auto* dst = static_cast<char*>(p32(a[1]));
  std::memcpy(dst, msg, len);
  dst[len] = '\0';
  return static_cast<uint32_t>(len);
}

uint32_t qz_AMGetErrorTextW(const uint32_t* a, cpu::Guest32Regs*) {
  // DWORD AMGetErrorTextW(HRESULT hr, WCHAR* pbuffer, DWORD MaxLen)
  uint32_t hr = a[0], max_len = a[2];
  if (!a[1] || max_len == 0) return 0;
  char tmp[128];
  std::snprintf(tmp, sizeof(tmp), "DirectShow error 0x%08X", hr);
  std::u16string w = utf::utf8_to_utf16(tmp);
  size_t len = std::min<size_t>(w.size(), max_len - 1);
  auto* dst = static_cast<char16_t*>(p32(a[1]));
  std::memcpy(dst, w.data(), len * sizeof(char16_t));
  dst[len] = 0;
  return static_cast<uint32_t>(len);
}

} // namespace

void register_wow32_dshow() {
  reg32_custom("quartz.dll", "AMGetErrorTextA", 3, qz_AMGetErrorTextA);
  reg32_custom("quartz.dll", "AMGetErrorTextW", 3, qz_AMGetErrorTextW);
}

uint32_t create_dshow_filter_graph32(uint32_t riid32, uint32_t ppv32) {
  auto* g = new (low32_calloc(1, sizeof(DShowGraph32))) DShowGraph32();
  g->vtbl32 = get_vtbl_dsg_graph();
  g->media_ctrl  = DShowSubObj32{get_vtbl_dsg_ctrl(),  g};
  g->media_seek  = DShowSubObj32{get_vtbl_dsg_seek(),  g};
  g->media_event = DShowSubObj32{get_vtbl_dsg_event(), g};
  g->basic_audio = DShowSubObj32{get_vtbl_dsg_audio(), g};
  g->video_win   = DShowSubObj32{get_vtbl_dsg_vwin(),  g};

  uint32_t qi_args[3] = {to32(g), riid32, ppv32};
  uint32_t hr = dsg_qi_common(g, qi_args);
  // Balance initial refcount=1
  if (hr == 0) g->refs.fetch_sub(1);
  else destroy_dshow_graph(g);
  URN_INFO("dshow", "CoCreateInstance(CLSID_FilterGraph) -> hr=0x%x obj=0x%08x", hr, to32(g));
  return hr;
}

} // namespace urn::win32
