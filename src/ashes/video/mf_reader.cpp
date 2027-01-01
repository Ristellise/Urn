#include "cpu/exec_backend.hpp"
#include "ashes/video/mf_internal.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <cstring>
#include <deque>
#include <mutex>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace urn::video {

namespace {

constexpr LONG kMF_E_INVALIDSTREAMNUMBER = static_cast<LONG>(0xC00D36B3u);
constexpr LONG kE_FAIL                   = static_cast<LONG>(0x80004005u);
constexpr LONG kE_NOTIMPL                = static_cast<LONG>(0x80004001u);

constexpr DWORD kFirstVideoStream = 0xFFFFFFFCu;
constexpr DWORD kFirstAudioStream = 0xFFFFFFFDu;
constexpr DWORD kAllStreams       = 0xFFFFFFFEu;
constexpr DWORD kAnyStream        = 0xFFFFFFFEu;
constexpr DWORD kMediaSourceIdx   = 0xFFFFFFFFu;

// Guest IMFByteStream COM vtable helpers (for Unity embedded VideoClip streams!)
// IMFByteStream slots: [0]QI [1]AddRef [2]Release [3]GetCapabilities [4]GetLength [5]SetLength
//                      [6]GetCurrentPosition [7]SetCurrentPosition [8]IsEndOfStream [9]Read ... [13]Seek
using FnBsAddRef = ULONG (URN_MS_ABI *)(void*);
using FnBsRelease = ULONG (URN_MS_ABI *)(void*);
using FnBsGetLen = LONG (URN_MS_ABI *)(void*, uint64_t*);
using FnBsRead   = LONG (URN_MS_ABI *)(void*, BYTE*, ULONG, ULONG*);
using FnBsSeek   = LONG (URN_MS_ABI *)(void*, int32_t, int64_t, DWORD, uint64_t*);

struct GuestByteStreamIO {
  void* bs = nullptr;
  int64_t length = -1;
};

int avio_guest_read(void* opaque, uint8_t* buf, int buf_size) {
  auto* io = static_cast<GuestByteStreamIO*>(opaque);
  if (!io || !io->bs) return AVERROR_EOF;
  auto** vtbl = *reinterpret_cast<void***>(io->bs);
  int got = 0;
  LONG hr = static_cast<LONG>(cpu::backend().call_guest64(
      reinterpret_cast<uint64_t>(vtbl[9]),
      reinterpret_cast<uint64_t>(io->bs),
      reinterpret_cast<uint64_t>(buf),
      static_cast<uint64_t>(static_cast<ULONG>(buf_size)),
      reinterpret_cast<uint64_t>(&got)));
  if (hr < 0 || got <= 0) return AVERROR_EOF;
  return got;
}

int64_t avio_guest_seek(void* opaque, int64_t offset, int whence) {
  auto* io = static_cast<GuestByteStreamIO*>(opaque);
  if (!io || !io->bs) return -1;
  auto** vtbl = *reinterpret_cast<void***>(io->bs);
  auto query_len = [&]() {
    if (io->length < 0) {
      uint64_t len = 0;
      LONG hr = static_cast<LONG>(cpu::backend().call_guest64(
          reinterpret_cast<uint64_t>(vtbl[4]),
          reinterpret_cast<uint64_t>(io->bs),
          reinterpret_cast<uint64_t>(&len)));
      if (hr >= 0) io->length = static_cast<int64_t>(len);
    }
  };
  if (whence == AVSEEK_SIZE) {
    query_len();
    return io->length;
  }
  int32_t origin = 0; // msoBegin
  int64_t target = offset;
  if (whence == SEEK_CUR) {
    origin = 1; // msoCurrent
  } else if (whence == SEEK_END) {
    query_len();
    origin = 0;
    target = (io->length >= 0) ? (io->length + offset) : 0;
  }
  uint64_t new_pos = 0;
  LONG hr = static_cast<LONG>(cpu::backend().call_guest64(
      reinterpret_cast<uint64_t>(vtbl[13]),
      reinterpret_cast<uint64_t>(io->bs),
      static_cast<uint64_t>(static_cast<uint32_t>(origin)),
      static_cast<uint64_t>(target),
      0ULL,
      reinterpret_cast<uint64_t>(&new_pos)));
  return (hr >= 0) ? static_cast<int64_t>(new_pos) : -1;
}

struct MfMediaSource {
  const void* vtbl = nullptr;
  std::atomic<ULONG> refs{1};
  std::string url_host;
  void* guest_bs = nullptr;
};

struct MfSourceResolver {
  const void* vtbl = nullptr;
  std::atomic<ULONG> refs{1};
};

struct MfSourceReader {
  const void* vtbl = nullptr;
  std::atomic<ULONG> refs{1};
  std::mutex mtx;

  AVFormatContext* fmt = nullptr;
  AVIOContext* avio = nullptr;
  GuestByteStreamIO* bs_io = nullptr;

  int v_idx = -1;
  int a_idx = -1;
  AVCodecContext* v_dec = nullptr;
  AVCodecContext* a_dec = nullptr;
  SwsContext* sws = nullptr;
  SwrContext* swr = nullptr;

  bool v_selected = true;
  bool a_selected = true;
  MfGuid v_out_fmt = kMFVideoFormat_NV12;
  bool a_out_float = true;

  uint32_t width = 0, height = 0;
  uint32_t fps_num = 30, fps_den = 1;
  uint32_t a_rate = 48000, a_ch = 2;
  int64_t duration_100ns = 0;

  std::deque<MfSample*> v_queue;
  std::deque<MfSample*> a_queue;
  bool eof = false;

  ~MfSourceReader() {
    for (auto* s : v_queue) reinterpret_cast<FnBsRelease>((*reinterpret_cast<void***>(s))[2])(s);
    for (auto* s : a_queue) reinterpret_cast<FnBsRelease>((*reinterpret_cast<void***>(s))[2])(s);
    if (sws) sws_freeContext(sws);
    if (swr) swr_free(&swr);
    if (v_dec) avcodec_free_context(&v_dec);
    if (a_dec) avcodec_free_context(&a_dec);
    if (fmt) avformat_close_input(&fmt);
    if (avio) { av_freep(&avio->buffer); avio_context_free(&avio); }
    if (bs_io) {
      if (bs_io->bs) {
        auto** vtbl = *reinterpret_cast<void***>(bs_io->bs);
        cpu::backend().call_guest64(
            reinterpret_cast<uint64_t>(vtbl[2]),
            reinterpret_cast<uint64_t>(bs_io->bs));
      }
      delete bs_io;
    }
  }
};

template <typename T>
URN_MS_ABI LONG mfr_qi(T* s, const MfGuid*, void** ppv) { if (!ppv) return kE_FAIL; s->refs.fetch_add(1); *ppv = s; return 0; }
template <typename T> URN_MS_ABI ULONG mfr_addref(T* s)  { return s->refs.fetch_add(1) + 1; }
template <typename T> URN_MS_ABI ULONG mfr_release(T* s) { ULONG r = s->refs.fetch_sub(1) - 1; if (r == 0) delete s; return r; }

int resolve_stream_idx(const MfSourceReader* r, DWORD mf_idx) {
  if (mf_idx == kFirstVideoStream) return r->v_idx;
  if (mf_idx == kFirstAudioStream) return r->a_idx;
  if (r->fmt && mf_idx < r->fmt->nb_streams) return static_cast<int>(mf_idx);
  return -1;
}

MfAttributes* build_video_media_type(const MfSourceReader* r, const MfGuid& sub) {
  auto* mt = create_mf_attributes(true);
  mf_attr_set_guid(mt, kMF_MT_MAJOR_TYPE, kMFMediaType_Video);
  mf_attr_set_guid(mt, kMF_MT_SUBTYPE, sub);
  mf_attr_set_u64(mt, kMF_MT_FRAME_SIZE, (static_cast<uint64_t>(r->width) << 32) | r->height);
  mf_attr_set_u64(mt, kMF_MT_FRAME_RATE, (static_cast<uint64_t>(r->fps_num) << 32) | r->fps_den);
  mf_attr_set_u64(mt, kMF_MT_PIXEL_ASPECT_RATIO, (1ULL << 32) | 1ULL);
  mf_attr_set_u32(mt, kMF_MT_INTERLACE_MODE, 2); // Progressive
  mf_attr_set_u32(mt, kMF_MT_ALL_SAMPLES_INDEPENDENT, 1);
  uint32_t stride = (sub == kMFVideoFormat_NV12) ? r->width : (r->width * 4);
  mf_attr_set_u32(mt, kMF_MT_DEFAULT_STRIDE, stride);
  return mt;
}

MfAttributes* build_audio_media_type(const MfSourceReader* r, bool is_float) {
  auto* mt = create_mf_attributes(true);
  mf_attr_set_guid(mt, kMF_MT_MAJOR_TYPE, kMFMediaType_Audio);
  mf_attr_set_guid(mt, kMF_MT_SUBTYPE, is_float ? kMFAudioFormat_Float : kMFAudioFormat_PCM);
  uint32_t bits = is_float ? 32 : 16;
  uint32_t align = r->a_ch * (bits / 8);
  mf_attr_set_u32(mt, kMF_MT_AUDIO_NUM_CHANNELS, r->a_ch);
  mf_attr_set_u32(mt, kMF_MT_AUDIO_SAMPLES_PER_SEC, r->a_rate);
  mf_attr_set_u32(mt, kMF_MT_AUDIO_BITS_PER_SAMPLE, bits);
  mf_attr_set_u32(mt, kMF_MT_AUDIO_BLOCK_ALIGNMENT, align);
  mf_attr_set_u32(mt, kMF_MT_AUDIO_AVG_BYTES_PER_SEC, r->a_rate * align);
  return mt;
}

void decode_next_packet(MfSourceReader* r) {
  if (!r->fmt || r->eof) return;
  AVPacket* pkt = av_packet_alloc();
  AVFrame* frm = av_frame_alloc();

  for (int tries = 0; tries < 64; ++tries) {
    int rr = av_read_frame(r->fmt, pkt);
    if (rr < 0) {
      r->eof = true;
      break;
    }

    if (pkt->stream_index == r->v_idx && r->v_dec && r->v_selected) {
      if (avcodec_send_packet(r->v_dec, pkt) >= 0) {
        while (avcodec_receive_frame(r->v_dec, frm) >= 0) {
          AVPixelFormat dst_pix = (r->v_out_fmt == kMFVideoFormat_NV12) ? AV_PIX_FMT_NV12 : AV_PIX_FMT_BGRA;
          if (!r->sws) {
            r->sws = sws_getContext(frm->width, frm->height, static_cast<AVPixelFormat>(frm->format),
                                    static_cast<int>(r->width), static_cast<int>(r->height), dst_pix,
                                    SWS_BILINEAR, nullptr, nullptr, nullptr);
          }
          size_t out_bytes = (dst_pix == AV_PIX_FMT_NV12)
                                 ? (static_cast<size_t>(r->width) * r->height * 3 / 2)
                                 : (static_cast<size_t>(r->width) * r->height * 4);
          auto* mb = create_mf_buffer(out_bytes);
          mb->cur_len = static_cast<DWORD>(out_bytes);
          uint8_t* dst_data[4]{};
          int dst_linesize[4]{};
          av_image_fill_arrays(dst_data, dst_linesize, mb->data.data(), dst_pix,
                               static_cast<int>(r->width), static_cast<int>(r->height), 1);
          if (r->sws) {
            sws_scale(r->sws, frm->data, frm->linesize, 0, frm->height, dst_data, dst_linesize);
          }
          auto* smp = create_mf_sample();
          AVRational tb = r->fmt->streams[r->v_idx]->time_base;
          int64_t pts = (frm->best_effort_timestamp != AV_NOPTS_VALUE) ? frm->best_effort_timestamp : 0;
          smp->sample_time = av_rescale_q(pts, tb, AVRational{1, 10000000});
          smp->sample_duration = (r->fps_num > 0) ? (10000000LL * r->fps_den / r->fps_num) : 333333LL;
          smp->buffers.push_back(mb); // takes ownership of initial ref
          r->v_queue.push_back(smp);
        }
      }
      av_packet_unref(pkt);
      if (!r->v_queue.empty()) break;
    } else if (pkt->stream_index == r->a_idx && r->a_dec && r->a_selected) {
      if (avcodec_send_packet(r->a_dec, pkt) >= 0) {
        while (avcodec_receive_frame(r->a_dec, frm) >= 0) {
          AVSampleFormat out_sf = r->a_out_float ? AV_SAMPLE_FMT_FLT : AV_SAMPLE_FMT_S16;
          if (!r->swr) {
            AVChannelLayout out_ch{};
            av_channel_layout_default(&out_ch, static_cast<int>(r->a_ch));
            swr_alloc_set_opts2(&r->swr, &out_ch, out_sf, static_cast<int>(r->a_rate),
                                &r->a_dec->ch_layout, r->a_dec->sample_fmt, r->a_dec->sample_rate,
                                0, nullptr);
            swr_init(r->swr);
            av_channel_layout_uninit(&out_ch);
          }
          int out_samples = swr_get_out_samples(r->swr, frm->nb_samples);
          int bps = r->a_out_float ? 4 : 2;
          auto* mb = create_mf_buffer(static_cast<size_t>(std::max(out_samples, 1)) * r->a_ch * bps);
          uint8_t* out_planes[1] = {mb->data.data()};
          int got = swr_convert(r->swr, out_planes, out_samples,
                                const_cast<const uint8_t**>(frm->extended_data), frm->nb_samples);
          if (got > 0) {
            mb->cur_len = static_cast<DWORD>(static_cast<size_t>(got) * r->a_ch * bps);
            auto* smp = create_mf_sample();
            AVRational tb = r->fmt->streams[r->a_idx]->time_base;
            int64_t pts = (frm->best_effort_timestamp != AV_NOPTS_VALUE) ? frm->best_effort_timestamp : 0;
            smp->sample_time = av_rescale_q(pts, tb, AVRational{1, 10000000});
            smp->sample_duration = static_cast<int64_t>(got) * 10000000LL / static_cast<int64_t>(r->a_rate);
            smp->buffers.push_back(mb);
            r->a_queue.push_back(smp);
          } else {
            mfr_release(mb);
          }
        }
      }
      av_packet_unref(pkt);
      if (!r->a_queue.empty()) break;
    } else {
      av_packet_unref(pkt);
    }
  }
  av_frame_free(&frm);
  av_packet_free(&pkt);
}

// --- IMFSourceReader COM methods (slots 3..13) ---
URN_MS_ABI LONG sr_GetStreamSelection(MfSourceReader* r, DWORD idx, BOOL* sel) {
  int s = resolve_stream_idx(r, idx);
  if (s < 0) return kMF_E_INVALIDSTREAMNUMBER;
  if (sel) *sel = (s == r->v_idx) ? (r->v_selected ? 1 : 0) : (r->a_selected ? 1 : 0);
  return 0;
}

URN_MS_ABI LONG sr_SetStreamSelection(MfSourceReader* r, DWORD idx, BOOL sel) {
  std::lock_guard<std::mutex> lock(r->mtx);
  if (idx == kAllStreams) { r->v_selected = (sel != 0); r->a_selected = (sel != 0); return 0; }
  int s = resolve_stream_idx(r, idx);
  if (s < 0) return kMF_E_INVALIDSTREAMNUMBER;
  if (s == r->v_idx) r->v_selected = (sel != 0);
  else if (s == r->a_idx) r->a_selected = (sel != 0);
  return 0;
}

URN_MS_ABI LONG sr_GetNativeMediaType(MfSourceReader* r, DWORD idx, DWORD mt_idx, MfAttributes** out) {
  if (mt_idx > 0) return static_cast<LONG>(0xC00D36B9u); // MF_E_NO_MORE_TYPES
  int s = resolve_stream_idx(r, idx);
  if (s < 0 || !out) return kMF_E_INVALIDSTREAMNUMBER;
  if (s == r->v_idx) *out = build_video_media_type(r, r->v_out_fmt);
  else if (s == r->a_idx) *out = build_audio_media_type(r, r->a_out_float);
  else return kMF_E_INVALIDSTREAMNUMBER;
  return 0;
}

URN_MS_ABI LONG sr_GetCurrentMediaType(MfSourceReader* r, DWORD idx, MfAttributes** out) {
  return sr_GetNativeMediaType(r, idx, 0, out);
}

URN_MS_ABI LONG sr_SetCurrentMediaType(MfSourceReader* r, DWORD idx, DWORD*, MfAttributes* mt) {
  std::lock_guard<std::mutex> lock(r->mtx);
  int s = resolve_stream_idx(r, idx);
  if (s < 0 || !mt) return kMF_E_INVALIDSTREAMNUMBER;
  MfGuid sub{};
  if (mf_attr_get_guid(mt, kMF_MT_SUBTYPE, &sub)) {
    if (s == r->v_idx) {
      r->v_out_fmt = (sub == kMFVideoFormat_RGB32 || sub == kMFVideoFormat_ARGB32) ? sub : kMFVideoFormat_NV12;
      if (r->sws) { sws_freeContext(r->sws); r->sws = nullptr; }
    } else if (s == r->a_idx) {
      r->a_out_float = (sub == kMFAudioFormat_Float);
      if (r->swr) { swr_free(&r->swr); }
    }
  }
  return 0;
}

URN_MS_ABI LONG sr_SetCurrentPosition(MfSourceReader* r, const MfGuid*, const void* var_pos) {
  std::lock_guard<std::mutex> lock(r->mtx);
  int64_t pos_100ns = 0;
  if (var_pos) std::memcpy(&pos_100ns, static_cast<const uint8_t*>(var_pos) + 8, 8);
  int64_t ts = av_rescale(pos_100ns, AV_TIME_BASE, 10000000LL);
  if (r->fmt) av_seek_frame(r->fmt, -1, ts, AVSEEK_FLAG_BACKWARD);
  if (r->v_dec) avcodec_flush_buffers(r->v_dec);
  if (r->a_dec) avcodec_flush_buffers(r->a_dec);
  r->v_queue.clear();
  r->a_queue.clear();
  r->eof = false;
  return 0;
}

URN_MS_ABI LONG sr_ReadSample(MfSourceReader* r, DWORD idx, DWORD /*ctrl_flags*/,
                              DWORD* actual_idx, DWORD* stream_flags, int64_t* timestamp, MfSample** sample_out) {
  std::lock_guard<std::mutex> lock(r->mtx);
  if (actual_idx) *actual_idx = 0;
  if (stream_flags) *stream_flags = 0;
  if (timestamp) *timestamp = 0;
  if (sample_out) *sample_out = nullptr;

  bool want_v = (idx == kAnyStream || idx == kFirstVideoStream || static_cast<int>(idx) == r->v_idx);
  bool want_a = (idx == kAnyStream || idx == kFirstAudioStream || static_cast<int>(idx) == r->a_idx);

  for (int i = 0; i < 64 && !r->eof; ++i) {
    if (want_v && !r->v_queue.empty()) break;
    if (want_a && !r->a_queue.empty()) break;
    decode_next_packet(r);
  }

  MfSample* s = nullptr;
  int sidx = -1;
  if (want_v && !r->v_queue.empty()) {
    s = r->v_queue.front(); r->v_queue.pop_front(); sidx = r->v_idx;
  } else if (want_a && !r->a_queue.empty()) {
    s = r->a_queue.front(); r->a_queue.pop_front(); sidx = r->a_idx;
  }

  if (!s) {
    if (stream_flags) *stream_flags = 2; // MF_SOURCE_READERF_ENDOFSTREAM
    return 0;
  }
  if (actual_idx) *actual_idx = static_cast<DWORD>(sidx);
  if (timestamp) *timestamp = s->sample_time;
  if (sample_out) *sample_out = s;
  else reinterpret_cast<FnBsRelease>((*reinterpret_cast<void***>(s))[2])(s);
  return 0;
}

URN_MS_ABI LONG sr_Flush(MfSourceReader* r, DWORD) {
  std::lock_guard<std::mutex> lock(r->mtx);
  if (r->v_dec) avcodec_flush_buffers(r->v_dec);
  if (r->a_dec) avcodec_flush_buffers(r->a_dec);
  r->v_queue.clear();
  r->a_queue.clear();
  return 0;
}
URN_MS_ABI LONG sr_GetServiceForStream(MfSourceReader*, DWORD, const MfGuid*, const MfGuid*, void** ppv) {
  if (ppv) *ppv = nullptr;
  return kE_NOTIMPL;
}
URN_MS_ABI LONG sr_GetPresentationAttribute(MfSourceReader* r, DWORD idx, const MfGuid* attr, void* pv) {
  if (idx == kMediaSourceIdx && attr && *attr == kMF_PD_DURATION && pv) {
    std::memset(pv, 0, 24);
    WORD vt = 21; // VT_UI8
    std::memcpy(pv, &vt, 2);
    std::memcpy(static_cast<uint8_t*>(pv) + 8, &r->duration_100ns, 8);
    return 0;
  }
  return static_cast<LONG>(0xC00D36E6u);
}

URN_MS_ABI LONG sr_SetNativeMediaType(MfSourceReader*, DWORD, MfAttributes*, DWORD*) { return 0; }
URN_MS_ABI LONG sr_AddTransformForStream(MfSourceReader*, DWORD, void*) { return kE_NOTIMPL; }
URN_MS_ABI LONG sr_RemoveAllTransformsForStream(MfSourceReader*, DWORD) { return 0; }
URN_MS_ABI LONG sr_GetTransformForStream(MfSourceReader*, DWORD, DWORD, MfGuid*, void** ppv) {
  if (ppv) *ppv = nullptr;
  return static_cast<LONG>(0xC00D36B5u); // MF_E_INVALIDINDEX (0 transforms)
}

static const void* const* get_kVtblSourceReader() {
#if defined(URN_HOST_X86_64)
  static const void* const k[] = {
  reinterpret_cast<const void*>(&mfr_qi<MfSourceReader>),
  reinterpret_cast<const void*>(&mfr_addref<MfSourceReader>),
  reinterpret_cast<const void*>(&mfr_release<MfSourceReader>),
  reinterpret_cast<const void*>(&sr_GetStreamSelection),
  reinterpret_cast<const void*>(&sr_SetStreamSelection),
  reinterpret_cast<const void*>(&sr_GetNativeMediaType),
  reinterpret_cast<const void*>(&sr_GetCurrentMediaType),
  reinterpret_cast<const void*>(&sr_SetCurrentMediaType),
  reinterpret_cast<const void*>(&sr_SetCurrentPosition),
  reinterpret_cast<const void*>(&sr_ReadSample),
  reinterpret_cast<const void*>(&sr_Flush),
  reinterpret_cast<const void*>(&sr_GetServiceForStream),
  reinterpret_cast<const void*>(&sr_GetPresentationAttribute),
  reinterpret_cast<const void*>(&sr_SetNativeMediaType),
  reinterpret_cast<const void*>(&sr_AddTransformForStream),
  reinterpret_cast<const void*>(&sr_RemoveAllTransformsForStream),
  reinterpret_cast<const void*>(&sr_GetTransformForStream),
};
  return k;
#else
  static void* const k[] = {
    ::urn::cpu::wrap_com64_slot(&mfr_qi<MfSourceReader>),
    ::urn::cpu::wrap_com64_slot(&mfr_addref<MfSourceReader>),
    ::urn::cpu::wrap_com64_slot(&mfr_release<MfSourceReader>),
    ::urn::cpu::wrap_com64_slot(&sr_GetStreamSelection),
    ::urn::cpu::wrap_com64_slot(&sr_SetStreamSelection),
    ::urn::cpu::wrap_com64_slot(&sr_GetNativeMediaType),
    ::urn::cpu::wrap_com64_slot(&sr_GetCurrentMediaType),
    ::urn::cpu::wrap_com64_slot(&sr_SetCurrentMediaType),
    ::urn::cpu::wrap_com64_slot(&sr_SetCurrentPosition),
    ::urn::cpu::wrap_com64_slot(&sr_ReadSample),
    ::urn::cpu::wrap_com64_slot(&sr_Flush),
    ::urn::cpu::wrap_com64_slot(&sr_GetServiceForStream),
    ::urn::cpu::wrap_com64_slot(&sr_GetPresentationAttribute),
    ::urn::cpu::wrap_com64_slot(&sr_SetNativeMediaType),
    ::urn::cpu::wrap_com64_slot(&sr_AddTransformForStream),
    ::urn::cpu::wrap_com64_slot(&sr_RemoveAllTransformsForStream),
    ::urn::cpu::wrap_com64_slot(&sr_GetTransformForStream),
  };
  return k;
#endif
}

MfSourceReader* open_ffmpeg_reader(const std::string* host_url, void* guest_bs) {
  auto* r = new MfSourceReader{};
  r->vtbl = get_kVtblSourceReader();

  if (guest_bs) {
    auto** vtbl = *reinterpret_cast<void***>(guest_bs);
    cpu::backend().call_guest64(
        reinterpret_cast<uint64_t>(vtbl[1]),
        reinterpret_cast<uint64_t>(guest_bs));
    r->bs_io = new GuestByteStreamIO{guest_bs, -1};
    auto* iobuf = static_cast<uint8_t*>(av_malloc(65536));
    r->avio = avio_alloc_context(iobuf, 65536, 0, r->bs_io, &avio_guest_read, nullptr, &avio_guest_seek);
    r->fmt = avformat_alloc_context();
    r->fmt->pb = r->avio;
    r->fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    if (avformat_open_input(&r->fmt, nullptr, nullptr, nullptr) < 0) {
      URN_WARN("video", "FFmpeg failed to open IMFByteStream");
      delete r;
      return nullptr;
    }
  } else if (host_url) {
    if (avformat_open_input(&r->fmt, host_url->c_str(), nullptr, nullptr) < 0) {
      URN_WARN("video", "FFmpeg failed to open '%s'", host_url->c_str());
      delete r;
      return nullptr;
    }
  } else {
    delete r;
    return nullptr;
  }

  if (avformat_find_stream_info(r->fmt, nullptr) < 0) {
    delete r;
    return nullptr;
  }

  r->duration_100ns = (r->fmt->duration != AV_NOPTS_VALUE)
                          ? av_rescale(r->fmt->duration, 10000000LL, AV_TIME_BASE)
                          : 0;

  r->v_idx = av_find_best_stream(r->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  if (r->v_idx >= 0) {
    AVStream* st = r->fmt->streams[r->v_idx];
    const AVCodec* dec = avcodec_find_decoder(st->codecpar->codec_id);
    if (dec) {
      r->v_dec = avcodec_alloc_context3(dec);
      avcodec_parameters_to_context(r->v_dec, st->codecpar);
      if (avcodec_open2(r->v_dec, dec, nullptr) == 0) {
        r->width  = static_cast<uint32_t>(r->v_dec->width);
        r->height = static_cast<uint32_t>(r->v_dec->height);
        AVRational fr = av_guess_frame_rate(r->fmt, st, nullptr);
        if (fr.num > 0 && fr.den > 0) { r->fps_num = fr.num; r->fps_den = fr.den; }
      }
    }
  }

  r->a_idx = av_find_best_stream(r->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
  if (r->a_idx >= 0) {
    AVStream* st = r->fmt->streams[r->a_idx];
    const AVCodec* dec = avcodec_find_decoder(st->codecpar->codec_id);
    if (dec) {
      r->a_dec = avcodec_alloc_context3(dec);
      avcodec_parameters_to_context(r->a_dec, st->codecpar);
      if (avcodec_open2(r->a_dec, dec, nullptr) == 0) {
        r->a_rate = static_cast<uint32_t>(r->a_dec->sample_rate ? r->a_dec->sample_rate : 48000);
        r->a_ch   = static_cast<uint32_t>(r->a_dec->ch_layout.nb_channels ? r->a_dec->ch_layout.nb_channels : 2);
      }
    }
  }

  URN_INFO("video", "FFmpeg MFSourceReader opened (%ux%u @ %u/%u fps, audio=%uHz/%uch, dur=%.2fs)",
           r->width, r->height, r->fps_num, r->fps_den, r->a_rate, r->a_ch,
           static_cast<double>(r->duration_100ns) / 1e7);
  return r;
}

// --- IMFMediaSource / IMFSourceResolver stubs bridging to open_ffmpeg_reader ---
URN_MS_ABI LONG ms_StubOk(MfMediaSource*) { return 0; }
static const void* const* get_kVtblMediaSource() {
#if defined(URN_HOST_X86_64)
  static const void* const k[] = {
  reinterpret_cast<const void*>(&mfr_qi<MfMediaSource>),
  reinterpret_cast<const void*>(&mfr_addref<MfMediaSource>),
  reinterpret_cast<const void*>(&mfr_release<MfMediaSource>),
  reinterpret_cast<const void*>(&ms_StubOk),
  reinterpret_cast<const void*>(&ms_StubOk),
  reinterpret_cast<const void*>(&ms_StubOk),
  reinterpret_cast<const void*>(&ms_StubOk),
  reinterpret_cast<const void*>(&ms_StubOk),
  reinterpret_cast<const void*>(&ms_StubOk),
  reinterpret_cast<const void*>(&ms_StubOk),
  reinterpret_cast<const void*>(&ms_StubOk),
  reinterpret_cast<const void*>(&ms_StubOk),
};
  return k;
#else
  static void* const k[] = {
    ::urn::cpu::wrap_com64_slot(&mfr_qi<MfMediaSource>),
    ::urn::cpu::wrap_com64_slot(&mfr_addref<MfMediaSource>),
    ::urn::cpu::wrap_com64_slot(&mfr_release<MfMediaSource>),
    ::urn::cpu::wrap_com64_slot(&ms_StubOk),
    ::urn::cpu::wrap_com64_slot(&ms_StubOk),
    ::urn::cpu::wrap_com64_slot(&ms_StubOk),
    ::urn::cpu::wrap_com64_slot(&ms_StubOk),
    ::urn::cpu::wrap_com64_slot(&ms_StubOk),
    ::urn::cpu::wrap_com64_slot(&ms_StubOk),
    ::urn::cpu::wrap_com64_slot(&ms_StubOk),
    ::urn::cpu::wrap_com64_slot(&ms_StubOk),
    ::urn::cpu::wrap_com64_slot(&ms_StubOk),
  };
  return k;
#endif
}

URN_MS_ABI LONG res_CreateFromURL(MfSourceResolver*, LPCWSTR url, DWORD, void*, DWORD* obj_type, void** ppObj) {
  if (!url || !ppObj) return kE_FAIL;
  std::string win = utf::wstr_to_utf8(url);
  if (win.starts_with("file:///")) win.erase(0, 8);
  auto* ms = new MfMediaSource{get_kVtblMediaSource(), 1, Runtime::instance().vfs.to_host_path(win).string(), nullptr};
  if (obj_type) *obj_type = 0; // MF_OBJECT_MEDIASOURCE
  *ppObj = ms;
  return 0;
}

URN_MS_ABI LONG res_CreateFromByteStream(MfSourceResolver*, void* bs, LPCWSTR, DWORD, void*, DWORD* obj_type, void** ppObj) {
  if (!bs || !ppObj) return kE_FAIL;
  auto* ms = new MfMediaSource{get_kVtblMediaSource(), 1, {}, bs};
  if (obj_type) *obj_type = 0;
  *ppObj = ms;
  return 0;
}
URN_MS_ABI LONG res_NotImpl(MfSourceResolver*) { return kE_NOTIMPL; }

static const void* const* get_kVtblSourceResolver() {
#if defined(URN_HOST_X86_64)
  static const void* const k[] = {
  reinterpret_cast<const void*>(&mfr_qi<MfSourceResolver>),
  reinterpret_cast<const void*>(&mfr_addref<MfSourceResolver>),
  reinterpret_cast<const void*>(&mfr_release<MfSourceResolver>),
  reinterpret_cast<const void*>(&res_CreateFromURL),
  reinterpret_cast<const void*>(&res_CreateFromByteStream),
  reinterpret_cast<const void*>(&res_NotImpl),
  reinterpret_cast<const void*>(&res_NotImpl),
  reinterpret_cast<const void*>(&res_NotImpl),
  reinterpret_cast<const void*>(&res_NotImpl),
  reinterpret_cast<const void*>(&res_NotImpl),
};
  return k;
#else
  static void* const k[] = {
    ::urn::cpu::wrap_com64_slot(&mfr_qi<MfSourceResolver>),
    ::urn::cpu::wrap_com64_slot(&mfr_addref<MfSourceResolver>),
    ::urn::cpu::wrap_com64_slot(&mfr_release<MfSourceResolver>),
    ::urn::cpu::wrap_com64_slot(&res_CreateFromURL),
    ::urn::cpu::wrap_com64_slot(&res_CreateFromByteStream),
    ::urn::cpu::wrap_com64_slot(&res_NotImpl),
    ::urn::cpu::wrap_com64_slot(&res_NotImpl),
    ::urn::cpu::wrap_com64_slot(&res_NotImpl),
    ::urn::cpu::wrap_com64_slot(&res_NotImpl),
    ::urn::cpu::wrap_com64_slot(&res_NotImpl),
  };
  return k;
#endif
}

// --- Top-level Media Foundation DLL exports ---
URN_MS_ABI LONG mf_MFStartup(ULONG, DWORD) { return 0; }
URN_MS_ABI LONG mf_MFShutdown() { return 0; }
URN_MS_ABI LONG mf_MFCreateAttributes(MfAttributes** out, DWORD) { if (out) *out = create_mf_attributes(false); return 0; }
URN_MS_ABI LONG mf_MFCreateMediaType(MfAttributes** out) { if (out) *out = create_mf_attributes(true); return 0; }
URN_MS_ABI LONG mf_MFCreateMemoryBuffer(DWORD max_len, MfMediaBuffer** out) { if (out) *out = create_mf_buffer(max_len); return 0; }
URN_MS_ABI LONG mf_MFCreateSample(MfSample** out) { if (out) *out = create_mf_sample(); return 0; }
URN_MS_ABI LONG mf_MFCreateSourceResolver(MfSourceResolver** out) { if (out) *out = new MfSourceResolver{get_kVtblSourceResolver()}; return 0; }

URN_MS_ABI LONG mf_MFCreateSourceReaderFromURL(LPCWSTR url, MfAttributes*, MfSourceReader** out) {
  if (!url || !out) return kE_FAIL;
  std::string win = utf::wstr_to_utf8(url);
  if (win.starts_with("file:///")) win.erase(0, 8);
  std::string host = Runtime::instance().vfs.to_host_path(win).string();
  *out = open_ffmpeg_reader(&host, nullptr);
  return *out ? 0 : kE_FAIL;
}

URN_MS_ABI LONG mf_MFCreateSourceReaderFromByteStream(void* bs, MfAttributes*, MfSourceReader** out) {
  if (!bs || !out) return kE_FAIL;
  *out = open_ffmpeg_reader(nullptr, bs);
  return *out ? 0 : kE_FAIL;
}

URN_MS_ABI LONG mf_MFCreateSourceReaderFromMediaSource(MfMediaSource* ms, MfAttributes*, MfSourceReader** out) {
  if (!ms || !out) return kE_FAIL;
  *out = ms->guest_bs ? open_ffmpeg_reader(nullptr, ms->guest_bs) : open_ffmpeg_reader(&ms->url_host, nullptr);
  return *out ? 0 : kE_FAIL;
}

URN_MS_ABI LONG mf_MFGetStrideForBitmapInfoHeader(DWORD fmt, DWORD width, LONG* out) {
  if (!out) return kE_FAIL;
  if (fmt == 0x3231564Eu) *out = static_cast<LONG>(width); // NV12
  else if (fmt == 0x32595559u) *out = static_cast<LONG>(width * 2); // YUY2
  else *out = static_cast<LONG>(width * 4);
  return 0;
}

URN_MS_ABI LONG mf_MFAverageTimePerFrameToFrameRate(uint64_t avg_time, DWORD* num, DWORD* den) {
  if (num) *num = avg_time ? static_cast<DWORD>(10000000ULL / avg_time) : 30;
  if (den) *den = 1;
  return 0;
}

URN_MS_ABI LONG mf_MFTEnumEx(MfGuid, DWORD, const void*, const void*, void*** out_arr, DWORD* count) {
  if (out_arr) *out_arr = nullptr;
  if (count) *count = 0;
  return 0;
}

URN_MS_ABI LONG mf_MFCreateDXGIDeviceManager(DWORD*, void** ppv) {
  if (ppv) *ppv = nullptr;
  return kE_NOTIMPL; // Forces Unity VideoPlayer cleanly into software/NV12/RGB32 IMFSourceReader path!
}

URN_MS_ABI LONG mf_MFCreateAsyncResult(void*, void*, void*, void** ppv) {
  if (ppv) *ppv = nullptr;
  return kE_NOTIMPL;
}

URN_MS_ABI LONG mf_MFInvokeCallback(void*) { return 0; }

URN_MS_ABI LONG mf_MFCreateFile(DWORD, DWORD, DWORD, LPCWSTR url, void** ppBs) {
  if (ppBs) *ppBs = nullptr;
  URN_INFO("video", "MFCreateFile('%s')", url ? utf::wstr_to_utf8(url).c_str() : "");
  return kE_NOTIMPL;
}

URN_MS_ABI LONG mf_MFCreateVideoSampleAllocatorEx(const MfGuid*, void** ppv) {
  if (ppv) *ppv = nullptr;
  return kE_NOTIMPL;
}

URN_MS_ABI LONG mf_MFCreateSinkWriterFromURL(LPCWSTR, void*, void*, void** ppv) {
  if (ppv) *ppv = nullptr;
  return kE_NOTIMPL;
}

URN_MS_ABI LONG mf_MFGetService(void*, const MfGuid*, const MfGuid*, void** ppv) {
  if (ppv) *ppv = nullptr;
  return kE_NOTIMPL;
}

URN_MS_ABI LONG mf_MFCreateAlignedMemoryBuffer(DWORD max_len, DWORD /*align*/, MfMediaBuffer** ppBuf) {
  return mf_MFCreateMemoryBuffer(max_len, ppBuf);
}

URN_MS_ABI LONG mf_MFCreateWaveFormatExFromMFMediaType(void* pMFType, void** ppWF, DWORD* pcbSize, DWORD /*flags*/) {
  if (!pMFType || !ppWF) return static_cast<LONG>(0x80070057u);
  auto* mt = static_cast<MfAttributes*>(pMFType);
  auto get_u32 = [&](const MfGuid& k, uint32_t def) -> uint32_t {
    auto it = mt->map.find(k);
    return (it != mt->map.end() && it->second.type == 19) ? static_cast<uint32_t>(it->second.u64) : def;
  };
  uint16_t fmt_tag = 1; // WAVE_FORMAT_PCM
  if (auto it = mt->map.find(kMF_MT_SUBTYPE); it != mt->map.end() && it->second.type == 72) {
    if (it->second.guid == kMFAudioFormat_Float) fmt_tag = 3; // WAVE_FORMAT_IEEE_FLOAT
  }
  uint16_t ch = static_cast<uint16_t>(get_u32(kMF_MT_AUDIO_NUM_CHANNELS, 2));
  uint32_t sr = get_u32(kMF_MT_AUDIO_SAMPLES_PER_SEC, 48000);
  uint16_t bps = static_cast<uint16_t>(get_u32(kMF_MT_AUDIO_BITS_PER_SAMPLE, fmt_tag == 3 ? 32 : 16));
  uint16_t align = static_cast<uint16_t>(get_u32(kMF_MT_AUDIO_BLOCK_ALIGNMENT, ch * (bps / 8)));
  uint32_t avg = get_u32(kMF_MT_AUDIO_AVG_BYTES_PER_SEC, sr * align);

  struct WaveFormatExLocal {
    uint16_t wFormatTag, nChannels;
    uint32_t nSamplesPerSec, nAvgBytesPerSec;
    uint16_t nBlockAlign, wBitsPerSample, cbSize;
  };
  auto* wf = static_cast<WaveFormatExLocal*>(std::calloc(1, sizeof(WaveFormatExLocal)));
  wf->wFormatTag = fmt_tag;
  wf->nChannels = ch;
  wf->nSamplesPerSec = sr;
  wf->nAvgBytesPerSec = avg;
  wf->nBlockAlign = align;
  wf->wBitsPerSample = bps;
  wf->cbSize = 0;
  *ppWF = wf;
  if (pcbSize) *pcbSize = sizeof(WaveFormatExLocal);
  return 0;
}

URN_MS_ABI LONG mf_MFCreateMFVideoFormatFromMFMediaType(void* pMFType, void** ppMFVF, DWORD* pcbSize) {
  if (!pMFType || !ppMFVF) return static_cast<LONG>(0x80070057u);
  auto* mt = static_cast<MfAttributes*>(pMFType);
  uint32_t w = 1280, h = 720, fps_n = 30, fps_d = 1, fourcc = 0x3231564eu; // NV12
  if (auto it = mt->map.find(kMF_MT_FRAME_SIZE); it != mt->map.end() && it->second.type == 21) {
    w = static_cast<uint32_t>(it->second.u64 >> 32);
    h = static_cast<uint32_t>(it->second.u64 & 0xFFFFFFFFu);
  }
  if (auto it = mt->map.find(kMF_MT_FRAME_RATE); it != mt->map.end() && it->second.type == 21) {
    fps_n = static_cast<uint32_t>(it->second.u64 >> 32);
    fps_d = std::max<uint32_t>(1u, static_cast<uint32_t>(it->second.u64 & 0xFFFFFFFFu));
  }
  if (auto it = mt->map.find(kMF_MT_SUBTYPE); it != mt->map.end() && it->second.type == 72) {
    fourcc = it->second.guid.Data1;
  }
  // MFVIDEOFORMAT is 200 bytes; populate dwSize, videoInfo width/height/fps, surfaceInfo.Format
  constexpr DWORD kMfVideoFormatSize = 200;
  auto* buf = static_cast<uint8_t*>(std::calloc(1, kMfVideoFormatSize));
  std::memcpy(buf + 0,  &kMfVideoFormatSize, 4);
  std::memcpy(buf + 8,  &w, 4);     // videoInfo.dwWidth
  std::memcpy(buf + 12, &h, 4);     // videoInfo.dwHeight
  std::memcpy(buf + 24, &fps_n, 4); // videoInfo.FramesPerSecond.Numerator
  std::memcpy(buf + 28, &fps_d, 4); // videoInfo.FramesPerSecond.Denominator
  std::memcpy(buf + 144, &fourcc, 4); // surfaceInfo.Format
  *ppMFVF = buf;
  if (pcbSize) *pcbSize = kMfVideoFormatSize;
  return 0;
}

URN_MS_ABI LONG mf_MFPutWorkItem(DWORD /*queue*/, void* /*pCallback*/, void* /*pState*/) {
  return 0;
}

URN_MS_ABI LONG dxva2_CreateDirect3DDeviceManager9(DWORD*, void** ppv) {
  if (ppv) *ppv = nullptr;
  return kE_NOTIMPL; // Cleanly steers video playback to software FFmpeg IMFSourceReader!
}

URN_MS_ABI LONG dxva2_CreateVideoService(void*, const MfGuid*, void** ppv) {
  if (ppv) *ppv = nullptr;
  return kE_NOTIMPL;
}

URN_MS_ABI int32_t mf64_MFAllocateWorkQueue(uint32_t* out_q) {
  if (out_q) *out_q = 1;
  return 0;
}
URN_MS_ABI int32_t mf64_MFUnlockWorkQueue(uint32_t) { return 0; }
URN_MS_ABI int32_t mf64_MFFrameRateToAverageTimePerFrame(uint32_t num, uint32_t den, uint64_t* out) {
  if (!out) return static_cast<int32_t>(0x80070057u);
  *out = (num > 0) ? (10000000ULL * (den ? den : 1ULL) / num) : 333333ULL;
  return 0;
}
URN_MS_ABI int32_t mf64_MFCreateMFByteStreamOnStream(void*, void** out) {
  if (out) *out = nullptr;
  return static_cast<int32_t>(0xC00D36C4u);
}
URN_MS_ABI int32_t mf64_NotImpl1(void** out) { if (out) *out = nullptr; return kE_NOTIMPL; }
URN_MS_ABI int32_t mf64_NotImpl2(void*, void** out) { if (out) *out = nullptr; return kE_NOTIMPL; }
URN_MS_ABI int32_t mf64_NotImpl2u(uint32_t, void** out) { if (out) *out = nullptr; return kE_NOTIMPL; }
URN_MS_ABI int32_t wmv64_WMCreateReader(void*, uint32_t, void** out) {
  if (out) *out = nullptr;
  return static_cast<int32_t>(0x80004002u);
}

} // namespace

void register_mf_apis(win32::Runtime& rt) {
  auto reg_p = [&](const char* n, void* fn) { rt.register_api("mfplat.dll", n, fn); };
  auto reg_r = [&](const char* n, void* fn) { rt.register_api("mfreadwrite.dll", n, fn); };
  auto reg_m = [&](const char* n, void* fn) { rt.register_api("mf.dll", n, fn); };

  reg_p("MFStartup",                        reinterpret_cast<void*>(&mf_MFStartup));
  reg_p("MFShutdown",                       reinterpret_cast<void*>(&mf_MFShutdown));
  reg_p("MFCreateAttributes",               reinterpret_cast<void*>(&mf_MFCreateAttributes));
  reg_p("MFCreateMediaType",                reinterpret_cast<void*>(&mf_MFCreateMediaType));
  reg_p("MFCreateMemoryBuffer",             reinterpret_cast<void*>(&mf_MFCreateMemoryBuffer));
  reg_p("MFCreateSample",                   reinterpret_cast<void*>(&mf_MFCreateSample));
  reg_p("MFCreateSourceResolver",           reinterpret_cast<void*>(&mf_MFCreateSourceResolver));
  rt.register_api_both<&mf_MFGetStrideForBitmapInfoHeader>("mfplat.dll", "MFGetStrideForBitmapInfoHeader");
  reg_p("MFAverageTimePerFrameToFrameRate", reinterpret_cast<void*>(&mf_MFAverageTimePerFrameToFrameRate));
  reg_p("MFFrameRateToAverageTimePerFrame", reinterpret_cast<void*>(&mf64_MFFrameRateToAverageTimePerFrame));
  reg_p("MFAllocateWorkQueue",              reinterpret_cast<void*>(&mf64_MFAllocateWorkQueue));
  reg_p("MFUnlockWorkQueue",                reinterpret_cast<void*>(&mf64_MFUnlockWorkQueue));
  reg_p("MFCreateMFByteStreamOnStream",     reinterpret_cast<void*>(&mf64_MFCreateMFByteStreamOnStream));
  reg_p("MFTEnumEx",                        reinterpret_cast<void*>(&mf_MFTEnumEx));
  reg_p("MFCreateDXGIDeviceManager",        reinterpret_cast<void*>(&mf_MFCreateDXGIDeviceManager));
  reg_p("MFCreateAsyncResult",              reinterpret_cast<void*>(&mf_MFCreateAsyncResult));
  reg_p("MFInvokeCallback",                 reinterpret_cast<void*>(&mf_MFInvokeCallback));
  reg_p("MFCreateFile",                     reinterpret_cast<void*>(&mf_MFCreateFile));
  reg_p("MFCreateVideoSampleAllocatorEx",   reinterpret_cast<void*>(&mf_MFCreateVideoSampleAllocatorEx));
  reg_p("MFCreateAlignedMemoryBuffer",      reinterpret_cast<void*>(&mf_MFCreateAlignedMemoryBuffer));
  reg_p("MFCreateWaveFormatExFromMFMediaType", reinterpret_cast<void*>(&mf_MFCreateWaveFormatExFromMFMediaType));
  reg_p("MFCreateMFVideoFormatFromMFMediaType", reinterpret_cast<void*>(&mf_MFCreateMFVideoFormatFromMFMediaType));
  reg_p("MFPutWorkItem",                    reinterpret_cast<void*>(&mf_MFPutWorkItem));

  rt.register_api("dxva2.dll", "DXVA2CreateDirect3DDeviceManager9", &dxva2_CreateDirect3DDeviceManager9);
  rt.register_api("dxva2.dll", "DXVA2CreateVideoService",           &dxva2_CreateVideoService);

  reg_r("MFCreateSourceReaderFromURL",         reinterpret_cast<void*>(&mf_MFCreateSourceReaderFromURL));
  reg_r("MFCreateSourceReaderFromByteStream",  reinterpret_cast<void*>(&mf_MFCreateSourceReaderFromByteStream));
  reg_r("MFCreateSourceReaderFromMediaSource", reinterpret_cast<void*>(&mf_MFCreateSourceReaderFromMediaSource));
  reg_r("MFCreateSinkWriterFromURL",           reinterpret_cast<void*>(&mf_MFCreateSinkWriterFromURL));

  reg_m("MFCreateSourceResolver",        reinterpret_cast<void*>(&mf_MFCreateSourceResolver));
  reg_m("MFGetService",                  reinterpret_cast<void*>(&mf_MFGetService));
  reg_m("MFCreateMediaSession",          reinterpret_cast<void*>(&mf64_NotImpl2));
  reg_m("MFCreateTopology",              reinterpret_cast<void*>(&mf64_NotImpl1));
  reg_m("MFCreateTopologyNode",          reinterpret_cast<void*>(&mf64_NotImpl2u));
  reg_m("MFCreateAudioRendererActivate", reinterpret_cast<void*>(&mf64_NotImpl1));
  reg_m("MFCreateVideoRendererActivate", reinterpret_cast<void*>(&mf64_NotImpl2));

  rt.register_api("wmvcore.dll", "WMCreateReader", &wmv64_WMCreateReader);
}

} // namespace urn::video
