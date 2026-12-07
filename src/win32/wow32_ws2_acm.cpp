#include "win32/wow32_bridge.hpp"
#include "win32/lowmem32.hpp"
#include "win32/win32_types.hpp"
#include "common/log.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
}

namespace urn::win32 {

namespace {

// ---------------------------------------------------------------------------
// 1. 32-bit ws2_32.dll / wsock32.dll bridge
// ---------------------------------------------------------------------------

#pragma pack(push, 4)
struct WSADATA32 {
  uint16_t wVersion;
  uint16_t wHighVersion;
  char     szDescription[257];
  char     szSystemStatus[129];
  uint16_t iMaxSockets;
  uint16_t iMaxUdpDg;
  uint32_t lpVendorInfo;
};
static_assert(sizeof(WSADATA32) == 400);

struct FD_SET32 {
  uint32_t fd_count;
  uint32_t fd_array[64];
};
#pragma pack(pop)

struct FD_SET64 {
  uint32_t fd_count;
  uint64_t fd_array[64];
};

uint32_t w32_WSAStartup(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) {
    auto* d = static_cast<WSADATA32*>(p32(a[1]));
    std::memset(d, 0, sizeof(*d));
    d->wVersion = static_cast<uint16_t>(a[0] & 0xFFFFu);
    d->wHighVersion = 0x0202;
    std::strncpy(d->szDescription, "Urn Winsock 2.2", sizeof(d->szDescription) - 1);
    std::strncpy(d->szSystemStatus, "Running", sizeof(d->szSystemStatus) - 1);
    d->iMaxSockets = 32767;
    d->iMaxUdpDg = 65467;
  }
  return 0;
}

uint32_t w32_inet_ntoa(const uint32_t* a, cpu::Guest32Regs*) {
  static uint32_t s_buf32 = 0;
  if (!s_buf32) s_buf32 = to32(low32_calloc(1, 32));
  in_addr ia{};
  ia.s_addr = a[0];
  const char* s = ::inet_ntoa(ia);
  if (s && s_buf32) std::strncpy(static_cast<char*>(p32(s_buf32)), s, 31);
  return s_buf32;
}

uint32_t w32_select(const uint32_t* a, cpu::Guest32Regs*) {
  auto to64 = [](uint32_t p, FD_SET64* out) -> FD_SET64* {
    if (!p) return nullptr;
    const auto* s32 = static_cast<const FD_SET32*>(p32(p));
    out->fd_count = std::min<uint32_t>(s32->fd_count, 64);
    for (uint32_t i = 0; i < out->fd_count; ++i) out->fd_array[i] = s32->fd_array[i];
    return out;
  };
  auto to32_set = [](const FD_SET64* s64, uint32_t p) {
    if (!p) return;
    auto* d32 = static_cast<FD_SET32*>(p32(p));
    d32->fd_count = std::min<uint32_t>(s64->fd_count, 64);
    for (uint32_t i = 0; i < d32->fd_count; ++i) d32->fd_array[i] = static_cast<uint32_t>(s64->fd_array[i]);
  };
  FD_SET64 rf{}, wf{}, ef{};
  FD_SET64* pr = to64(a[1], &rf);
  FD_SET64* pw = to64(a[2], &wf);
  FD_SET64* pe = to64(a[3], &ef);
  using Fn = int32_t (URN_MS_ABI *)(int32_t, void*, void*, void*, const void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("ws2_32.dll", "select"));
  if (!fn) return 0xFFFFFFFFu;
  int32_t rc = fn(static_cast<int32_t>(a[0]), pr, pw, pe, p32(a[4]));
  if (rc >= 0) {
    if (pr) to32_set(pr, a[1]);
    if (pw) to32_set(pw, a[2]);
    if (pe) to32_set(pe, a[3]);
  }
  return static_cast<uint32_t>(rc);
}

uint32_t w32_WSAFDIsSet(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  const auto* s32 = static_cast<const FD_SET32*>(p32(a[1]));
  uint32_t n = std::min<uint32_t>(s32->fd_count, 64);
  for (uint32_t i = 0; i < n; ++i) {
    if (s32->fd_array[i] == a[0]) return 1;
  }
  return 0;
}

uint32_t w32_gethostbyname(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  const char* name = static_cast<const char*>(p32(a[0]));
  addrinfo hints{}, *res = nullptr;
  hints.ai_family = AF_INET;
  if (::getaddrinfo(name, nullptr, &hints, &res) != 0 || !res) return 0;
  uint32_t ipv4 = reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr.s_addr;
  ::freeaddrinfo(res);

  // Allocate persistent low-2GB HOSTENT32 layout:
  // [0] h_name32 [4] h_aliases32 [8] h_addrtype(2)+h_length(2) [12] h_addr_list32
  static uint32_t s_blk32 = 0;
  if (!s_blk32) s_blk32 = to32(low32_calloc(1, 320));
  auto* blk = static_cast<uint8_t*>(p32(s_blk32));
  std::memset(blk, 0, 320);
  uint32_t name32  = s_blk32 + 64;
  uint32_t alias32 = s_blk32 + 32;
  uint32_t list32  = s_blk32 + 40;
  uint32_t addr32  = s_blk32 + 52;
  std::strncpy(reinterpret_cast<char*>(blk + 64), name, 250);
  std::memcpy(blk + 52, &ipv4, 4);
  std::memcpy(blk + 40, &addr32, 4);
  int16_t af = 2, len = 4;
  std::memcpy(blk + 0,  &name32, 4);
  std::memcpy(blk + 4,  &alias32, 4);
  std::memcpy(blk + 8,  &af, 2);
  std::memcpy(blk + 10, &len, 2);
  std::memcpy(blk + 12, &list32, 4);
  return s_blk32;
}

uint32_t w32_WSASend(const uint32_t* a, cpu::Guest32Regs*) {
  // int WSASend(SOCKET s, LPWSABUF lpBuffers, DWORD dwBufferCount, LPDWORD lpNumberOfBytesSent, DWORD dwFlags, ...)
  if (!a[1] || a[2] == 0) return 0;
  using Fn = int32_t (URN_MS_ABI *)(uint64_t, const void*, int32_t, int32_t);
  auto fn = reinterpret_cast<Fn>(dll_host64("ws2_32.dll", "send"));
  const auto* bufs = static_cast<const uint32_t*>(p32(a[1]));
  uint32_t total = 0;
  for (uint32_t i = 0; i < a[2]; ++i) {
    uint32_t len = bufs[i * 2], ptr = bufs[i * 2 + 1];
    int32_t rc = fn ? fn(a[0], p32(ptr), static_cast<int32_t>(len), static_cast<int32_t>(a[4])) : -1;
    if (rc < 0) return 0xFFFFFFFFu;
    total += static_cast<uint32_t>(rc);
  }
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = total;
  return 0;
}

uint32_t w32_WSASendTo(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || a[2] == 0) return 0;
  using Fn = int32_t (URN_MS_ABI *)(uint64_t, const void*, int32_t, int32_t, const void*, int32_t);
  auto fn = reinterpret_cast<Fn>(dll_host64("ws2_32.dll", "sendto"));
  const auto* bufs = static_cast<const uint32_t*>(p32(a[1]));
  int32_t rc = fn ? fn(a[0], p32(bufs[1]), static_cast<int32_t>(bufs[0]), static_cast<int32_t>(a[4]),
                       p32(a[5]), static_cast<int32_t>(a[6])) : -1;
  if (rc < 0) return 0xFFFFFFFFu;
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = static_cast<uint32_t>(rc);
  return 0;
}

uint32_t w32_WSARecv(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || a[2] == 0) return 0;
  using Fn = int32_t (URN_MS_ABI *)(uint64_t, void*, int32_t, int32_t);
  auto fn = reinterpret_cast<Fn>(dll_host64("ws2_32.dll", "recv"));
  const auto* bufs = static_cast<const uint32_t*>(p32(a[1]));
  uint32_t flags = a[4] ? *static_cast<const uint32_t*>(p32(a[4])) : 0;
  int32_t rc = fn ? fn(a[0], p32(bufs[1]), static_cast<int32_t>(bufs[0]), static_cast<int32_t>(flags)) : -1;
  if (rc < 0) return 0xFFFFFFFFu;
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = static_cast<uint32_t>(rc);
  return 0;
}

uint32_t w32_WSARecvFrom(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || a[2] == 0) return 0;
  using Fn = int32_t (URN_MS_ABI *)(uint64_t, void*, int32_t, int32_t, void*, int32_t*);
  auto fn = reinterpret_cast<Fn>(dll_host64("ws2_32.dll", "recvfrom"));
  const auto* bufs = static_cast<const uint32_t*>(p32(a[1]));
  uint32_t flags = a[4] ? *static_cast<const uint32_t*>(p32(a[4])) : 0;
  int32_t rc = fn ? fn(a[0], p32(bufs[1]), static_cast<int32_t>(bufs[0]), static_cast<int32_t>(flags),
                       p32(a[5]), static_cast<int32_t*>(p32(a[6]))) : -1;
  if (rc < 0) return 0xFFFFFFFFu;
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = static_cast<uint32_t>(rc);
  return 0;
}

uint32_t w32_WSAGetOverlappedResult(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0;
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = 0;
  return 1;
}

// ---------------------------------------------------------------------------
// 2. 32-bit msacm32.dll (real FFmpeg libavcodec + libswresample ACM decoder)
// ---------------------------------------------------------------------------

#pragma pack(push, 1)
struct WAVEFORMATEX32 {
  uint16_t wFormatTag;
  uint16_t nChannels;
  uint32_t nSamplesPerSec;
  uint32_t nAvgBytesPerSec;
  uint16_t nBlockAlign;
  uint16_t wBitsPerSample;
  uint16_t cbSize;
};

struct ACMSTREAMHEADER32 {
  uint32_t cbStruct;
  uint32_t fdwStatus;
  uint32_t dwUser;
  uint32_t pbSrc;
  uint32_t cbSrcLength;
  uint32_t cbSrcLengthUsed;
  uint32_t dwSrcUser;
  uint32_t pbDst;
  uint32_t cbDstLength;
  uint32_t cbDstLengthUsed;
  uint32_t dwDstUser;
  uint32_t dwReservedDriver[10];
};
static_assert(sizeof(ACMSTREAMHEADER32) == 84);
#pragma pack(pop)

struct AcmStreamObj {
  WAVEFORMATEX32 src_fmt{};
  WAVEFORMATEX32 dst_fmt{};
  AVCodecContext* dec = nullptr;
  AVCodecParserContext* parser = nullptr;
  SwrContext* swr = nullptr;
  std::vector<uint8_t> pcm_fifo;

  ~AcmStreamObj() {
    if (swr) swr_free(&swr);
    if (parser) av_parser_close(parser);
    if (dec) avcodec_free_context(&dec);
  }
};

std::mutex g_acm_mtx;
std::unordered_map<uint32_t, AcmStreamObj*> g_acm_streams;
std::atomic<uint32_t> g_next_acm_handle{0x0AC00001u};

AVCodecID wformat_to_avcodec(const WAVEFORMATEX32& wf) {
  switch (wf.wFormatTag) {
    case 0x0001: { // WAVE_FORMAT_PCM
      if (wf.wBitsPerSample == 8)  return AV_CODEC_ID_PCM_U8;
      if (wf.wBitsPerSample == 24) return AV_CODEC_ID_PCM_S24LE;
      if (wf.wBitsPerSample == 32) return AV_CODEC_ID_PCM_S32LE;
      return AV_CODEC_ID_PCM_S16LE;
    }
    case 0x0002: return AV_CODEC_ID_ADPCM_MS;
    case 0x0003: return (wf.wBitsPerSample == 64) ? AV_CODEC_ID_PCM_F64LE : AV_CODEC_ID_PCM_F32LE;
    case 0x0006: return AV_CODEC_ID_PCM_ALAW;
    case 0x0007: return AV_CODEC_ID_PCM_MULAW;
    case 0x0011: return AV_CODEC_ID_ADPCM_IMA_WAV;
    case 0x0031: return AV_CODEC_ID_GSM_MS;
    case 0x0050: return AV_CODEC_ID_MP2;
    case 0x0055: return AV_CODEC_ID_MP3;
    default:     return AV_CODEC_ID_NONE;
  }
}

uint32_t acm_Metrics(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 11u; // MMSYSERR_INVALPARAM
  uint32_t metric = a[1];
  uint32_t val = 1;
  if (metric == 50 /*ACM_METRIC_MAX_SIZE_FORMAT*/) val = 50;
  else if (metric == 51 /*ACM_METRIC_MAX_SIZE_FILTER*/) val = 36;
  *static_cast<uint32_t*>(p32(a[2])) = val;
  return 0;
}

uint32_t acm_FormatSuggest(const uint32_t* a, cpu::Guest32Regs*) {
  // MMRESULT acmFormatSuggest(HACMDRIVER, LPWAVEFORMATEX pwfxSrc, LPWAVEFORMATEX pwfxDst, DWORD cbwfxDst, DWORD fdwSuggest)
  if (!a[1] || !a[2] || a[3] < 16) return 11u;
  const auto* src = static_cast<const WAVEFORMATEX32*>(p32(a[1]));
  auto* dst = static_cast<WAVEFORMATEX32*>(p32(a[2]));
  uint32_t flags = a[4];
  uint16_t ch = ((flags & 0x00020000u) && dst->nChannels) ? dst->nChannels : (src->nChannels ? src->nChannels : 2);
  uint32_t sr = ((flags & 0x00040000u) && dst->nSamplesPerSec) ? dst->nSamplesPerSec : (src->nSamplesPerSec ? src->nSamplesPerSec : 44100);
  uint16_t bits = ((flags & 0x00080000u) && dst->wBitsPerSample) ? dst->wBitsPerSample : 16;
  dst->wFormatTag = 1; // WAVE_FORMAT_PCM
  dst->nChannels = ch;
  dst->nSamplesPerSec = sr;
  dst->wBitsPerSample = bits;
  dst->nBlockAlign = static_cast<uint16_t>(ch * (bits / 8));
  dst->nAvgBytesPerSec = sr * dst->nBlockAlign;
  if (a[3] >= 18) dst->cbSize = 0;
  return 0;
}

uint32_t acm_StreamOpen(const uint32_t* a, cpu::Guest32Regs*) {
  // MMRESULT acmStreamOpen(LPHACMSTREAM phas, HACMDRIVER, LPWAVEFORMATEX pwfxSrc, LPWAVEFORMATEX pwfxDst,
  //                        LPWAVEFILTER, DWORD_PTR dwCallback, DWORD_PTR dwInstance, DWORD fdwOpen)
  if (!a[2] || !a[3]) return 11u;
  const auto* src = static_cast<const WAVEFORMATEX32*>(p32(a[2]));
  const auto* dst = static_cast<const WAVEFORMATEX32*>(p32(a[3]));
  if (dst->wFormatTag != 1 && dst->wFormatTag != 3) return 512u; // ACMERR_NOTPOSSIBLE

  AVCodecID cid = wformat_to_avcodec(*src);
  const AVCodec* codec = (cid != AV_CODEC_ID_NONE) ? avcodec_find_decoder(cid) : nullptr;
  if (!codec) return 512u; // ACMERR_NOTPOSSIBLE
  if (a[7] & 0x00000001u /*ACM_STREAMOPENF_QUERY*/) return 0;
  if (!a[0]) return 11u;

  auto* st = new AcmStreamObj();
  std::memcpy(&st->src_fmt, src, (src->wFormatTag == 1) ? 16 : sizeof(WAVEFORMATEX32));
  std::memcpy(&st->dst_fmt, dst, (dst->wFormatTag == 1) ? 16 : sizeof(WAVEFORMATEX32));
  st->dec = avcodec_alloc_context3(codec);
  av_channel_layout_default(&st->dec->ch_layout, std::max<int>(1, st->src_fmt.nChannels));
  st->dec->sample_rate = std::max<int>(8000, static_cast<int>(st->src_fmt.nSamplesPerSec));
  st->dec->block_align = st->src_fmt.nBlockAlign;
  st->dec->bit_rate    = static_cast<int64_t>(st->src_fmt.nAvgBytesPerSec) * 8;
  st->dec->bits_per_coded_sample = st->src_fmt.wBitsPerSample;
  if (src->wFormatTag != 1 && src->cbSize > 0 && src->cbSize <= 4096) {
    st->dec->extradata = static_cast<uint8_t*>(av_mallocz(src->cbSize + AV_INPUT_BUFFER_PADDING_SIZE));
    std::memcpy(st->dec->extradata, reinterpret_cast<const uint8_t*>(src) + 18, src->cbSize);
    st->dec->extradata_size = src->cbSize;
  }
  if (avcodec_open2(st->dec, codec, nullptr) < 0) {
    delete st;
    return 512u;
  }
  if (cid == AV_CODEC_ID_MP3 || cid == AV_CODEC_ID_MP2) {
    st->parser = av_parser_init(cid);
  }
  uint32_t h = g_next_acm_handle.fetch_add(1);
  {
    std::lock_guard<std::mutex> lock(g_acm_mtx);
    g_acm_streams[h] = st;
  }
  *static_cast<uint32_t*>(p32(a[0])) = h;
  return 0;
}

uint32_t acm_StreamClose(const uint32_t* a, cpu::Guest32Regs*) {
  AcmStreamObj* st = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_acm_mtx);
    auto it = g_acm_streams.find(a[0]);
    if (it != g_acm_streams.end()) { st = it->second; g_acm_streams.erase(it); }
  }
  delete st;
  return 0;
}

uint32_t acm_StreamReset(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_acm_mtx);
  if (auto it = g_acm_streams.find(a[0]); it != g_acm_streams.end()) {
    if (it->second->dec) avcodec_flush_buffers(it->second->dec);
    it->second->pcm_fifo.clear();
  }
  return 0;
}

uint32_t acm_StreamSize(const uint32_t* a, cpu::Guest32Regs*) {
  // MMRESULT acmStreamSize(HACMSTREAM has, DWORD cbInput, LPDWORD pdwOutputBytes, DWORD fdwSize)
  if (!a[2]) return 11u;
  std::lock_guard<std::mutex> lock(g_acm_mtx);
  auto it = g_acm_streams.find(a[0]);
  if (it == g_acm_streams.end()) return 5u; // MMSYSERR_INVALHANDLE
  const auto* st = it->second;
  uint32_t src_bps = std::max<uint32_t>(1, st->src_fmt.nAvgBytesPerSec ? st->src_fmt.nAvgBytesPerSec : 16000);
  uint32_t dst_bps = std::max<uint32_t>(1, st->dst_fmt.nAvgBytesPerSec ? st->dst_fmt.nAvgBytesPerSec : 176400);
  uint32_t align   = std::max<uint32_t>(4, st->dst_fmt.nBlockAlign);
  uint64_t out = 0;
  if ((a[3] & 0xFu) == 0 /*ACM_STREAMSIZEF_SOURCE*/) {
    out = (static_cast<uint64_t>(a[1]) * dst_bps + src_bps - 1) / src_bps + 4096;
    out = (out + align - 1) / align * align;
  } else {
    out = std::max<uint64_t>(st->src_fmt.nBlockAlign ? st->src_fmt.nBlockAlign : 1,
                             (static_cast<uint64_t>(a[1]) * src_bps) / dst_bps);
  }
  *static_cast<uint32_t*>(p32(a[2])) = static_cast<uint32_t>(out);
  return 0;
}

uint32_t acm_StreamPrepareHeader(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 11u;
  auto* hdr = static_cast<ACMSTREAMHEADER32*>(p32(a[1]));
  hdr->fdwStatus |= 0x00020000u; // ACMSTREAMHEADER_STATUSF_PREPARED
  return 0;
}

uint32_t acm_StreamUnprepareHeader(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 11u;
  auto* hdr = static_cast<ACMSTREAMHEADER32*>(p32(a[1]));
  hdr->fdwStatus &= ~0x00020000u;
  return 0;
}

uint32_t acm_StreamConvert(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 11u;
  auto* hdr = static_cast<ACMSTREAMHEADER32*>(p32(a[1]));
  std::lock_guard<std::mutex> lock(g_acm_mtx);
  auto it = g_acm_streams.find(a[0]);
  if (it == g_acm_streams.end()) return 5u;
  AcmStreamObj* st = it->second;

  const uint8_t* src_ptr = hdr->pbSrc ? static_cast<const uint8_t*>(p32(hdr->pbSrc)) : nullptr;
  uint32_t src_len = hdr->cbSrcLength;
  uint8_t* dst_ptr = hdr->pbDst ? static_cast<uint8_t*>(p32(hdr->pbDst)) : nullptr;
  uint32_t dst_cap = hdr->cbDstLength;
  hdr->cbSrcLengthUsed = 0;
  hdr->cbDstLengthUsed = 0;

  AVPacket* pkt = av_packet_alloc();
  AVFrame* frm = av_frame_alloc();
  auto drain_frames = [&]() {
    while (avcodec_receive_frame(st->dec, frm) >= 0) {
      AVSampleFormat out_sf = (st->dst_fmt.wFormatTag == 3) ? AV_SAMPLE_FMT_FLT
                            : (st->dst_fmt.wBitsPerSample == 8) ? AV_SAMPLE_FMT_U8 : AV_SAMPLE_FMT_S16;
      int out_ch_n = std::max<int>(1, st->dst_fmt.nChannels);
      int out_sr   = std::max<int>(8000, static_cast<int>(st->dst_fmt.nSamplesPerSec));
      if (!st->swr) {
        AVChannelLayout out_ch{};
        av_channel_layout_default(&out_ch, out_ch_n);
        swr_alloc_set_opts2(&st->swr, &out_ch, out_sf, out_sr,
                            &st->dec->ch_layout, st->dec->sample_fmt, st->dec->sample_rate, 0, nullptr);
        swr_init(st->swr);
        av_channel_layout_uninit(&out_ch);
      }
      int max_out = swr_get_out_samples(st->swr, frm->nb_samples) + 32;
      int bytes_per_smp = out_ch_n * av_get_bytes_per_sample(out_sf);
      size_t prev = st->pcm_fifo.size();
      st->pcm_fifo.resize(prev + static_cast<size_t>(max_out * bytes_per_smp));
      uint8_t* out_p = st->pcm_fifo.data() + prev;
      int got = swr_convert(st->swr, &out_p, max_out,
                            const_cast<const uint8_t**>(frm->extended_data), frm->nb_samples);
      st->pcm_fifo.resize(prev + static_cast<size_t>(std::max(0, got) * bytes_per_smp));
    }
  };

  if (src_ptr && src_len > 0) {
    if (st->parser) {
      uint32_t off = 0;
      while (off < src_len) {
        uint8_t* pout = nullptr;
        int pout_sz = 0;
        int used = av_parser_parse2(st->parser, st->dec, &pout, &pout_sz,
                                    src_ptr + off, static_cast<int>(src_len - off),
                                    AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
        if (used <= 0) break;
        off += static_cast<uint32_t>(used);
        if (pout && pout_sz > 0) {
          pkt->data = pout;
          pkt->size = pout_sz;
          if (avcodec_send_packet(st->dec, pkt) >= 0) drain_frames();
        }
      }
      hdr->cbSrcLengthUsed = off;
    } else {
      uint32_t blk = st->src_fmt.nBlockAlign ? st->src_fmt.nBlockAlign : 1;
      uint32_t feed = (src_len >= blk) ? (src_len / blk * blk) : src_len;
      pkt->data = const_cast<uint8_t*>(src_ptr);
      pkt->size = static_cast<int>(feed);
      if (avcodec_send_packet(st->dec, pkt) >= 0) drain_frames();
      hdr->cbSrcLengthUsed = feed;
    }
  } else if (a[2] & 0x00000020u /*ACM_STREAMCONVERTF_END*/) {
    avcodec_send_packet(st->dec, nullptr);
    drain_frames();
  }
  av_frame_free(&frm);
  av_packet_free(&pkt);

  if (dst_ptr && dst_cap > 0 && !st->pcm_fifo.empty()) {
    uint32_t copy_n = static_cast<uint32_t>(std::min<size_t>(dst_cap, st->pcm_fifo.size()));
    std::memcpy(dst_ptr, st->pcm_fifo.data(), copy_n);
    st->pcm_fifo.erase(st->pcm_fifo.begin(), st->pcm_fifo.begin() + static_cast<ptrdiff_t>(copy_n));
    hdr->cbDstLengthUsed = copy_n;
  }
  hdr->fdwStatus |= 0x00010000u; // ACMSTREAMHEADER_STATUSF_DONE
  return 0;
}

} // namespace

void register_wow32_ws2_acm() {
  auto reg_ws = [](const char* nm, const char* ord, uint32_t n) {
    if (nm)  reg32_fwd("ws2_32.dll", nm,  n);
    if (ord) reg32_fwd("ws2_32.dll", ord, n);
  };
  auto reg_ws_c = [](const char* nm, const char* ord, uint32_t n, Custom32Fn f) {
    if (nm)  reg32_custom("ws2_32.dll", nm,  n, f);
    if (ord) reg32_custom("ws2_32.dll", ord, n, f);
  };
  reg_ws("accept",          "ord_1",   3);
  reg_ws("bind",            "ord_2",   3);
  reg_ws("closesocket",     "ord_3",   1);
  reg_ws("connect",         "ord_4",   3);
  reg_ws("getpeername",     "ord_5",   3);
  reg_ws("getsockname",     "ord_6",   3);
  reg_ws("getsockopt",      "ord_7",   5);
  reg_ws("htonl",           "ord_8",   1);
  reg_ws("htons",           "ord_9",   1);
  reg_ws("ioctlsocket",     "ord_10",  3);
  reg_ws("inet_addr",       "ord_11",  1);
  reg_ws_c("inet_ntoa",     "ord_12",  1, w32_inet_ntoa);
  reg_ws("listen",          "ord_13",  2);
  reg_ws("ntohl",           "ord_14",  1);
  reg_ws("ntohs",           "ord_15",  1);
  reg_ws("recv",            "ord_16",  4);
  reg_ws("recvfrom",        "ord_17",  6);
  reg_ws_c("select",        "ord_18",  5, w32_select);
  reg_ws("send",            "ord_19",  4);
  reg_ws("sendto",          "ord_20",  6);
  reg_ws("setsockopt",      "ord_21",  5);
  reg_ws("shutdown",        "ord_22",  2);
  reg_ws("socket",          "ord_23",  3);
  reg_ws_c("gethostbyname", "ord_52",  1, w32_gethostbyname);
  reg_ws("gethostname",     "ord_57",  2);
  reg_ws("WSAGetLastError", "ord_111", 0);
  reg_ws("WSASetLastError", "ord_112", 1);
  reg_ws_c("WSACancelBlockingCall", "ord_113", 0, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0; });
  reg_ws_c("WSAIsBlocking",         "ord_114", 0, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0; });
  reg_ws_c("WSAStartup",    "ord_115", 2, w32_WSAStartup);
  reg_ws("WSACleanup",      "ord_116", 0);
  reg_ws_c("__WSAFDIsSet",  "ord_151", 2, w32_WSAFDIsSet);
  reg_ws("inet_pton",       nullptr,   3);
  reg_ws("inet_ntop",       nullptr,   4);
  reg_ws_c("WSASend",                nullptr, 7, w32_WSASend);
  reg_ws_c("WSASendTo",              nullptr, 9, w32_WSASendTo);
  reg_ws_c("WSARecv",                nullptr, 7, w32_WSARecv);
  reg_ws_c("WSARecvFrom",            nullptr, 9, w32_WSARecvFrom);
  reg_ws_c("WSAGetOverlappedResult", nullptr, 5, w32_WSAGetOverlappedResult);

  reg32_custom("msacm32.dll", "acmMetrics",               3, acm_Metrics);
  reg32_custom("msacm32.dll", "acmFormatSuggest",         5, acm_FormatSuggest);
  reg32_custom("msacm32.dll", "acmStreamOpen",            8, acm_StreamOpen);
  reg32_custom("msacm32.dll", "acmStreamClose",           2, acm_StreamClose);
  reg32_custom("msacm32.dll", "acmStreamReset",           2, acm_StreamReset);
  reg32_custom("msacm32.dll", "acmStreamSize",            4, acm_StreamSize);
  reg32_custom("msacm32.dll", "acmStreamPrepareHeader",   3, acm_StreamPrepareHeader);
  reg32_custom("msacm32.dll", "acmStreamUnprepareHeader", 3, acm_StreamUnprepareHeader);
  reg32_custom("msacm32.dll", "acmStreamConvert",         3, acm_StreamConvert);
  reg32_custom("msacm32.dll", "acmGetVersion",            0, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0x05000000u; });
  auto acm_ok0 = [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0; };
  reg32_custom("msacm32.dll", "acmFormatChooseA",         1, acm_ok0);
  reg32_custom("msacm32.dll", "acmFormatChooseW",         1, acm_ok0);
  reg32_custom("msacm32.dll", "acmFormatDetailsA",        3, acm_ok0);
  reg32_custom("msacm32.dll", "acmFormatDetailsW",        3, acm_ok0);
  reg32_custom("msacm32.dll", "acmFormatTagDetailsA",     3, acm_ok0);
  reg32_custom("msacm32.dll", "acmFormatTagDetailsW",     3, acm_ok0);
  reg32_custom("msacm32.dll", "acmDriverEnum",            3, acm_ok0);
  reg32_custom("msacm32.dll", "acmDriverOpen",            3, acm_ok0);
  reg32_custom("msacm32.dll", "acmDriverClose",           2, acm_ok0);
  reg32_custom("msacm32.dll", "acmDriverDetailsA",        3, acm_ok0);
  reg32_custom("msacm32.dll", "acmDriverDetailsW",        3, acm_ok0);
  reg32_custom("msacm32.dll", "acmFormatEnumA",           5, acm_ok0);
  reg32_custom("msacm32.dll", "acmFormatEnumW",           5, acm_ok0);
  reg32_custom("msacm32.dll", "acmFormatTagEnumA",        5, acm_ok0);
  reg32_custom("msacm32.dll", "acmFormatTagEnumW",        5, acm_ok0);
  reg32_custom("msacm32.dll", "acmStreamMessage",         4, acm_ok0);
  reg32_custom("msacm32.dll", "acmDriverID",              3, acm_ok0);
  reg32_custom("msacm32.dll", "acmDriverMessage",         4, acm_ok0);
  reg32_custom("msacm32.dll", "acmDriverPriority",        3, acm_ok0);
  reg32_custom("msacm32.dll", "acmDriverAddA",            5, acm_ok0);
  reg32_custom("msacm32.dll", "acmDriverAddW",            5, acm_ok0);
  reg32_custom("msacm32.dll", "acmDriverRemove",          2, acm_ok0);
  reg32_custom("msacm32.dll", "acmFilterChooseA",         1, acm_ok0);
  reg32_custom("msacm32.dll", "acmFilterChooseW",         1, acm_ok0);
  reg32_custom("msacm32.dll", "acmFilterDetailsA",        3, acm_ok0);
  reg32_custom("msacm32.dll", "acmFilterDetailsW",        3, acm_ok0);
  reg32_custom("msacm32.dll", "acmFilterEnumA",           5, acm_ok0);
  reg32_custom("msacm32.dll", "acmFilterEnumW",           5, acm_ok0);
  reg32_custom("msacm32.dll", "acmFilterTagDetailsA",     3, acm_ok0);
  reg32_custom("msacm32.dll", "acmFilterTagDetailsW",     3, acm_ok0);
  reg32_custom("msacm32.dll", "acmFilterTagEnumA",        5, acm_ok0);
  reg32_custom("msacm32.dll", "acmFilterTagEnumW",        5, acm_ok0);
}

} // namespace urn::win32
