#include "runtime/wow32_bridge.hpp"
#include "runtime/win32_types.hpp"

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
  if (!a[2]) return 11u;
  uint32_t metric = a[1];
  uint32_t val = 1;
  if (metric == 50 /*ACM_METRIC_MAX_SIZE_FORMAT*/) val = 50;
  else if (metric == 51 /*ACM_METRIC_MAX_SIZE_FILTER*/) val = 36;
  *static_cast<uint32_t*>(p32(a[2])) = val;
  return 0;
}

uint32_t acm_FormatTagDetailsA(const uint32_t* a, cpu::Guest32Regs*) {
  // MMRESULT acmFormatTagDetailsA(HACMDRIVER had, PACMFORMATTAGDETAILSA paftd, DWORD fdwDetails)
  // Layout: [0]cbStruct [4]dwFormatTagIndex [8]dwFormatTag [12]cbFormatSize [16]fdwSupport [20]cStandardFormats [24]szFormatTag[48]
  if (!a[1]) return 11u;
  auto* d = static_cast<uint32_t*>(p32(a[1]));
  if (d[0] < 24) return 11u;
  uint32_t mode = a[2] & 0xFu;
  uint32_t tag = (mode == 0 /*INDEX*/) ? 1u : (d[2] ? d[2] : 1u);
  d[1] = 0;
  d[2] = tag;
  d[3] = (mode == 2 /*ACM_FORMATTAGDETAILSF_LARGESTSIZE*/) ? 50u : ((tag == 1u) ? 18u : 50u);
  d[4] = 0x00000010u; // ACMDRIVERDETAILS_SUPPORTF_CODEC
  d[5] = 16u;
  if (d[0] >= 72) {
    auto* sz = reinterpret_cast<char*>(d) + 24;
    std::memset(sz, 0, 48);
    std::strncpy(sz, (tag == 0x55u) ? "MPEG Layer-3" : "PCM", 47);
  }
  return 0;
}

uint32_t acm_FormatTagDetailsW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 11u;
  auto* d = static_cast<uint32_t*>(p32(a[1]));
  if (d[0] < 24) return 11u;
  uint32_t mode = a[2] & 0xFu;
  uint32_t tag = (mode == 0) ? 1u : (d[2] ? d[2] : 1u);
  d[1] = 0;
  d[2] = tag;
  d[3] = (mode == 2) ? 50u : ((tag == 1u) ? 18u : 50u);
  d[4] = 0x00000010u;
  d[5] = 16u;
  if (d[0] >= 120) {
    auto* sz = reinterpret_cast<char16_t*>(reinterpret_cast<uint8_t*>(d) + 24);
    std::memset(sz, 0, 96);
    sz[0] = u'P'; sz[1] = u'C'; sz[2] = u'M';
  }
  return 0;
}

uint32_t acm_FormatDetailsA(const uint32_t* a, cpu::Guest32Regs*) {
  // Layout: [0]cbStruct [4]dwFormatIndex [8]dwFormatTag [12]fdwSupport [16]pwfx [20]cbwfx [24]szFormat[128]
  if (!a[1]) return 11u;
  auto* d = static_cast<uint32_t*>(p32(a[1]));
  if (d[0] < 24) return 11u;
  d[3] = 0x00000010u;
  if (d[0] >= 152) {
    auto* sz = reinterpret_cast<char*>(d) + 24;
    std::memset(sz, 0, 128);
    std::strncpy(sz, "44.100 kHz, 16 Bit, Stereo", 127);
  }
  return 0;
}

uint32_t acm_FormatSuggest(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || !a[2] || a[3] < 16) return 11u;
  const auto* src = static_cast<const WAVEFORMATEX32*>(p32(a[1]));
  auto* dst = static_cast<WAVEFORMATEX32*>(p32(a[2]));
  uint32_t flags = a[4];
  uint16_t ch = ((flags & 0x00020000u) && dst->nChannels) ? dst->nChannels : (src->nChannels ? src->nChannels : 2);
  uint32_t sr = ((flags & 0x00040000u) && dst->nSamplesPerSec) ? dst->nSamplesPerSec : (src->nSamplesPerSec ? src->nSamplesPerSec : 44100);
  uint16_t bits = ((flags & 0x00080000u) && dst->wBitsPerSample) ? dst->wBitsPerSample : 16;
  dst->wFormatTag = 1;
  dst->nChannels = ch;
  dst->nSamplesPerSec = sr;
  dst->wBitsPerSample = bits;
  dst->nBlockAlign = static_cast<uint16_t>(ch * (bits / 8));
  dst->nAvgBytesPerSec = sr * dst->nBlockAlign;
  if (a[3] >= 18) dst->cbSize = 0;
  return 0;
}

uint32_t acm_StreamOpen(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2] || !a[3]) return 11u;
  const auto* src = static_cast<const WAVEFORMATEX32*>(p32(a[2]));
  const auto* dst = static_cast<const WAVEFORMATEX32*>(p32(a[3]));
  if (dst->wFormatTag != 1 && dst->wFormatTag != 3) return 512u;

  AVCodecID cid = wformat_to_avcodec(*src);
  const AVCodec* codec = (cid != AV_CODEC_ID_NONE) ? avcodec_find_decoder(cid) : nullptr;
  if (!codec) return 512u;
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
  if (!a[2]) return 11u;
  std::lock_guard<std::mutex> lock(g_acm_mtx);
  auto it = g_acm_streams.find(a[0]);
  if (it == g_acm_streams.end()) return 5u;
  const auto* st = it->second;
  uint32_t src_bps = std::max<uint32_t>(1, st->src_fmt.nAvgBytesPerSec ? st->src_fmt.nAvgBytesPerSec : 16000);
  uint32_t dst_bps = std::max<uint32_t>(1, st->dst_fmt.nAvgBytesPerSec ? st->dst_fmt.nAvgBytesPerSec : 176400);
  uint32_t align   = std::max<uint32_t>(4, st->dst_fmt.nBlockAlign);
  uint64_t out = 0;
  if ((a[3] & 0xFu) == 0) {
    uint64_t pad = (st->src_fmt.wFormatTag == 1 && st->dst_fmt.wFormatTag == 1) ? 0 : 4096;
    out = (static_cast<uint64_t>(a[1]) * dst_bps + src_bps - 1) / src_bps + pad;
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
  static_cast<ACMSTREAMHEADER32*>(p32(a[1]))->fdwStatus |= 0x00020000u;
  return 0;
}

uint32_t acm_StreamUnprepareHeader(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 11u;
  static_cast<ACMSTREAMHEADER32*>(p32(a[1]))->fdwStatus &= ~0x00020000u;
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

  // Direct PCM -> identical PCM fast path (exact 1:1 byte tracking for streaming ring buffers!)
  if (st->src_fmt.wFormatTag == 1 && st->dst_fmt.wFormatTag == 1 &&
      st->src_fmt.nChannels == st->dst_fmt.nChannels &&
      st->src_fmt.nSamplesPerSec == st->dst_fmt.nSamplesPerSec &&
      st->src_fmt.wBitsPerSample == st->dst_fmt.wBitsPerSample) {
    uint32_t blk = std::max<uint16_t>(1, st->src_fmt.nBlockAlign);
    uint32_t copy_n = (std::min(src_len, dst_cap) / blk) * blk;
    if (src_ptr && dst_ptr && copy_n > 0) {
      std::memcpy(dst_ptr, src_ptr, copy_n);
    }
    hdr->cbSrcLengthUsed = copy_n;
    hdr->cbDstLengthUsed = copy_n;
    hdr->fdwStatus |= 0x00010000u;
    return 0;
  }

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
      uint32_t src_bps = std::max<uint32_t>(1, st->src_fmt.nAvgBytesPerSec ? st->src_fmt.nAvgBytesPerSec : 16000);
      uint32_t dst_bps = std::max<uint32_t>(1, st->dst_fmt.nAvgBytesPerSec ? st->dst_fmt.nAvgBytesPerSec : 176400);
      uint32_t max_in = (dst_cap > 0)
          ? static_cast<uint32_t>(std::max<uint64_t>(blk, (static_cast<uint64_t>(dst_cap) * src_bps) / dst_bps))
          : src_len;
      uint32_t capped = std::min(src_len, max_in);
      uint32_t feed = (capped >= blk) ? (capped / blk * blk) : capped;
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

void register_wow32_msacm() {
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
  reg32_custom("msacm32.dll", "acmFormatDetailsA",        3, acm_FormatDetailsA);
  reg32_custom("msacm32.dll", "acmFormatDetailsW",        3, acm_ok0);
  reg32_custom("msacm32.dll", "acmFormatTagDetailsA",     3, acm_FormatTagDetailsA);
  reg32_custom("msacm32.dll", "acmFormatTagDetailsW",     3, acm_FormatTagDetailsW);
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
