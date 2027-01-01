#include "wow32_wic.hpp"
#include "wow32_d2d1_internal.hpp"
#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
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
namespace {

using d2d32::build_com_vtbl32;
using d2d32::com_AddRef;
using d2d32::com_QI_self;
using d2d32::com_ReleaseNoFree;

constexpr uint32_t kSOk = 0x00000000u;
constexpr uint32_t kEInvalidArg = 0x80070057u;
constexpr uint32_t kEPointer = 0x80004003u;
constexpr uint32_t kEFail = 0x80004005u;
constexpr uint32_t kWicErrPaletteUnavailable = 0x88982F45u;

// GUID_WICPixelFormat32bppBGRA  = {6FDDC324-4E03-4BFE-B185-3D77768DC90F}
// GUID_WICPixelFormat32bppPBGRA = {6FDDC324-4E03-4BFE-B185-3D77768DC910}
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

bool decode_bytes_bgra(const uint8_t* bytes, size_t len, uint32_t& out_w, uint32_t& out_h,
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

uint32_t get_vtbl_wic_stream32();
uint32_t get_vtbl_wic_frame32();
uint32_t get_vtbl_wic_converter32();
uint32_t get_vtbl_wic_bitmap32();
uint32_t get_vtbl_wic_lock32();
uint32_t get_vtbl_wic_decoder32();
uint32_t get_vtbl_wic_factory32();

struct WICStream32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  std::vector<uint8_t> data;
  size_t pos = 0;
};

struct WICBitmapSource32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  uint32_t w = 0;
  uint32_t h = 0;
  std::vector<uint8_t> pixels;
  bool premul = false;
};

struct WICBitmapLock32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  WICBitmapSource32* bmp = nullptr;
  uint32_t w = 0;
  uint32_t h = 0;
  uint32_t stride = 0;
  uint32_t data_offset = 0;
  uint32_t data_size = 0;
};

struct WICDecoder32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  uint32_t w = 0;
  uint32_t h = 0;
  std::vector<uint8_t> pixels;
  bool decoded = false;
};

struct WICFactory32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
};

bool read_guest_istream(uint32_t istream32, std::vector<uint8_t>& out) {
  if (!istream32) return false;
  auto* hdr = static_cast<const uint32_t*>(p32(istream32));
  if (*hdr == get_vtbl_wic_stream32()) {
    auto* ws = static_cast<WICStream32*>(p32(istream32));
    out = ws->data;
    return !out.empty();
  }
  uint32_t vtbl = *hdr;
  if (!vtbl) return false;
  uint32_t seek_fn = *static_cast<const uint32_t*>(p32(vtbl + 5u * 4u));
  uint32_t read_fn = *static_cast<const uint32_t*>(p32(vtbl + 3u * 4u));
  if (seek_fn) {
    uint32_t sa[5] = {istream32, 0, 0, 0 /*STREAM_SEEK_SET*/, 0};
    cpu::call_guest32(seek_fn, sa, 5);
  }
  if (!read_fn) return false;
  constexpr uint32_t kChunk = 65536;
  auto* buf = static_cast<uint8_t*>(low32_malloc(kChunk));
  auto* pcb = static_cast<uint32_t*>(low32_calloc(1, 4));
  out.clear();
  for (;;) {
    *pcb = 0;
    uint32_t ra[4] = {istream32, to32(buf), kChunk, to32(pcb)};
    uint32_t hr = cpu::call_guest32(read_fn, ra, 4);
    uint32_t got = *pcb;
    if (got > 0 && got <= kChunk) {
      out.insert(out.end(), buf, buf + got);
    }
    if (hr != 0 || got < kChunk) break;
  }
  low32_free(buf);
  low32_free(pcb);
  return !out.empty();
}

uint32_t wicstm_Read(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<WICStream32*>(p32(a[0]));
  if (!a[1]) return kEPointer;
  size_t avail = (s->pos < s->data.size()) ? (s->data.size() - s->pos) : 0;
  size_t n = std::min<size_t>(a[2], avail);
  if (n > 0) std::memcpy(p32(a[1]), s->data.data() + s->pos, n);
  s->pos += n;
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = static_cast<uint32_t>(n);
  return (n == a[2]) ? kSOk : 1u;
}
uint32_t wicstm_Write(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<WICStream32*>(p32(a[0]));
  if (!a[1]) return kEPointer;
  size_t end = s->pos + a[2];
  if (end > s->data.size()) s->data.resize(end);
  if (a[2] > 0) std::memcpy(s->data.data() + s->pos, p32(a[1]), a[2]);
  s->pos = end;
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = a[2];
  return kSOk;
}
uint32_t wicstm_Seek(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<WICStream32*>(p32(a[0]));
  int64_t off = static_cast<int64_t>(static_cast<uint64_t>(a[1]) | (static_cast<uint64_t>(a[2]) << 32));
  int64_t base = (a[3] == 0) ? 0 : (a[3] == 1) ? static_cast<int64_t>(s->pos) : static_cast<int64_t>(s->data.size());
  int64_t np = base + off;
  if (np < 0) return kEInvalidArg;
  s->pos = static_cast<size_t>(np);
  if (a[4]) {
    uint64_t u = static_cast<uint64_t>(s->pos);
    std::memcpy(p32(a[4]), &u, 8);
  }
  return kSOk;
}
uint32_t wicstm_SetSize(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<WICStream32*>(p32(a[0]));
  uint64_t sz = static_cast<uint64_t>(a[1]) | (static_cast<uint64_t>(a[2]) << 32);
  s->data.resize(static_cast<size_t>(sz));
  return kSOk;
}
uint32_t wicstm_Stat(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<WICStream32*>(p32(a[0]));
  if (!a[1]) return kEPointer;
  std::memset(p32(a[1]), 0, 72);
  *static_cast<uint32_t*>(p32(a[1] + 4)) = 2;
  uint64_t sz = s->data.size();
  std::memcpy(p32(a[1] + 8), &sz, 8);
  return kSOk;
}
uint32_t wicstm_InitializeFromIStream(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<WICStream32*>(p32(a[0]));
  s->pos = 0;
  return read_guest_istream(a[1], s->data) ? kSOk : kEFail;
}
uint32_t wicstm_InitializeFromFilename(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<WICStream32*>(p32(a[0]));
  s->pos = 0;
  return read_host_file(static_cast<const char16_t*>(p32(a[1])), s->data) ? kSOk : 0x80070002u;
}
uint32_t wicstm_InitializeFromMemory(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<WICStream32*>(p32(a[0]));
  if (!a[1]) return kEPointer;
  s->data.assign(static_cast<const uint8_t*>(p32(a[1])),
                 static_cast<const uint8_t*>(p32(a[1])) + a[2]);
  s->pos = 0;
  return kSOk;
}
uint32_t wicstm_InitializeFromIStreamRegion(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<WICStream32*>(p32(a[0]));
  std::vector<uint8_t> full;
  if (!read_guest_istream(a[1], full)) return kEFail;
  uint64_t off = static_cast<uint64_t>(a[2]) | (static_cast<uint64_t>(a[3]) << 32);
  uint64_t maxsz = static_cast<uint64_t>(a[4]) | (static_cast<uint64_t>(a[5]) << 32);
  if (off >= full.size()) { s->data.clear(); s->pos = 0; return kSOk; }
  size_t avail = full.size() - static_cast<size_t>(off);
  size_t take = static_cast<size_t>(std::min<uint64_t>(avail, maxsz));
  s->data.assign(full.begin() + static_cast<size_t>(off), full.begin() + static_cast<size_t>(off) + take);
  s->pos = 0;
  return kSOk;
}
uint32_t wicstm_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<WICStream32*>(p32(a[0]));
  uint32_t r = s->refs.fetch_sub(1) - 1;
  if (r == 0) { s->~WICStream32(); low32_free(s); }
  return r;
}

uint32_t get_vtbl_wic_stream32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("windowscodecs.dll", "IWICStream", 18, {
      {0,  {3, com_QI_self}},
      {1,  {1, com_AddRef}},
      {2,  {1, wicstm_Release}},
      {3,  {4, wicstm_Read}},
      {4,  {4, wicstm_Write}},
      {5,  {5, wicstm_Seek}},
      {6,  {3, wicstm_SetSize}},
      {12, {3, wicstm_Stat}},
      {14, {2, wicstm_InitializeFromIStream}},
      {15, {3, wicstm_InitializeFromFilename}},
      {16, {3, wicstm_InitializeFromMemory}},
      {17, {6, wicstm_InitializeFromIStreamRegion}},
    });
  }
  return s_v;
}

uint32_t wicsrc_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<WICBitmapSource32*>(p32(a[0]));
  uint32_t r = b->refs.fetch_sub(1) - 1;
  if (r == 0) { b->~WICBitmapSource32(); low32_free(b); }
  return r;
}
uint32_t wicsrc_GetSize(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<WICBitmapSource32*>(p32(a[0]));
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = b->w;
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = b->h;
  return kSOk;
}
uint32_t wicsrc_GetPixelFormat(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<WICBitmapSource32*>(p32(a[0]));
  if (!a[1]) return kEPointer;
  std::memcpy(p32(a[1]), b->premul ? kGuid32bppPBGRA : kGuid32bppBGRA, 16);
  return kSOk;
}
uint32_t wicsrc_GetResolution(const uint32_t* a, cpu::Guest32Regs*) {
  double dpi = 96.0;
  if (a[1]) std::memcpy(p32(a[1]), &dpi, 8);
  if (a[2]) std::memcpy(p32(a[2]), &dpi, 8);
  return kSOk;
}
uint32_t wicsrc_CopyPalette(const uint32_t*, cpu::Guest32Regs*) {
  return kWicErrPaletteUnavailable;
}
uint32_t wicsrc_CopyPixels(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<WICBitmapSource32*>(p32(a[0]));
  if (!a[4]) return kEPointer;
  int32_t rx = 0, ry = 0, rw = static_cast<int32_t>(b->w), rh = static_cast<int32_t>(b->h);
  if (a[1]) {
    const auto* rc = static_cast<const int32_t*>(p32(a[1]));
    rx = rc[0]; ry = rc[1]; rw = rc[2]; rh = rc[3];
  }
  if (rx < 0 || ry < 0 || rw <= 0 || rh <= 0 ||
      static_cast<uint32_t>(rx + rw) > b->w || static_cast<uint32_t>(ry + rh) > b->h) {
    return kEInvalidArg;
  }
  uint32_t dst_stride = a[2];
  uint32_t dst_bufsz = a[3];
  uint32_t row_bytes = static_cast<uint32_t>(rw) * 4u;
  if (dst_stride < row_bytes || dst_bufsz < dst_stride * static_cast<uint32_t>(rh)) {
    return kEInvalidArg;
  }
  auto* dst = static_cast<uint8_t*>(p32(a[4]));
  uint32_t src_stride = b->w * 4u;
  for (int32_t y = 0; y < rh; ++y) {
    const uint8_t* srow = b->pixels.data() + static_cast<size_t>(ry + y) * src_stride + static_cast<size_t>(rx) * 4u;
    std::memcpy(dst + static_cast<size_t>(y) * dst_stride, srow, row_bytes);
  }
  return kSOk;
}

uint32_t wicconv_Initialize(const uint32_t* a, cpu::Guest32Regs*) {
  auto* c = static_cast<WICBitmapSource32*>(p32(a[0]));
  uint32_t src = a[1];
  const auto* dst_fmt = a[2] ? static_cast<const uint8_t*>(p32(a[2])) : nullptr;
  bool want_premul = is_guid_pbgra(dst_fmt);
  auto* shdr = static_cast<const uint32_t*>(p32(src));
  if (!want_premul && (*shdr == get_vtbl_wic_frame32() || *shdr == get_vtbl_wic_converter32() ||
                       *shdr == get_vtbl_wic_bitmap32())) {
    auto* sb = static_cast<WICBitmapSource32*>(p32(src));
    c->w = sb->w;
    c->h = sb->h;
    c->pixels = sb->pixels;
    c->premul = sb->premul;
    return kSOk;
  }
  if (!wic_extract_source_pbgra(src, c->w, c->h, c->pixels)) {
    return kEFail;
  }
  c->premul = true;
  return kSOk;
}
uint32_t wicconv_CanConvert(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 1;
  return kSOk;
}

uint32_t wiclock_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* lk = static_cast<WICBitmapLock32*>(p32(a[0]));
  uint32_t r = lk->refs.fetch_sub(1) - 1;
  if (r == 0) {
    if (lk->bmp) {
      uint32_t ra[1] = {to32(lk->bmp)};
      wicsrc_Release(ra, nullptr);
    }
    lk->~WICBitmapLock32();
    low32_free(lk);
  }
  return r;
}
uint32_t wiclock_GetSize(const uint32_t* a, cpu::Guest32Regs*) {
  auto* lk = static_cast<WICBitmapLock32*>(p32(a[0]));
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = lk->w;
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = lk->h;
  return kSOk;
}
uint32_t wiclock_GetStride(const uint32_t* a, cpu::Guest32Regs*) {
  auto* lk = static_cast<WICBitmapLock32*>(p32(a[0]));
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = lk->stride;
  return kSOk;
}
uint32_t wiclock_GetDataPointer(const uint32_t* a, cpu::Guest32Regs*) {
  auto* lk = static_cast<WICBitmapLock32*>(p32(a[0]));
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = lk->data_size;
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = to32(lk->bmp->pixels.data() + lk->data_offset);
  return kSOk;
}
uint32_t wiclock_GetPixelFormat(const uint32_t* a, cpu::Guest32Regs*) {
  auto* lk = static_cast<WICBitmapLock32*>(p32(a[0]));
  if (!a[1]) return kEPointer;
  std::memcpy(p32(a[1]), lk->bmp->premul ? kGuid32bppPBGRA : kGuid32bppBGRA, 16);
  return kSOk;
}
uint32_t get_vtbl_wic_lock32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("windowscodecs.dll", "IWICBitmapLock", 7, {
      {0, {3, com_QI_self}},
      {1, {1, com_AddRef}},
      {2, {1, wiclock_Release}},
      {3, {3, wiclock_GetSize}},
      {4, {2, wiclock_GetStride}},
      {5, {3, wiclock_GetDataPointer}},
      {6, {2, wiclock_GetPixelFormat}},
    });
  }
  return s_v;
}

uint32_t wicbmp_Lock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<WICBitmapSource32*>(p32(a[0]));
  if (!a[3]) return kEPointer;
  int32_t rx = 0, ry = 0, rw = static_cast<int32_t>(b->w), rh = static_cast<int32_t>(b->h);
  if (a[1]) {
    const auto* rc = static_cast<const int32_t*>(p32(a[1]));
    rx = rc[0]; ry = rc[1]; rw = rc[2]; rh = rc[3];
  }
  if (rx < 0 || ry < 0 || rw <= 0 || rh <= 0 ||
      static_cast<uint32_t>(rx + rw) > b->w || static_cast<uint32_t>(ry + rh) > b->h) {
    return kEInvalidArg;
  }
  b->refs.fetch_add(1);
  auto* lk = new (low32_calloc(1, sizeof(WICBitmapLock32))) WICBitmapLock32();
  lk->vtbl32 = get_vtbl_wic_lock32();
  lk->bmp = b;
  lk->w = static_cast<uint32_t>(rw);
  lk->h = static_cast<uint32_t>(rh);
  lk->stride = b->w * 4u;
  lk->data_offset = static_cast<uint32_t>(ry) * lk->stride + static_cast<uint32_t>(rx) * 4u;
  lk->data_size = lk->stride * static_cast<uint32_t>(rh);
  *static_cast<uint32_t*>(p32(a[3])) = to32(lk);
  return kSOk;
}

uint32_t get_vtbl_wic_frame32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("windowscodecs.dll", "IWICBitmapFrameDecode", 11, {
      {0, {3, com_QI_self}},
      {1, {1, com_AddRef}},
      {2, {1, wicsrc_Release}},
      {3, {3, wicsrc_GetSize}},
      {4, {2, wicsrc_GetPixelFormat}},
      {5, {3, wicsrc_GetResolution}},
      {6, {2, wicsrc_CopyPalette}},
      {7, {5, wicsrc_CopyPixels}},
    });
  }
  return s_v;
}

uint32_t get_vtbl_wic_converter32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("windowscodecs.dll", "IWICFormatConverter", 10, {
      {0, {3, com_QI_self}},
      {1, {1, com_AddRef}},
      {2, {1, wicsrc_Release}},
      {3, {3, wicsrc_GetSize}},
      {4, {2, wicsrc_GetPixelFormat}},
      {5, {3, wicsrc_GetResolution}},
      {6, {2, wicsrc_CopyPalette}},
      {7, {5, wicsrc_CopyPixels}},
      {8, {8, wicconv_Initialize}},
      {9, {4, wicconv_CanConvert}},
    });
  }
  return s_v;
}

uint32_t get_vtbl_wic_bitmap32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("windowscodecs.dll", "IWICBitmap", 11, {
      {0, {3, com_QI_self}},
      {1, {1, com_AddRef}},
      {2, {1, wicsrc_Release}},
      {3, {3, wicsrc_GetSize}},
      {4, {2, wicsrc_GetPixelFormat}},
      {5, {3, wicsrc_GetResolution}},
      {6, {2, wicsrc_CopyPalette}},
      {7, {5, wicsrc_CopyPixels}},
      {8, {4, wicbmp_Lock}},
    });
  }
  return s_v;
}

uint32_t wicdec_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* d = static_cast<WICDecoder32*>(p32(a[0]));
  uint32_t r = d->refs.fetch_sub(1) - 1;
  if (r == 0) { d->~WICDecoder32(); low32_free(d); }
  return r;
}
uint32_t wicdec_Initialize(const uint32_t* a, cpu::Guest32Regs*) {
  auto* d = static_cast<WICDecoder32*>(p32(a[0]));
  std::vector<uint8_t> raw;
  if (!read_guest_istream(a[1], raw)) return kEFail;
  if (!decode_bytes_bgra(raw.data(), raw.size(), d->w, d->h, d->pixels)) return kEFail;
  d->decoded = true;
  return kSOk;
}
uint32_t wicdec_GetFrameCount(const uint32_t* a, cpu::Guest32Regs*) {
  auto* d = static_cast<WICDecoder32*>(p32(a[0]));
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = d->decoded ? 1u : 0u;
  return kSOk;
}
uint32_t wicdec_GetFrame(const uint32_t* a, cpu::Guest32Regs*) {
  auto* d = static_cast<WICDecoder32*>(p32(a[0]));
  if (!a[2]) return kEPointer;
  if (!d->decoded || a[1] != 0) {
    *static_cast<uint32_t*>(p32(a[2])) = 0;
    return kEInvalidArg;
  }
  auto* f = new (low32_calloc(1, sizeof(WICBitmapSource32))) WICBitmapSource32();
  f->vtbl32 = get_vtbl_wic_frame32();
  f->w = d->w;
  f->h = d->h;
  f->pixels = d->pixels;
  f->premul = false;
  *static_cast<uint32_t*>(p32(a[2])) = to32(f);
  return kSOk;
}

uint32_t get_vtbl_wic_decoder32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("windowscodecs.dll", "IWICBitmapDecoder", 14, {
      {0,  {3, com_QI_self}},
      {1,  {1, com_AddRef}},
      {2,  {1, wicdec_Release}},
      {4,  {3, wicdec_Initialize}},
      {12, {2, wicdec_GetFrameCount}},
      {13, {3, wicdec_GetFrame}},
    });
  }
  return s_v;
}

uint32_t wicfac_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* f = static_cast<WICFactory32*>(p32(a[0]));
  uint32_t r = f->refs.fetch_sub(1) - 1;
  if (r == 0) { f->~WICFactory32(); low32_free(f); }
  return r;
}
uint32_t wicfac_CreateDecoderFromFilename(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[5]) return kEPointer;
  std::vector<uint8_t> raw;
  if (!read_host_file(static_cast<const char16_t*>(p32(a[1])), raw)) return 0x80070002u;
  auto* d = new (low32_calloc(1, sizeof(WICDecoder32))) WICDecoder32();
  d->vtbl32 = get_vtbl_wic_decoder32();
  if (!decode_bytes_bgra(raw.data(), raw.size(), d->w, d->h, d->pixels)) {
    d->~WICDecoder32();
    low32_free(d);
    return kEFail;
  }
  d->decoded = true;
  *static_cast<uint32_t*>(p32(a[5])) = to32(d);
  return kSOk;
}
uint32_t wicfac_CreateDecoderFromStream(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[4]) return kEPointer;
  std::vector<uint8_t> raw;
  if (!read_guest_istream(a[1], raw)) return kEFail;
  auto* d = new (low32_calloc(1, sizeof(WICDecoder32))) WICDecoder32();
  d->vtbl32 = get_vtbl_wic_decoder32();
  if (!decode_bytes_bgra(raw.data(), raw.size(), d->w, d->h, d->pixels)) {
    d->~WICDecoder32();
    low32_free(d);
    return kEFail;
  }
  d->decoded = true;
  *static_cast<uint32_t*>(p32(a[4])) = to32(d);
  return kSOk;
}
uint32_t wicfac_CreateFormatConverter(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return kEPointer;
  auto* c = new (low32_calloc(1, sizeof(WICBitmapSource32))) WICBitmapSource32();
  c->vtbl32 = get_vtbl_wic_converter32();
  *static_cast<uint32_t*>(p32(a[1])) = to32(c);
  return kSOk;
}
uint32_t wicfac_CreateStream(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return kEPointer;
  auto* s = new (low32_calloc(1, sizeof(WICStream32))) WICStream32();
  s->vtbl32 = get_vtbl_wic_stream32();
  *static_cast<uint32_t*>(p32(a[1])) = to32(s);
  return kSOk;
}
uint32_t wicfac_CreateBitmap(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[5]) return kEPointer;
  uint32_t w = a[1], h = a[2];
  auto* b = new (low32_calloc(1, sizeof(WICBitmapSource32))) WICBitmapSource32();
  b->vtbl32 = get_vtbl_wic_bitmap32();
  b->w = w;
  b->h = h;
  b->pixels.assign(static_cast<size_t>(w) * h * 4u, 0);
  b->premul = is_guid_pbgra(a[3] ? static_cast<const uint8_t*>(p32(a[3])) : nullptr);
  *static_cast<uint32_t*>(p32(a[5])) = to32(b);
  return kSOk;
}
uint32_t wicfac_CreateBitmapFromSource(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return kEPointer;
  auto* b = new (low32_calloc(1, sizeof(WICBitmapSource32))) WICBitmapSource32();
  b->vtbl32 = get_vtbl_wic_bitmap32();
  if (!wic_extract_source_pbgra(a[1], b->w, b->h, b->pixels)) {
    b->~WICBitmapSource32();
    low32_free(b);
    return kEFail;
  }
  b->premul = true;
  *static_cast<uint32_t*>(p32(a[3])) = to32(b);
  return kSOk;
}
uint32_t wicfac_CreateBitmapFromMemory(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[7] || !a[6]) return kEPointer;
  uint32_t w = a[1], h = a[2], stride = a[4];
  auto* b = new (low32_calloc(1, sizeof(WICBitmapSource32))) WICBitmapSource32();
  b->vtbl32 = get_vtbl_wic_bitmap32();
  b->w = w;
  b->h = h;
  b->pixels.resize(static_cast<size_t>(w) * h * 4u);
  const auto* src = static_cast<const uint8_t*>(p32(a[6]));
  for (uint32_t y = 0; y < h; ++y) {
    std::memcpy(b->pixels.data() + static_cast<size_t>(y) * w * 4u,
                src + static_cast<size_t>(y) * stride, w * 4u);
  }
  b->premul = is_guid_pbgra(a[3] ? static_cast<const uint8_t*>(p32(a[3])) : nullptr);
  *static_cast<uint32_t*>(p32(a[7])) = to32(b);
  return kSOk;
}

uint32_t get_vtbl_wic_factory32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("windowscodecs.dll", "IWICImagingFactory", 28, {
      {0,  {3, com_QI_self}},
      {1,  {1, com_AddRef}},
      {2,  {1, wicfac_Release}},
      {3,  {6, wicfac_CreateDecoderFromFilename}},
      {4,  {5, wicfac_CreateDecoderFromStream}},
      {10, {2, wicfac_CreateFormatConverter}},
      {14, {2, wicfac_CreateStream}},
      {17, {6, wicfac_CreateBitmap}},
      {18, {4, wicfac_CreateBitmapFromSource}},
      {20, {8, wicfac_CreateBitmapFromMemory}},
    });
  }
  return s_v;
}

} // namespace

uint32_t create_wic_factory32(uint32_t ppv_out) {
  if (!ppv_out) return kEPointer;
  auto* f = new (low32_calloc(1, sizeof(WICFactory32))) WICFactory32();
  f->vtbl32 = get_vtbl_wic_factory32();
  *static_cast<uint32_t*>(p32(ppv_out)) = to32(f);
  URN_INFO("wic", "CoCreateInstance(CLSID_WICImagingFactory) -> 0x%08x", to32(f));
  return kSOk;
}

bool wic_extract_source_pbgra(uint32_t wic_source32, uint32_t& out_w, uint32_t& out_h,
                              std::vector<uint8_t>& out_pbgra) {
  if (!wic_source32) return false;
  uint32_t vtbl = *static_cast<const uint32_t*>(p32(wic_source32));
  if (vtbl == get_vtbl_wic_frame32() || vtbl == get_vtbl_wic_converter32() ||
      vtbl == get_vtbl_wic_bitmap32()) {
    auto* sb = static_cast<WICBitmapSource32*>(p32(wic_source32));
    out_w = sb->w;
    out_h = sb->h;
    out_pbgra = sb->pixels;
    if (!sb->premul) premultiply_bgra(out_pbgra);
    return out_w > 0 && out_h > 0;
  }
  if (!vtbl) return false;
  uint32_t fn_size = *static_cast<const uint32_t*>(p32(vtbl + 3u * 4u));
  uint32_t fn_copy = *static_cast<const uint32_t*>(p32(vtbl + 7u * 4u));
  if (!fn_size || !fn_copy) return false;
  auto* wh = static_cast<uint32_t*>(low32_calloc(2, 4));
  uint32_t sa[3] = {wic_source32, to32(&wh[0]), to32(&wh[1])};
  uint32_t hr = cpu::call_guest32(fn_size, sa, 3);
  out_w = wh[0];
  out_h = wh[1];
  low32_free(wh);
  if (hr != 0 || out_w == 0 || out_h == 0) return false;
  uint32_t stride = out_w * 4u;
  uint32_t sz = stride * out_h;
  auto* buf = static_cast<uint8_t*>(low32_calloc(1, sz));
  uint32_t ca[5] = {wic_source32, 0, stride, sz, to32(buf)};
  hr = cpu::call_guest32(fn_copy, ca, 5);
  if (hr == 0) {
    out_pbgra.assign(buf, buf + sz);
  }
  low32_free(buf);
  return hr == 0;
}

// =========================================================================
// 64-bit windowscodecs.dll (WIC) proxy exports sharing decode_bytes_bgra
// =========================================================================
namespace {

struct WicObj64 {
  void** vtable = nullptr;
  std::atomic<uint32_t> refs{1};
  std::vector<uint8_t> mem;
  std::vector<uint8_t> bgra;
  uint32_t w = 0, h = 0;
};
void* g_vt_wic64[8]{};

URN_MS_ABI int32_t wic64_QI(WicObj64* self, const void*, void** ppv) {
  if (!ppv) return static_cast<int32_t>(kEPointer);
  self->refs.fetch_add(1, std::memory_order_relaxed);
  *ppv = self;
  return 0;
}
URN_MS_ABI uint32_t wic64_AddRef(WicObj64* self) {
  return self->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}
URN_MS_ABI uint32_t wic64_Release(WicObj64* self) {
  uint32_t r = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (r == 0) delete self;
  return r;
}

WicObj64* alloc_wic64() {
  if (!g_vt_wic64[0]) {
    g_vt_wic64[0] = ::urn::cpu::wrap_com64_slot(&wic64_QI);
    g_vt_wic64[1] = ::urn::cpu::wrap_com64_slot(&wic64_AddRef);
    g_vt_wic64[2] = ::urn::cpu::wrap_com64_slot(&wic64_Release);
  }
  auto* o = new WicObj64();
  o->vtable = g_vt_wic64;
  return o;
}

URN_MS_ABI int32_t wic64_CreateImagingFactory_Proxy(uint32_t, WicObj64** ppFactory) {
  if (!ppFactory) return static_cast<int32_t>(kEInvalidArg);
  *ppFactory = alloc_wic64();
  return 0;
}
URN_MS_ABI int32_t wic64_CreateStream_Proxy(WicObj64*, WicObj64** ppStream) {
  if (!ppStream) return static_cast<int32_t>(kEInvalidArg);
  *ppStream = alloc_wic64();
  return 0;
}
URN_MS_ABI int32_t wic64_StreamInitFromMemory_Proxy(WicObj64* st, const uint8_t* buf, uint32_t sz) {
  if (!st || !buf) return static_cast<int32_t>(kEInvalidArg);
  st->mem.assign(buf, buf + sz);
  return 0;
}
URN_MS_ABI int32_t wic64_CreateDecoderFromStream_Proxy(WicObj64*, WicObj64* st, const void*, uint32_t, WicObj64** ppDec) {
  if (!ppDec) return static_cast<int32_t>(kEInvalidArg);
  auto* d = alloc_wic64();
  if (st && !st->mem.empty()) {
    decode_bytes_bgra(st->mem.data(), st->mem.size(), d->w, d->h, d->bgra);
  }
  if (d->w == 0 || d->h == 0) { d->w = 1; d->h = 1; d->bgra.assign(4, 0); }
  *ppDec = d;
  return 0;
}
URN_MS_ABI int32_t wic64_DecoderGetFrame_Proxy(WicObj64* dec, uint32_t, WicObj64** ppFrame) {
  if (!dec || !ppFrame) return static_cast<int32_t>(kEInvalidArg);
  dec->refs.fetch_add(1, std::memory_order_relaxed);
  *ppFrame = dec;
  return 0;
}
URN_MS_ABI int32_t wic64_CreateFormatConverter_Proxy(WicObj64*, WicObj64** ppConv) {
  if (!ppConv) return static_cast<int32_t>(kEInvalidArg);
  *ppConv = alloc_wic64();
  return 0;
}
URN_MS_ABI int32_t wic64_FormatConverterInit_Proxy(WicObj64* conv, WicObj64* src, const uint8_t* dst_fmt, uint32_t, void*, double, uint32_t) {
  if (!conv || !src) return static_cast<int32_t>(kEInvalidArg);
  conv->w = src->w;
  conv->h = src->h;
  conv->bgra = src->bgra;
  if (is_guid_pbgra(dst_fmt)) premultiply_bgra(conv->bgra);
  return 0;
}
URN_MS_ABI int32_t wic64_CreateFlipRotator_Proxy(WicObj64*, WicObj64** ppRot) {
  if (!ppRot) return static_cast<int32_t>(kEInvalidArg);
  *ppRot = alloc_wic64();
  return 0;
}
URN_MS_ABI int32_t wic64_FlipRotatorInit_Proxy(WicObj64* rot, WicObj64* src, uint32_t) {
  if (!rot || !src) return static_cast<int32_t>(kEInvalidArg);
  rot->w = src->w;
  rot->h = src->h;
  rot->bgra = src->bgra;
  return 0;
}
URN_MS_ABI int32_t wic64_SourceGetSize_Proxy(WicObj64* src, uint32_t* pw, uint32_t* ph) {
  if (!src) return static_cast<int32_t>(kEInvalidArg);
  if (pw) *pw = src->w ? src->w : 1u;
  if (ph) *ph = src->h ? src->h : 1u;
  return 0;
}
URN_MS_ABI int32_t wic64_SourceCopyPixels_Proxy(WicObj64* src, const void*, uint32_t stride, uint32_t buf_sz, uint8_t* dst) {
  if (!src || !dst) return static_cast<int32_t>(kEInvalidArg);
  uint32_t row_bytes = src->w * 4u;
  for (uint32_t y = 0; y < src->h; ++y) {
    size_t dst_off = static_cast<size_t>(y) * stride;
    size_t src_off = static_cast<size_t>(y) * row_bytes;
    if (dst_off >= buf_sz || src_off >= src->bgra.size()) break;
    size_t n = std::min<size_t>({row_bytes, buf_sz - dst_off, src->bgra.size() - src_off});
    std::memcpy(dst + dst_off, src->bgra.data() + src_off, n);
  }
  return 0;
}

uint32_t wic32_CreateImagingFactory_Proxy(const uint32_t* a, cpu::Guest32Regs*) {
  return create_wic_factory32(a[1]);
}
uint32_t wic32_CreateFlipRotator_Proxy(const uint32_t* a, cpu::Guest32Regs*) {
  return wicfac_CreateFormatConverter(a, nullptr);
}
uint32_t wic32_FlipRotatorInit_Proxy(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dst = static_cast<WICBitmapSource32*>(p32(a[0]));
  auto* src = static_cast<WICBitmapSource32*>(p32(a[1]));
  if (!dst || !src) return 0x80070057u;
  dst->w = src->w; dst->h = src->h; dst->pixels = src->pixels;
  return 0;
}

} // namespace

void register_wic64_apis(Runtime& rt) {
  const char* wic = "windowscodecs.dll";
  rt.register_api_with_32(wic, "WICCreateImagingFactory_Proxy",                    &wic64_CreateImagingFactory_Proxy,   2, wic32_CreateImagingFactory_Proxy);
  rt.register_api_with_32(wic, "IWICImagingFactory_CreateStream_Proxy",            &wic64_CreateStream_Proxy,           2, wicfac_CreateStream);
  rt.register_api_with_32(wic, "IWICStream_InitializeFromMemory_Proxy",            &wic64_StreamInitFromMemory_Proxy,   3, wicstm_InitializeFromMemory);
  rt.register_api_with_32(wic, "IWICImagingFactory_CreateDecoderFromStream_Proxy", &wic64_CreateDecoderFromStream_Proxy,4, wicfac_CreateDecoderFromStream);
  rt.register_api_with_32(wic, "IWICBitmapDecoder_GetFrame_Proxy",                 &wic64_DecoderGetFrame_Proxy,        3, wicdec_GetFrame);
  rt.register_api_with_32(wic, "IWICImagingFactory_CreateFormatConverter_Proxy",   &wic64_CreateFormatConverter_Proxy,  2, wicfac_CreateFormatConverter);
  rt.register_api_with_32(wic, "IWICFormatConverter_Initialize_Proxy",             &wic64_FormatConverterInit_Proxy,    7, wicconv_Initialize);
  rt.register_api_with_32(wic, "IWICImagingFactory_CreateBitmapFlipRotator_Proxy", &wic64_CreateFlipRotator_Proxy,      2, wic32_CreateFlipRotator_Proxy);
  rt.register_api_with_32(wic, "IWICBitmapFlipRotator_Initialize_Proxy",           &wic64_FlipRotatorInit_Proxy,        3, wic32_FlipRotatorInit_Proxy);
  rt.register_api_with_32(wic, "IWICBitmapSource_GetSize_Proxy",                   &wic64_SourceGetSize_Proxy,          3, wicsrc_GetSize);
  rt.register_api_with_32(wic, "IWICBitmapSource_CopyPixels_Proxy",                &wic64_SourceCopyPixels_Proxy,       5, wicsrc_CopyPixels);
}

} // namespace urn::win32
