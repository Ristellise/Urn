#include "ashes/gpu/wow32_wic.hpp"
#include "omg64/bridge.hpp"
#include "omg64/com.hpp"
#include "omg64/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/win32_thunk.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <vector>

namespace urn::win32 {

bool wic_decode_bytes_bgra(const uint8_t* bytes, size_t len, uint32_t& out_w, uint32_t& out_h,
                           std::vector<uint8_t>& out_bgra) {
  if (!bytes || len == 0) return false;
  struct MemBuf { const uint8_t* ptr; size_t size; size_t pos; };
  MemBuf mb{bytes, len, 0};
  auto* av_buf = static_cast<uint8_t*>(av_malloc(32768));
  if (!av_buf) return false;
  AVIOContext* avio = avio_alloc_context(
      av_buf, 32768, 0, &mb,
      [](void* opq, uint8_t* dst, int sz) -> int {
        auto* m = static_cast<MemBuf*>(opq);
        if (m->pos >= m->size) return AVERROR_EOF;
        size_t n = std::min<size_t>(static_cast<size_t>(sz), m->size - m->pos);
        std::memcpy(dst, m->ptr + m->pos, n);
        m->pos += n;
        return static_cast<int>(n);
      },
      nullptr,
      [](void* opq, int64_t off, int whence) -> int64_t {
        auto* m = static_cast<MemBuf*>(opq);
        if (whence == AVSEEK_SIZE) return static_cast<int64_t>(m->size);
        int64_t np = (whence == SEEK_CUR) ? static_cast<int64_t>(m->pos) + off
                   : (whence == SEEK_END) ? static_cast<int64_t>(m->size) + off : off;
        if (np < 0 || static_cast<size_t>(np) > m->size) return -1;
        m->pos = static_cast<size_t>(np);
        return np;
      });
  AVFormatContext* fmt = avformat_alloc_context();
  fmt->pb = avio;
  if (avformat_open_input(&fmt, nullptr, nullptr, nullptr) < 0) {
    avformat_free_context(fmt);
    av_free(avio->buffer);
    avio_context_free(&avio);
    return false;
  }
  avformat_find_stream_info(fmt, nullptr);
  int vidx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  if (vidx < 0) {
    avformat_close_input(&fmt);
    avio_context_free(&avio);
    return false;
  }
  const AVCodec* codec = avcodec_find_decoder(fmt->streams[vidx]->codecpar->codec_id);
  AVCodecContext* cc = codec ? avcodec_alloc_context3(codec) : nullptr;
  if (!cc || avcodec_parameters_to_context(cc, fmt->streams[vidx]->codecpar) < 0 ||
      avcodec_open2(cc, codec, nullptr) < 0) {
    if (cc) avcodec_free_context(&cc);
    avformat_close_input(&fmt);
    avio_context_free(&avio);
    return false;
  }
  AVPacket* pkt = av_packet_alloc();
  AVFrame* frm = av_frame_alloc();
  bool decoded = false;
  while (av_read_frame(fmt, pkt) >= 0) {
    if (pkt->stream_index == vidx && avcodec_send_packet(cc, pkt) >= 0 &&
        avcodec_receive_frame(cc, frm) >= 0) {
      decoded = true;
      av_packet_unref(pkt);
      break;
    }
    av_packet_unref(pkt);
  }
  if (!decoded) {
    avcodec_send_packet(cc, nullptr);
    decoded = (avcodec_receive_frame(cc, frm) >= 0);
  }
  bool ok = false;
  if (decoded && frm->width > 0 && frm->height > 0) {
    out_w = static_cast<uint32_t>(frm->width);
    out_h = static_cast<uint32_t>(frm->height);
    int stride = static_cast<int>(out_w * 4);
    out_bgra.resize(static_cast<size_t>(stride) * out_h);
    SwsContext* sws = sws_getContext(frm->width, frm->height, static_cast<AVPixelFormat>(frm->format),
                                     frm->width, frm->height, AV_PIX_FMT_BGRA, SWS_BILINEAR,
                                     nullptr, nullptr, nullptr);
    uint8_t* dst_s[4] = {out_bgra.data(), nullptr, nullptr, nullptr};
    int dst_l[4] = {stride, 0, 0, 0};
    sws_scale(sws, frm->data, frm->linesize, 0, frm->height, dst_s, dst_l);
    sws_freeContext(sws);
    ok = true;
  }
  av_frame_free(&frm);
  av_packet_free(&pkt);
  avcodec_free_context(&cc);
  avformat_close_input(&fmt);
  avio_context_free(&avio);
  return ok;
}

namespace {

constexpr int32_t kSOk        = 0;
constexpr int32_t kEInvalidArg = static_cast<int32_t>(0x80070057u);
constexpr int32_t kEPointer    = static_cast<int32_t>(0x80004003u);
constexpr int32_t kEFail       = static_cast<int32_t>(0x80004005u);
constexpr int32_t kWicErrPaletteUnavailable = static_cast<int32_t>(0x88982F45u);

constexpr uint8_t kGuid32bppBGRA[16] = {
  0x24, 0xC3, 0xDD, 0x6F, 0x03, 0x4E, 0xFE, 0x4B,
  0xB1, 0x85, 0x3D, 0x77, 0x76, 0x8D, 0xC9, 0x0F
};
constexpr uint8_t kGuid32bppPBGRA[16] = {
  0x24, 0xC3, 0xDD, 0x6F, 0x03, 0x4E, 0xFE, 0x4B,
  0xB1, 0x85, 0x3D, 0x77, 0x76, 0x8D, 0xC9, 0x10
};

bool is_guid_pbgra(const uint8_t* g) {
  return g && std::memcmp(g, kGuid32bppPBGRA, 16) == 0;
}

void premultiply_bgra(std::vector<uint8_t>& px) {
  for (size_t i = 0; i + 3 < px.size(); i += 4) {
    uint32_t al = px[i + 3];
    if (al < 255) {
      px[i + 0] = static_cast<uint8_t>((px[i + 0] * al + 127) / 255);
      px[i + 1] = static_cast<uint8_t>((px[i + 1] * al + 127) / 255);
      px[i + 2] = static_cast<uint8_t>((px[i + 2] * al + 127) / 255);
    }
  }
}

bool read_host_file(const char16_t* wpath, std::vector<uint8_t>& out) {
  if (!wpath) return false;
  std::string utf8 = utf::utf16_to_utf8(wpath);
  std::string host = Runtime::instance().vfs.to_host_path(utf8, false);
  std::ifstream ifs(host, std::ios::binary | std::ios::ate);
  if (!ifs.is_open()) return false;
  auto sz = ifs.tellg();
  if (sz <= 0) return false;
  out.resize(static_cast<size_t>(sz));
  ifs.seekg(0);
  ifs.read(reinterpret_cast<char*>(out.data()), sz);
  return ifs.good();
}

const omg64::ComVtblDual& get_vtbl_wic_stream();
const omg64::ComVtblDual& get_vtbl_wic_frame();
const omg64::ComVtblDual& get_vtbl_wic_converter();
const omg64::ComVtblDual& get_vtbl_wic_rotator();
const omg64::ComVtblDual& get_vtbl_wic_bitmap();
const omg64::ComVtblDual& get_vtbl_wic_lock();
const omg64::ComVtblDual& get_vtbl_wic_decoder();
const omg64::ComVtblDual& get_vtbl_wic_factory();

struct WICBase {
  omg64::ComHeader vt{};
  std::atomic<uint32_t> refs{1};
};

struct WICFactory : WICBase {};

struct WICStream : WICBase {
  std::vector<uint8_t> data;
  size_t pos = 0;
};

struct WICBitmapSource : WICBase {
  uint32_t w = 0;
  uint32_t h = 0;
  std::vector<uint8_t> pixels;
  bool premul = false;
};

struct WICBitmapLock : WICBase {
  WICBitmapSource* bmp = nullptr;
  uint32_t w = 0;
  uint32_t h = 0;
  uint32_t stride = 0;
  uint32_t data_offset = 0;
  uint32_t data_size = 0;
  uint8_t* low32_mirror = nullptr;
  uint32_t write_flags = 0;
};

struct WICDecoder : WICBase {
  uint32_t w = 0;
  uint32_t h = 0;
  std::vector<uint8_t> pixels;
  bool decoded = false;
};

template <typename T>
T* alloc_wic(const omg64::ComVtblDual& vt) {
  auto* o = new (low32_calloc(1, sizeof(T))) T();
  vt.bind(&o->vt, Runtime::instance().is_32bit_process());
  return o;
}

bool is_own_wic_stream(const void* p) {
  if (!p) return false;
  const auto* h = static_cast<const omg64::ComHeader*>(p);
  const auto& v = get_vtbl_wic_stream();
  return Runtime::instance().is_32bit_process() ? (h->vt32 == v.vt32) : (h->vt64 == v.vt64);
}

bool is_own_wic_source(const void* p) {
  if (!p) return false;
  const auto* h = static_cast<const omg64::ComHeader*>(p);
  if (Runtime::instance().is_32bit_process()) {
    return h->vt32 == get_vtbl_wic_frame().vt32 ||
           h->vt32 == get_vtbl_wic_converter().vt32 ||
           h->vt32 == get_vtbl_wic_rotator().vt32 ||
           h->vt32 == get_vtbl_wic_bitmap().vt32;
  }
  return h->vt64 == get_vtbl_wic_frame().vt64 ||
         h->vt64 == get_vtbl_wic_converter().vt64 ||
         h->vt64 == get_vtbl_wic_rotator().vt64 ||
         h->vt64 == get_vtbl_wic_bitmap().vt64;
}

bool read_any_istream(void* istream, std::vector<uint8_t>& out) {
  if (!istream) return false;
  if (is_own_wic_stream(istream)) {
    out = static_cast<WICStream*>(istream)->data;
    return !out.empty();
  }
  return omg64::read_com_istream(istream, out);
}

URN_MS_ABI int32_t wic_QI_self(WICBase* self, const void*, void** ppv) {
  if (!ppv) return kEPointer;
  self->refs.fetch_add(1);
  *ppv = self;
  return kSOk;
}
URN_MS_ABI uint32_t wic_AddRef(WICBase* self) {
  return self->refs.fetch_add(1) + 1;
}

// --- IWICStream ---
URN_MS_ABI uint32_t wicstm_Release(WICStream* s) {
  uint32_t r = s->refs.fetch_sub(1) - 1;
  if (r == 0) { s->~WICStream(); low32_free(s); }
  return r;
}
URN_MS_ABI int32_t wicstm_Read(WICStream* s, void* dst, uint32_t cb, uint32_t* pcb) {
  if (!dst) return kEPointer;
  size_t avail = (s->pos < s->data.size()) ? (s->data.size() - s->pos) : 0;
  size_t n = std::min<size_t>(cb, avail);
  if (n > 0) std::memcpy(dst, s->data.data() + s->pos, n);
  s->pos += n;
  if (pcb) *pcb = static_cast<uint32_t>(n);
  return (n == cb) ? kSOk : 1;
}
URN_MS_ABI int32_t wicstm_Write(WICStream* s, const void* src, uint32_t cb, uint32_t* pcb) {
  if (!src) return kEPointer;
  size_t end = s->pos + cb;
  if (end > s->data.size()) s->data.resize(end);
  if (cb > 0) std::memcpy(s->data.data() + s->pos, src, cb);
  s->pos = end;
  if (pcb) *pcb = cb;
  return kSOk;
}
URN_MS_ABI int32_t wicstm_Seek(WICStream* s, int64_t off, uint32_t origin, uint64_t* new_pos) {
  int64_t base = (origin == 0) ? 0
               : (origin == 1) ? static_cast<int64_t>(s->pos)
                               : static_cast<int64_t>(s->data.size());
  int64_t np = base + off;
  if (np < 0) return kEInvalidArg;
  s->pos = static_cast<size_t>(np);
  if (new_pos) *new_pos = static_cast<uint64_t>(s->pos);
  return kSOk;
}
URN_MS_ABI int32_t wicstm_SetSize(WICStream* s, uint64_t sz) {
  s->data.resize(static_cast<size_t>(sz));
  return kSOk;
}
URN_MS_ABI int32_t wicstm_Stat(WICStream* s, uint8_t* st, uint32_t) {
  if (!st) return kEPointer;
  uint64_t sz = s->data.size();
  if (Runtime::instance().is_32bit_process()) {
    std::memset(st, 0, 72);
    *reinterpret_cast<uint32_t*>(st + 4) = 2; // STGTY_STREAM
    std::memcpy(st + 8, &sz, 8);
  } else {
    std::memset(st, 0, 80);
    *reinterpret_cast<uint32_t*>(st + 8) = 2; // STGTY_STREAM
    std::memcpy(st + 16, &sz, 8);
  }
  return kSOk;
}
URN_MS_ABI int32_t wicstm_InitializeFromIStream(WICStream* s, void* istream) {
  s->pos = 0;
  return read_any_istream(istream, s->data) ? kSOk : kEFail;
}
URN_MS_ABI int32_t wicstm_InitializeFromFilename(WICStream* s, const char16_t* path, uint32_t) {
  s->pos = 0;
  return read_host_file(path, s->data) ? kSOk : static_cast<int32_t>(0x80070002u);
}
URN_MS_ABI int32_t wicstm_InitializeFromMemory(WICStream* s, const uint8_t* buf, uint32_t sz) {
  if (!s || !buf) return kEPointer;
  s->data.assign(buf, buf + sz);
  s->pos = 0;
  return kSOk;
}
URN_MS_ABI int32_t wicstm_InitializeFromIStreamRegion(WICStream* s, void* istream, uint64_t off, uint64_t maxsz) {
  std::vector<uint8_t> full;
  if (!read_any_istream(istream, full)) return kEFail;
  if (off >= full.size()) { s->data.clear(); s->pos = 0; return kSOk; }
  size_t avail = full.size() - static_cast<size_t>(off);
  size_t take = static_cast<size_t>(std::min<uint64_t>(avail, maxsz));
  s->data.assign(full.begin() + static_cast<size_t>(off), full.begin() + static_cast<size_t>(off) + take);
  s->pos = 0;
  return kSOk;
}

const omg64::ComVtblDual& get_vtbl_wic_stream() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("windowscodecs.dll", "IWICStream", 18, {
    {0,  omg64::com_slot_dual<&wic_QI_self>()},
    {1,  omg64::com_slot_dual<&wic_AddRef>()},
    {2,  omg64::com_slot_dual<&wicstm_Release>()},
    {3,  omg64::com_slot_dual<&wicstm_Read>()},
    {4,  omg64::com_slot_dual<&wicstm_Write>()},
    {5,  omg64::com_slot_dual<&wicstm_Seek>()},
    {6,  omg64::com_slot_dual<&wicstm_SetSize>()},
    {12, omg64::com_slot_dual<&wicstm_Stat>()},
    {14, omg64::com_slot_dual<&wicstm_InitializeFromIStream>()},
    {15, omg64::com_slot_dual<&wicstm_InitializeFromFilename>()},
    {16, omg64::com_slot_dual<&wicstm_InitializeFromMemory>()},
    {17, omg64::com_slot_dual<&wicstm_InitializeFromIStreamRegion>()},
  });
  return s_v;
}

// --- IWICBitmapSource / FrameDecode / FormatConverter / FlipRotator / Bitmap / Lock ---
URN_MS_ABI uint32_t wicsrc_Release(WICBitmapSource* b) {
  uint32_t r = b->refs.fetch_sub(1) - 1;
  if (r == 0) { b->~WICBitmapSource(); low32_free(b); }
  return r;
}
URN_MS_ABI int32_t wicsrc_GetSize(WICBitmapSource* b, uint32_t* pw, uint32_t* ph) {
  if (!b) return kEInvalidArg;
  if (pw) *pw = b->w;
  if (ph) *ph = b->h;
  return kSOk;
}
URN_MS_ABI int32_t wicsrc_GetPixelFormat(WICBitmapSource* b, void* pfmt) {
  if (!pfmt) return kEPointer;
  std::memcpy(pfmt, b->premul ? kGuid32bppPBGRA : kGuid32bppBGRA, 16);
  return kSOk;
}
URN_MS_ABI int32_t wicsrc_GetResolution(WICBitmapSource*, double* dx, double* dy) {
  if (dx) *dx = 96.0;
  if (dy) *dy = 96.0;
  return kSOk;
}
URN_MS_ABI int32_t wicsrc_CopyPalette(WICBitmapSource*, void*) {
  return kWicErrPaletteUnavailable;
}
URN_MS_ABI int32_t wicsrc_CopyPixels(WICBitmapSource* b, const int32_t* rc,
                                     uint32_t dst_stride, uint32_t dst_bufsz, uint8_t* dst) {
  if (!b || !dst) return kEPointer;
  int32_t rx = 0, ry = 0, rw = static_cast<int32_t>(b->w), rh = static_cast<int32_t>(b->h);
  if (rc) { rx = rc[0]; ry = rc[1]; rw = rc[2]; rh = rc[3]; }
  if (rx < 0 || ry < 0 || rw <= 0 || rh <= 0 ||
      static_cast<uint32_t>(rx + rw) > b->w || static_cast<uint32_t>(ry + rh) > b->h) {
    return kEInvalidArg;
  }
  uint32_t row_bytes = static_cast<uint32_t>(rw) * 4u;
  if (dst_stride < row_bytes || dst_bufsz < dst_stride * static_cast<uint32_t>(rh)) {
    return kEInvalidArg;
  }
  uint32_t src_stride = b->w * 4u;
  for (int32_t y = 0; y < rh; ++y) {
    const uint8_t* srow = b->pixels.data() + static_cast<size_t>(ry + y) * src_stride + static_cast<size_t>(rx) * 4u;
    std::memcpy(dst + static_cast<size_t>(y) * dst_stride, srow, row_bytes);
  }
  return kSOk;
}

URN_MS_ABI int32_t wicconv_Initialize(WICBitmapSource* c, void* src, const uint8_t* dst_fmt,
                                      uint32_t, void*, double, uint32_t) {
  if (!c || !src) return kEInvalidArg;
  bool want_premul = is_guid_pbgra(dst_fmt);
  if (!want_premul && is_own_wic_source(src)) {
    auto* sb = static_cast<WICBitmapSource*>(src);
    c->w = sb->w;
    c->h = sb->h;
    c->pixels = sb->pixels;
    c->premul = sb->premul;
    return kSOk;
  }
  if (!wic_extract_source_pbgra(src, c->w, c->h, c->pixels)) return kEFail;
  c->premul = true;
  return kSOk;
}
URN_MS_ABI int32_t wicconv_CanConvert(WICBitmapSource*, const void*, const void*, int32_t* pfCan) {
  if (pfCan) *pfCan = 1;
  return kSOk;
}

URN_MS_ABI int32_t wicrot_Initialize(WICBitmapSource* rot, void* src, uint32_t /*opts*/) {
  if (!rot || !src) return kEInvalidArg;
  if (is_own_wic_source(src)) {
    auto* sb = static_cast<WICBitmapSource*>(src);
    rot->w = sb->w;
    rot->h = sb->h;
    rot->pixels = sb->pixels;
    rot->premul = sb->premul;
    return kSOk;
  }
  if (!wic_extract_source_pbgra(src, rot->w, rot->h, rot->pixels)) return kEFail;
  rot->premul = true;
  return kSOk;
}

URN_MS_ABI uint32_t wiclock_Release(WICBitmapLock* lk) {
  uint32_t r = lk->refs.fetch_sub(1) - 1;
  if (r == 0) {
    if (lk->low32_mirror) {
      if ((lk->write_flags & 2u /*WICBitmapLockWrite*/) && lk->bmp) {
        std::memcpy(lk->bmp->pixels.data() + lk->data_offset, lk->low32_mirror, lk->data_size);
      }
      low32_free(lk->low32_mirror);
    }
    if (lk->bmp) wicsrc_Release(lk->bmp);
    lk->~WICBitmapLock();
    low32_free(lk);
  }
  return r;
}
URN_MS_ABI int32_t wiclock_GetSize(WICBitmapLock* lk, uint32_t* pw, uint32_t* ph) {
  if (pw) *pw = lk->w;
  if (ph) *ph = lk->h;
  return kSOk;
}
URN_MS_ABI int32_t wiclock_GetStride(WICBitmapLock* lk, uint32_t* ps) {
  if (ps) *ps = lk->stride;
  return kSOk;
}
URN_MS_ABI int32_t wiclock_GetDataPointer(WICBitmapLock* lk, uint32_t* pcb, uint8_t** ppb) {
  if (pcb) *pcb = lk->data_size;
  if (ppb) {
    if (Runtime::instance().is_32bit_process()) {
      if (!lk->low32_mirror && lk->data_size > 0) {
        lk->low32_mirror = static_cast<uint8_t*>(low32_malloc(lk->data_size));
        if (lk->low32_mirror && lk->bmp) {
          std::memcpy(lk->low32_mirror, lk->bmp->pixels.data() + lk->data_offset, lk->data_size);
        }
      }
      *ppb = lk->low32_mirror;
    } else {
      *ppb = lk->bmp->pixels.data() + lk->data_offset;
    }
  }
  return kSOk;
}
URN_MS_ABI int32_t wiclock_GetPixelFormat(WICBitmapLock* lk, void* pfmt) {
  if (!pfmt) return kEPointer;
  std::memcpy(pfmt, lk->bmp->premul ? kGuid32bppPBGRA : kGuid32bppBGRA, 16);
  return kSOk;
}

const omg64::ComVtblDual& get_vtbl_wic_lock() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("windowscodecs.dll", "IWICBitmapLock", 7, {
    {0, omg64::com_slot_dual<&wic_QI_self>()},
    {1, omg64::com_slot_dual<&wic_AddRef>()},
    {2, omg64::com_slot_dual<&wiclock_Release>()},
    {3, omg64::com_slot_dual<&wiclock_GetSize>()},
    {4, omg64::com_slot_dual<&wiclock_GetStride>()},
    {5, omg64::com_slot_dual<&wiclock_GetDataPointer>()},
    {6, omg64::com_slot_dual<&wiclock_GetPixelFormat>()},
  });
  return s_v;
}

URN_MS_ABI int32_t wicbmp_Lock(WICBitmapSource* b, const int32_t* rc, uint32_t flags, void** ppLock) {
  if (!ppLock) return kEPointer;
  int32_t rx = 0, ry = 0, rw = static_cast<int32_t>(b->w), rh = static_cast<int32_t>(b->h);
  if (rc) { rx = rc[0]; ry = rc[1]; rw = rc[2]; rh = rc[3]; }
  if (rx < 0 || ry < 0 || rw <= 0 || rh <= 0 ||
      static_cast<uint32_t>(rx + rw) > b->w || static_cast<uint32_t>(ry + rh) > b->h) {
    return kEInvalidArg;
  }
  b->refs.fetch_add(1);
  auto* lk = alloc_wic<WICBitmapLock>(get_vtbl_wic_lock());
  lk->bmp = b;
  lk->w = static_cast<uint32_t>(rw);
  lk->h = static_cast<uint32_t>(rh);
  lk->stride = b->w * 4u;
  lk->data_offset = static_cast<uint32_t>(ry) * lk->stride + static_cast<uint32_t>(rx) * 4u;
  lk->data_size = lk->stride * static_cast<uint32_t>(rh);
  lk->write_flags = flags;
  *ppLock = lk;
  return kSOk;
}

const omg64::ComVtblDual& get_vtbl_wic_frame() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("windowscodecs.dll", "IWICBitmapFrameDecode", 11, {
    {0, omg64::com_slot_dual<&wic_QI_self>()},
    {1, omg64::com_slot_dual<&wic_AddRef>()},
    {2, omg64::com_slot_dual<&wicsrc_Release>()},
    {3, omg64::com_slot_dual<&wicsrc_GetSize>()},
    {4, omg64::com_slot_dual<&wicsrc_GetPixelFormat>()},
    {5, omg64::com_slot_dual<&wicsrc_GetResolution>()},
    {6, omg64::com_slot_dual<&wicsrc_CopyPalette>()},
    {7, omg64::com_slot_dual<&wicsrc_CopyPixels>()},
  });
  return s_v;
}

const omg64::ComVtblDual& get_vtbl_wic_converter() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("windowscodecs.dll", "IWICFormatConverter", 10, {
    {0, omg64::com_slot_dual<&wic_QI_self>()},
    {1, omg64::com_slot_dual<&wic_AddRef>()},
    {2, omg64::com_slot_dual<&wicsrc_Release>()},
    {3, omg64::com_slot_dual<&wicsrc_GetSize>()},
    {4, omg64::com_slot_dual<&wicsrc_GetPixelFormat>()},
    {5, omg64::com_slot_dual<&wicsrc_GetResolution>()},
    {6, omg64::com_slot_dual<&wicsrc_CopyPalette>()},
    {7, omg64::com_slot_dual<&wicsrc_CopyPixels>()},
    {8, omg64::com_slot_dual<&wicconv_Initialize>()},
    {9, omg64::com_slot_dual<&wicconv_CanConvert>()},
  });
  return s_v;
}

const omg64::ComVtblDual& get_vtbl_wic_rotator() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("windowscodecs.dll", "IWICBitmapFlipRotator", 9, {
    {0, omg64::com_slot_dual<&wic_QI_self>()},
    {1, omg64::com_slot_dual<&wic_AddRef>()},
    {2, omg64::com_slot_dual<&wicsrc_Release>()},
    {3, omg64::com_slot_dual<&wicsrc_GetSize>()},
    {4, omg64::com_slot_dual<&wicsrc_GetPixelFormat>()},
    {5, omg64::com_slot_dual<&wicsrc_GetResolution>()},
    {6, omg64::com_slot_dual<&wicsrc_CopyPalette>()},
    {7, omg64::com_slot_dual<&wicsrc_CopyPixels>()},
    {8, omg64::com_slot_dual<&wicrot_Initialize>()},
  });
  return s_v;
}

const omg64::ComVtblDual& get_vtbl_wic_bitmap() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("windowscodecs.dll", "IWICBitmap", 11, {
    {0, omg64::com_slot_dual<&wic_QI_self>()},
    {1, omg64::com_slot_dual<&wic_AddRef>()},
    {2, omg64::com_slot_dual<&wicsrc_Release>()},
    {3, omg64::com_slot_dual<&wicsrc_GetSize>()},
    {4, omg64::com_slot_dual<&wicsrc_GetPixelFormat>()},
    {5, omg64::com_slot_dual<&wicsrc_GetResolution>()},
    {6, omg64::com_slot_dual<&wicsrc_CopyPalette>()},
    {7, omg64::com_slot_dual<&wicsrc_CopyPixels>()},
    {8, omg64::com_slot_dual<&wicbmp_Lock>()},
  });
  return s_v;
}

// --- IWICBitmapDecoder ---
URN_MS_ABI uint32_t wicdec_Release(WICDecoder* d) {
  uint32_t r = d->refs.fetch_sub(1) - 1;
  if (r == 0) { d->~WICDecoder(); low32_free(d); }
  return r;
}
URN_MS_ABI int32_t wicdec_Initialize(WICDecoder* d, void* istream, uint32_t) {
  std::vector<uint8_t> raw;
  if (!read_any_istream(istream, raw)) return kEFail;
  if (!wic_decode_bytes_bgra(raw.data(), raw.size(), d->w, d->h, d->pixels)) return kEFail;
  d->decoded = true;
  return kSOk;
}
URN_MS_ABI int32_t wicdec_GetFrameCount(WICDecoder* d, uint32_t* pcount) {
  if (pcount) *pcount = d->decoded ? 1u : 0u;
  return kSOk;
}
URN_MS_ABI int32_t wicdec_GetFrame(WICDecoder* d, uint32_t idx, void** ppFrame) {
  if (!d || !ppFrame) return kEPointer;
  if (!d->decoded || idx != 0) {
    *ppFrame = nullptr;
    return kEInvalidArg;
  }
  auto* f = alloc_wic<WICBitmapSource>(get_vtbl_wic_frame());
  f->w = d->w;
  f->h = d->h;
  f->pixels = d->pixels;
  f->premul = false;
  *ppFrame = f;
  return kSOk;
}

const omg64::ComVtblDual& get_vtbl_wic_decoder() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("windowscodecs.dll", "IWICBitmapDecoder", 14, {
    {0,  omg64::com_slot_dual<&wic_QI_self>()},
    {1,  omg64::com_slot_dual<&wic_AddRef>()},
    {2,  omg64::com_slot_dual<&wicdec_Release>()},
    {4,  omg64::com_slot_dual<&wicdec_Initialize>()},
    {12, omg64::com_slot_dual<&wicdec_GetFrameCount>()},
    {13, omg64::com_slot_dual<&wicdec_GetFrame>()},
  });
  return s_v;
}

// --- IWICImagingFactory ---
URN_MS_ABI uint32_t wicfac_Release(WICFactory* f) {
  uint32_t r = f->refs.fetch_sub(1) - 1;
  if (r == 0) { f->~WICFactory(); low32_free(f); }
  return r;
}
URN_MS_ABI int32_t wicfac_CreateDecoderFromFilename(WICFactory*, const char16_t* path, const void*,
                                                    uint32_t, uint32_t, void** ppDec) {
  if (!ppDec) return kEPointer;
  std::vector<uint8_t> raw;
  if (!read_host_file(path, raw)) return static_cast<int32_t>(0x80070002u);
  auto* d = alloc_wic<WICDecoder>(get_vtbl_wic_decoder());
  if (!wic_decode_bytes_bgra(raw.data(), raw.size(), d->w, d->h, d->pixels)) {
    d->~WICDecoder();
    low32_free(d);
    return kEFail;
  }
  d->decoded = true;
  *ppDec = d;
  return kSOk;
}
URN_MS_ABI int32_t wicfac_CreateDecoderFromStream(WICFactory*, void* istream, const void*,
                                                  uint32_t, void** ppDec) {
  if (!ppDec) return kEPointer;
  std::vector<uint8_t> raw;
  if (!read_any_istream(istream, raw)) return kEFail;
  auto* d = alloc_wic<WICDecoder>(get_vtbl_wic_decoder());
  if (!wic_decode_bytes_bgra(raw.data(), raw.size(), d->w, d->h, d->pixels)) {
    d->~WICDecoder();
    low32_free(d);
    return kEFail;
  }
  d->decoded = true;
  *ppDec = d;
  return kSOk;
}
URN_MS_ABI int32_t wicfac_CreateFormatConverter(WICFactory*, void** ppConv) {
  if (!ppConv) return kEPointer;
  *ppConv = alloc_wic<WICBitmapSource>(get_vtbl_wic_converter());
  return kSOk;
}
URN_MS_ABI int32_t wicfac_CreateBitmapFlipRotator(WICFactory*, void** ppRot) {
  if (!ppRot) return kEPointer;
  *ppRot = alloc_wic<WICBitmapSource>(get_vtbl_wic_rotator());
  return kSOk;
}
URN_MS_ABI int32_t wicfac_CreateStream(WICFactory*, void** ppStream) {
  if (!ppStream) return kEPointer;
  *ppStream = alloc_wic<WICStream>(get_vtbl_wic_stream());
  return kSOk;
}
URN_MS_ABI int32_t wicfac_CreateBitmap(WICFactory*, uint32_t w, uint32_t h, const uint8_t* fmt,
                                       uint32_t, void** ppBmp) {
  if (!ppBmp) return kEPointer;
  auto* b = alloc_wic<WICBitmapSource>(get_vtbl_wic_bitmap());
  b->w = w;
  b->h = h;
  b->pixels.assign(static_cast<size_t>(w) * h * 4u, 0);
  b->premul = is_guid_pbgra(fmt);
  *ppBmp = b;
  return kSOk;
}
URN_MS_ABI int32_t wicfac_CreateBitmapFromSource(WICFactory*, void* src, uint32_t, void** ppBmp) {
  if (!ppBmp) return kEPointer;
  auto* b = alloc_wic<WICBitmapSource>(get_vtbl_wic_bitmap());
  if (!wic_extract_source_pbgra(src, b->w, b->h, b->pixels)) {
    b->~WICBitmapSource();
    low32_free(b);
    return kEFail;
  }
  b->premul = true;
  *ppBmp = b;
  return kSOk;
}
URN_MS_ABI int32_t wicfac_CreateBitmapFromMemory(WICFactory*, uint32_t w, uint32_t h, const uint8_t* fmt,
                                                 uint32_t stride, uint32_t, const uint8_t* src, void** ppBmp) {
  if (!ppBmp || !src) return kEPointer;
  auto* b = alloc_wic<WICBitmapSource>(get_vtbl_wic_bitmap());
  b->w = w;
  b->h = h;
  b->pixels.resize(static_cast<size_t>(w) * h * 4u);
  for (uint32_t y = 0; y < h; ++y) {
    std::memcpy(b->pixels.data() + static_cast<size_t>(y) * w * 4u,
                src + static_cast<size_t>(y) * stride, w * 4u);
  }
  b->premul = is_guid_pbgra(fmt);
  *ppBmp = b;
  return kSOk;
}

const omg64::ComVtblDual& get_vtbl_wic_factory() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("windowscodecs.dll", "IWICImagingFactory", 28, {
    {0,  omg64::com_slot_dual<&wic_QI_self>()},
    {1,  omg64::com_slot_dual<&wic_AddRef>()},
    {2,  omg64::com_slot_dual<&wicfac_Release>()},
    {3,  omg64::com_slot_dual<&wicfac_CreateDecoderFromFilename>()},
    {4,  omg64::com_slot_dual<&wicfac_CreateDecoderFromStream>()},
    {10, omg64::com_slot_dual<&wicfac_CreateFormatConverter>()},
    {13, omg64::com_slot_dual<&wicfac_CreateBitmapFlipRotator>()},
    {14, omg64::com_slot_dual<&wicfac_CreateStream>()},
    {17, omg64::com_slot_dual<&wicfac_CreateBitmap>()},
    {18, omg64::com_slot_dual<&wicfac_CreateBitmapFromSource>()},
    {20, omg64::com_slot_dual<&wicfac_CreateBitmapFromMemory>()},
  });
  return s_v;
}

URN_MS_ABI int32_t wic_CreateImagingFactory_Proxy(uint32_t, void** ppFactory) {
  return create_wic_factory(ppFactory);
}

} // namespace

int32_t create_wic_factory(void** ppv_out) {
  if (!ppv_out) return kEPointer;
  auto* f = alloc_wic<WICFactory>(get_vtbl_wic_factory());
  *ppv_out = f;
  URN_INFO("wic", "CoCreateInstance(CLSID_WICImagingFactory) -> %p", static_cast<void*>(f));
  return kSOk;
}

uint32_t create_wic_factory32(uint32_t ppv_out) {
  if (!ppv_out) return static_cast<uint32_t>(kEPointer);
  void* f = nullptr;
  int32_t hr = create_wic_factory(&f);
  *static_cast<uint32_t*>(p32(ppv_out)) = to32(f);
  return static_cast<uint32_t>(hr);
}

bool wic_extract_source_pbgra(void* wic_source, uint32_t& out_w, uint32_t& out_h,
                              std::vector<uint8_t>& out_pbgra) {
  if (!wic_source) return false;
  if (is_own_wic_source(wic_source)) {
    auto* sb = static_cast<WICBitmapSource*>(wic_source);
    out_w = sb->w;
    out_h = sb->h;
    out_pbgra = sb->pixels;
    if (!sb->premul) premultiply_bgra(out_pbgra);
    return out_w > 0 && out_h > 0;
  }
  if (Runtime::instance().is_32bit_process()) {
    uint32_t src32 = to32(wic_source);
    uint32_t vtbl = *static_cast<const uint32_t*>(p32(src32));
    if (!vtbl) return false;
    uint32_t fn_size = *static_cast<const uint32_t*>(p32(vtbl + 3u * 4u));
    uint32_t fn_copy = *static_cast<const uint32_t*>(p32(vtbl + 7u * 4u));
    if (!fn_size || !fn_copy) return false;
    auto* wh = static_cast<uint32_t*>(low32_calloc(2, 4));
    uint32_t sa[3] = {src32, to32(&wh[0]), to32(&wh[1])};
    uint32_t hr = cpu::call_guest32(fn_size, sa, 3);
    out_w = wh[0];
    out_h = wh[1];
    low32_free(wh);
    if (hr != 0 || out_w == 0 || out_h == 0) return false;
    uint32_t stride = out_w * 4u;
    uint32_t sz = stride * out_h;
    auto* buf = static_cast<uint8_t*>(low32_calloc(1, sz));
    uint32_t ca[5] = {src32, 0, stride, sz, to32(buf)};
    hr = cpu::call_guest32(fn_copy, ca, 5);
    if (hr == 0) out_pbgra.assign(buf, buf + sz);
    low32_free(buf);
    return hr == 0;
  }

  const auto* vt64 = *static_cast<void* const* const*>(wic_source);
  if (!vt64 || !vt64[3] || !vt64[7]) return false;
  auto& be = cpu::backend();
  uint32_t w = 0, h = 0;
  int32_t hr = static_cast<int32_t>(be.call_guest64(
      reinterpret_cast<uint64_t>(vt64[3]),
      reinterpret_cast<uint64_t>(wic_source),
      reinterpret_cast<uint64_t>(&w),
      reinterpret_cast<uint64_t>(&h)));
  if (hr != 0 || w == 0 || h == 0) return false;
  out_w = w;
  out_h = h;
  uint32_t stride = w * 4u;
  uint32_t sz = stride * h;
  out_pbgra.resize(sz);
  hr = static_cast<int32_t>(be.call_guest64(
      reinterpret_cast<uint64_t>(vt64[7]),
      reinterpret_cast<uint64_t>(wic_source),
      0,
      stride,
      sz,
      reinterpret_cast<uint64_t>(out_pbgra.data())));
  return hr == 0;
}

void register_wic64_apis(Runtime& rt) {
  const char* wic = "windowscodecs.dll";
  rt.register_api_both<&wic_CreateImagingFactory_Proxy>(wic, "WICCreateImagingFactory_Proxy");
  rt.register_api_both<&wicfac_CreateStream>(wic,            "IWICImagingFactory_CreateStream_Proxy");
  rt.register_api_both<&wicstm_InitializeFromMemory>(wic,    "IWICStream_InitializeFromMemory_Proxy");
  rt.register_api_both<&wicfac_CreateDecoderFromStream>(wic, "IWICImagingFactory_CreateDecoderFromStream_Proxy");
  rt.register_api_both<&wicdec_GetFrame>(wic,                "IWICBitmapDecoder_GetFrame_Proxy");
  rt.register_api_both<&wicfac_CreateFormatConverter>(wic,   "IWICImagingFactory_CreateFormatConverter_Proxy");
  rt.register_api_both<&wicconv_Initialize>(wic,             "IWICFormatConverter_Initialize_Proxy");
  rt.register_api_both<&wicfac_CreateBitmapFlipRotator>(wic, "IWICImagingFactory_CreateBitmapFlipRotator_Proxy");
  rt.register_api_both<&wicrot_Initialize>(wic,              "IWICBitmapFlipRotator_Initialize_Proxy");
  rt.register_api_both<&wicsrc_GetSize>(wic,                 "IWICBitmapSource_GetSize_Proxy");
  rt.register_api_both<&wicsrc_CopyPixels>(wic,              "IWICBitmapSource_CopyPixels_Proxy");
}

} // namespace urn::win32
