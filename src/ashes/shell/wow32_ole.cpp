#include "runtime/wow32_bridge.hpp"
#include "ashes/script/jscript_qjs.hpp"
#include "ashes/gpu/wow32_wic.hpp"
#include "ashes/gpu/gdi_internal.hpp"
#include "ashes/script/typelib_msft.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/win32_types.hpp"
#include "ashes/audio/wasapi_sdl.hpp"
#include "ashes/audio/xaudio2_sdl.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

namespace urn::win32 {

namespace {

// Full 32-bit COM IStream backed by a low-4GB HGLOBAL buffer
// (ole32.dll!CreateStreamOnHGlobal + GetHGlobalFromStream).
struct HGlobalStream32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  std::mutex mtx;
  uint8_t* buf = nullptr;
  size_t   size = 0;
  size_t   capacity = 0;
  size_t   pos = 0;
  bool     delete_on_release = true;
};

struct STATSTG32 {
  uint32_t pwcsName;
  uint32_t type;
  uint64_t cbSize;
  uint64_t mtime;
  uint64_t ctime;
  uint64_t atime;
  uint32_t grfMode;
  uint32_t grfLocksSupported;
  uint8_t  clsid[16];
  uint32_t grfStateBits;
  uint32_t reserved;
};
static_assert(sizeof(STATSTG32) == 72);

uint32_t get_vtbl_istream32();

uint32_t istream_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  auto* s = static_cast<HGlobalStream32*>(p32(a[0]));
  s->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}

uint32_t istream_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<HGlobalStream32*>(p32(a[0]))->refs.fetch_add(1) + 1;
}

uint32_t istream_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<HGlobalStream32*>(p32(a[0]));
  uint32_t r = s->refs.fetch_sub(1) - 1;
  if (r == 0) {
    if (s->delete_on_release && s->buf) low32_free(s->buf);
    s->~HGlobalStream32();
    low32_free(s);
  }
  return r;
}

uint32_t istream_Read(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT Read(void* pv, ULONG cb, ULONG* pcbRead)
  auto* s = static_cast<HGlobalStream32*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(s->mtx);
  uint32_t cb = a[2];
  size_t avail = (s->pos < s->size) ? (s->size - s->pos) : 0;
  uint32_t to_read = static_cast<uint32_t>(std::min<size_t>(cb, avail));
  if (to_read > 0 && a[1] && s->buf) {
    std::memcpy(p32(a[1]), s->buf + s->pos, to_read);
    s->pos += to_read;
  }
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = to_read;
  return (to_read < cb) ? 1u /*S_FALSE*/ : 0u /*S_OK*/;
}

uint32_t istream_Write(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT Write(const void* pv, ULONG cb, ULONG* pcbWritten)
  auto* s = static_cast<HGlobalStream32*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(s->mtx);
  uint32_t cb = a[2];
  size_t end = s->pos + cb;
  if (end > s->capacity) {
    size_t new_cap = std::max<size_t>(end, std::max<size_t>(s->capacity * 2, 4096));
    auto* nb = static_cast<uint8_t*>(s->buf ? low32_realloc(s->buf, new_cap) : low32_malloc(new_cap));
    if (!nb) return 0x8007000Eu; // E_OUTOFMEMORY
    if (new_cap > s->capacity) std::memset(nb + s->capacity, 0, new_cap - s->capacity);
    s->buf = nb;
    s->capacity = new_cap;
  }
  if (cb > 0 && a[1] && s->buf) {
    std::memcpy(s->buf + s->pos, p32(a[1]), cb);
    s->pos += cb;
    if (s->pos > s->size) s->size = s->pos;
  }
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = cb;
  return 0; // S_OK
}

uint32_t istream_Seek(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT Seek(LARGE_INTEGER dlibMove [a[1],a[2]], DWORD dwOrigin [a[3]], ULARGE_INTEGER* plibNewPosition [a[4]])
  auto* s = static_cast<HGlobalStream32*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(s->mtx);
  int64_t move = static_cast<int64_t>((static_cast<uint64_t>(a[2]) << 32) | a[1]);
  int64_t base = 0;
  if (a[3] == 0 /*STREAM_SEEK_SET*/) base = 0;
  else if (a[3] == 1 /*STREAM_SEEK_CUR*/) base = static_cast<int64_t>(s->pos);
  else if (a[3] == 2 /*STREAM_SEEK_END*/) base = static_cast<int64_t>(s->size);
  else return 0x80030001u; // STG_E_INVALIDFUNCTION

  int64_t np = base + move;
  if (np < 0) return 0x80030019u; // STG_E_SEEKERROR
  s->pos = static_cast<size_t>(np);
  if (a[4]) {
    uint64_t u = static_cast<uint64_t>(s->pos);
    std::memcpy(p32(a[4]), &u, 8);
  }
  return 0;
}

uint32_t istream_SetSize(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT SetSize(ULARGE_INTEGER libNewSize [a[1], a[2]])
  auto* s = static_cast<HGlobalStream32*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(s->mtx);
  uint64_t nsz = (static_cast<uint64_t>(a[2]) << 32) | a[1];
  if (nsz > s->capacity) {
    size_t new_cap = static_cast<size_t>(nsz);
    auto* nb = static_cast<uint8_t*>(s->buf ? low32_realloc(s->buf, new_cap) : low32_malloc(new_cap));
    if (!nb) return 0x8007000Eu;
    std::memset(nb + s->capacity, 0, new_cap - s->capacity);
    s->buf = nb;
    s->capacity = new_cap;
  }
  s->size = static_cast<size_t>(nsz);
  return 0;
}

uint32_t istream_CopyTo(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT CopyTo(IStream* pstm, ULARGE_INTEGER cb [a[2],a[3]], ULARGE_INTEGER* pcbRead [a[4]], ULARGE_INTEGER* pcbWritten [a[5]])
  auto* s = static_cast<HGlobalStream32*>(p32(a[0]));
  if (!a[1]) return 0x80030009u;
  uint64_t want = (static_cast<uint64_t>(a[3]) << 32) | a[2];
  std::vector<uint8_t> tmp;
  {
    std::lock_guard<std::mutex> lock(s->mtx);
    size_t avail = (s->pos < s->size) ? (s->size - s->pos) : 0;
    size_t n = static_cast<size_t>(std::min<uint64_t>(want, avail));
    tmp.assign(s->buf + s->pos, s->buf + s->pos + n);
    s->pos += n;
  }
  // Write directly via guest COM vtable slot 4 (IStream::Write)
  uint32_t written = 0;
  if (!tmp.empty()) {
    void* low = low32_malloc(tmp.size());
    std::memcpy(low, tmp.data(), tmp.size());
    auto* wout = static_cast<uint32_t*>(low32_calloc(1, 4));
    uint32_t vtbl = *static_cast<uint32_t*>(p32(a[1]));
    uint32_t write_fn = static_cast<uint32_t*>(p32(vtbl))[4];
    uint32_t wargs[4] = {a[1], to32(low), static_cast<uint32_t>(tmp.size()), to32(wout)};
    cpu::call_guest32(write_fn, wargs, 4);
    written = *wout;
    low32_free(wout);
    low32_free(low);
  }
  uint64_t r64 = tmp.size(), w64 = written;
  if (a[4]) std::memcpy(p32(a[4]), &r64, 8);
  if (a[5]) std::memcpy(p32(a[5]), &w64, 8);
  return 0;
}

uint32_t istream_Commit(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t istream_Revert(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t istream_LockUnlock(const uint32_t*, cpu::Guest32Regs*) { return 0x80030001u; }

uint32_t istream_Stat(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT Stat(STATSTG* pstatstg, DWORD grfStatFlag)
  auto* s = static_cast<HGlobalStream32*>(p32(a[0]));
  if (!a[1]) return 0x80030009u;
  std::lock_guard<std::mutex> lock(s->mtx);
  auto* st = static_cast<STATSTG32*>(p32(a[1]));
  std::memset(st, 0, sizeof(*st));
  st->type = 2; // STGTY_STREAM
  st->cbSize = static_cast<uint64_t>(s->size);
  return 0;
}

uint32_t istream_Clone(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<HGlobalStream32*>(p32(a[0]));
  if (!a[1]) return 0x80030009u;
  std::lock_guard<std::mutex> lock(s->mtx);
  auto* c = new (low32_calloc(1, sizeof(HGlobalStream32))) HGlobalStream32();
  c->vtbl32 = get_vtbl_istream32();
  if (s->size > 0 && s->buf) {
    c->buf = static_cast<uint8_t*>(low32_malloc(s->size));
    std::memcpy(c->buf, s->buf, s->size);
    c->size = s->size;
    c->capacity = s->size;
  }
  c->pos = s->pos;
  c->delete_on_release = true;
  *static_cast<uint32_t*>(p32(a[1])) = to32(c);
  return 0;
}

uint32_t get_vtbl_istream32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    auto* v = static_cast<uint32_t*>(low32_calloc(14, sizeof(uint32_t)));
    struct Spec { int slot; uint32_t nargs; Custom32Fn fn; };
    const Spec specs[] = {
      {0,  3, istream_QI},
      {1,  1, istream_AddRef},
      {2,  1, istream_Release},
      {3,  4, istream_Read},
      {4,  4, istream_Write},
      {5,  5, istream_Seek},       // this + LARGE_INTEGER(2) + origin + out
      {6,  3, istream_SetSize},    // this + ULARGE_INTEGER(2)
      {7,  6, istream_CopyTo},     // this + pstm + ULARGE_INTEGER(2) + pcbR + pcbW
      {8,  2, istream_Commit},
      {9,  1, istream_Revert},
      {10, 6, istream_LockUnlock}, // this + offset(2) + cb(2) + lockType
      {11, 6, istream_LockUnlock},
      {12, 3, istream_Stat},
      {13, 2, istream_Clone},
    };
    for (const auto& sp : specs) {
      std::string nm = "__istream32_m" + std::to_string(sp.slot);
      reg32_custom("ole32.dll", nm, sp.nargs, sp.fn);
      v[sp.slot] = to32(resolve_wow32_import("ole32.dll", nm, 0, false, true));
    }
    s_v = to32(v);
  }
  return s_v;
}

uint32_t w32_CreateStreamOnHGlobal(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT CreateStreamOnHGlobal(HGLOBAL hGlobal, BOOL fDeleteOnRelease, LPSTREAM* ppstm)
  if (!a[2]) return 0x80070057u;
  auto* s = new (low32_calloc(1, sizeof(HGlobalStream32))) HGlobalStream32();
  s->vtbl32 = get_vtbl_istream32();
  s->delete_on_release = (a[1] != 0);
  if (a[0]) {
    void* ptr = p32(a[0]);
    size_t sz = low32_msize(ptr);
    s->buf = static_cast<uint8_t*>(ptr);
    s->size = sz;
    s->capacity = sz;
  }
  *static_cast<uint32_t*>(p32(a[2])) = to32(s);
  return 0; // S_OK
}

uint32_t w32_GetHGlobalFromStream(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT GetHGlobalFromStream(LPSTREAM pstm, HGLOBAL* phglobal)
  if (!a[0] || !a[1]) return 0x80070057u;
  auto* s = static_cast<HGlobalStream32*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(s->mtx);
  *static_cast<uint32_t*>(p32(a[1])) = to32(s->buf);
  return 0;
}

// ---------------------------------------------------------------------------
// Remaining 32-bit ole32.dll (13), oleaut32.dll (15 ordinals), urlmon.dll (1)
// ---------------------------------------------------------------------------
struct GUID32 { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; };

uint32_t w32_ole_ok0(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t w32_ole_notimpl(const uint32_t*, cpu::Guest32Regs*) { return 0x80004001u; }

uint32_t w32_CoTaskMemRealloc(const uint32_t* a, cpu::Guest32Regs*) {
  return to32(low32_realloc(p32(a[0]), a[1]));
}

uint32_t w32_StringFromGUID2(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1] || a[2] < 39) return 0;
  const auto* g = static_cast<const GUID32*>(p32(a[0]));
  char buf[64];
  std::snprintf(buf, sizeof(buf),
                "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                g->d1, g->d2, g->d3,
                g->d4[0], g->d4[1], g->d4[2], g->d4[3],
                g->d4[4], g->d4[5], g->d4[6], g->d4[7]);
  std::u16string w = utf::utf8_to_utf16(buf);
  std::memcpy(p32(a[1]), w.data(), (w.size() + 1) * sizeof(char16_t));
  return static_cast<uint32_t>(w.size() + 1);
}

uint32_t w32_CLSIDFromString(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0x80070057u;
  auto* ws = static_cast<LPCWSTR>(p32(a[0]));
  std::string s = utf::wstr_to_utf8(ws);
  GUID32 g{};
  unsigned d1, d2, d3, b0, b1, b2, b3, b4, b5, b6, b7;
  if (std::sscanf(s.c_str(), "{%x-%x-%x-%2x%2x-%2x%2x%2x%2x%2x%2x}",
                  &d1, &d2, &d3, &b0, &b1, &b2, &b3, &b4, &b5, &b6, &b7) == 11) {
    g.d1 = d1; g.d2 = static_cast<uint16_t>(d2); g.d3 = static_cast<uint16_t>(d3);
    g.d4[0] = static_cast<uint8_t>(b0); g.d4[1] = static_cast<uint8_t>(b1);
    g.d4[2] = static_cast<uint8_t>(b2); g.d4[3] = static_cast<uint8_t>(b3);
    g.d4[4] = static_cast<uint8_t>(b4); g.d4[5] = static_cast<uint8_t>(b5);
    g.d4[6] = static_cast<uint8_t>(b6); g.d4[7] = static_cast<uint8_t>(b7);
    std::memcpy(p32(a[1]), &g, sizeof(g));
    return 0;
  }
  return 0x800401F3u; // CO_E_CLASSSTRING
}

uint32_t w32_CLSIDFromProgID(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) std::memset(p32(a[1]), 0, 16);
  if (!a[0] || !a[1]) return 0x80070057u;
  std::string prog = utf::ascii_lower(utf::utf16_to_utf8(static_cast<const char16_t*>(p32(a[0]))));
  if (prog == "jscript" || prog == "jscript.encode" || prog == "javascript" || prog == "ecmascript") {
    // CLSID_JScript {f414c260-6ac0-11cf-b6d1-00aa00bbbb58}
    const uint32_t clsid[4] = {0xf414c260u, 0x11cf6ac0u, 0xaa00d1b6u, 0x58bbbb00u};
    std::memcpy(p32(a[1]), clsid, 16);
    return 0;
  }
  URN_INFO("ole32", "CLSIDFromProgID(%s) -> CO_E_CLASSSTRING", prog.c_str());
  return 0x800401F3u;
}

uint32_t w32_CoGetClassObject(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = 0;
  return 0x80040154u; // REGDB_E_CLASSNOTREG
}

uint32_t w32_PropVariantClear(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::memset(p32(a[0]), 0, 16);
  return 0;
}

uint32_t w32_out0_notimpl(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  return 0x80004001u;
}
uint32_t w32_CreateItemMoniker(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0;
  return 0x80004001u;
}

// 32-bit oleaut32.dll BSTR / VARIANT / SAFEARRAY (low-4GB)
uint32_t w32_SysAllocStringLen(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t cch = a[1];
  uint32_t bytes = cch * 2u;
  auto* raw = static_cast<uint8_t*>(low32_malloc(4u + bytes + 2u));
  if (!raw) return 0;
  std::memcpy(raw, &bytes, 4);
  auto* str = reinterpret_cast<char16_t*>(raw + 4);
  if (a[0] && cch > 0) std::memcpy(str, p32(a[0]), bytes);
  else if (cch > 0) std::memset(str, 0, bytes);
  str[cch] = 0;
  return to32(str);
}

uint32_t w32_SysAllocString(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  uint32_t len = static_cast<uint32_t>(w16len(static_cast<LPCWSTR>(p32(a[0]))));
  uint32_t args[2] = {a[0], len};
  return w32_SysAllocStringLen(args, nullptr);
}

uint32_t w32_SysFreeString(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) low32_free(static_cast<uint8_t*>(p32(a[0])) - 4);
  return 0;
}

uint32_t w32_SysStringByteLen(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  uint32_t bytes = 0;
  std::memcpy(&bytes, static_cast<const uint8_t*>(p32(a[0])) - 4, 4);
  return bytes;
}

uint32_t w32_SysStringLen(const uint32_t* a, cpu::Guest32Regs*) {
  return w32_SysStringByteLen(a, nullptr) / 2u;
}

struct SAFEARRAY32 {
  uint16_t cDims;
  uint16_t fFeatures;
  uint32_t cbElements;
  uint32_t cLocks;
  uint32_t pvData32;
  struct { uint32_t cElements; int32_t lLbound; } rgsabound[1];
};

uint32_t w32_SafeArrayCreate(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t vt = a[0], cDims = a[1];
  if (cDims == 0 || !a[2]) return 0;
  size_t hdr = sizeof(SAFEARRAY32) + (cDims - 1) * 8;
  auto* sa = static_cast<SAFEARRAY32*>(low32_calloc(1, hdr));
  if (!sa) return 0;
  sa->cDims = static_cast<uint16_t>(cDims);
  sa->cbElements = (vt == 16 || vt == 17) ? 1 : (vt == 2 || vt == 11) ? 2 : (vt == 5 || vt == 20) ? 8 : (vt == 12) ? 16 : 4;
  auto* b = static_cast<const uint32_t*>(p32(a[2]));
  size_t total = 1;
  for (uint32_t i = 0; i < cDims; ++i) {
    sa->rgsabound[i].cElements = b[i * 2];
    sa->rgsabound[i].lLbound = static_cast<int32_t>(b[i * 2 + 1]);
    total *= b[i * 2];
  }
  sa->pvData32 = to32(low32_calloc(std::max<size_t>(1, total), sa->cbElements));
  return to32(sa);
}

uint32_t w32_SafeArrayDestroy(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* sa = static_cast<SAFEARRAY32*>(p32(a[0]));
  if (sa->pvData32) low32_free(p32(sa->pvData32));
  low32_free(sa);
  return 0;
}

uint32_t w32_SafeArrayAccessData(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0x80070057u;
  auto* sa = static_cast<SAFEARRAY32*>(p32(a[0]));
  ++sa->cLocks;
  *static_cast<uint32_t*>(p32(a[1])) = sa->pvData32;
  return 0;
}

uint32_t w32_SafeArrayUnaccessData(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0x80070057u;
  auto* sa = static_cast<SAFEARRAY32*>(p32(a[0]));
  if (sa->cLocks > 0) --sa->cLocks;
  return 0;
}

uint32_t w32_SafeArrayGetDim(const uint32_t* a, cpu::Guest32Regs*) {
  return a[0] ? static_cast<SAFEARRAY32*>(p32(a[0]))->cDims : 0u;
}

uint32_t w32_SafeArrayCreateVector(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t bound[2] = {a[2], a[1]}; // cElements, lLbound
  void* tmp = low32_malloc(8);
  if (!tmp) return 0;
  std::memcpy(tmp, bound, 8);
  uint32_t ca[3] = {a[0], 1u, to32(tmp)};
  uint32_t res = w32_SafeArrayCreate(ca, nullptr);
  low32_free(tmp);
  return res;
}

uint32_t w32_SafeArrayPutElement(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0x80070057u;
  auto* sa = static_cast<SAFEARRAY32*>(p32(a[0]));
  if (!sa->pvData32 || sa->cDims == 0) return 0x80070057u;
  const auto* indices = static_cast<const int32_t*>(p32(a[1]));
  size_t off = 0;
  for (int32_t d = static_cast<int32_t>(sa->cDims) - 1; d >= 0; --d) {
    const auto& b = sa->rgsabound[sa->cDims - 1 - d];
    int32_t idx = indices[d] - b.lLbound;
    if (idx < 0 || static_cast<uint32_t>(idx) >= b.cElements) return 0x8002000Bu;
    off = off * b.cElements + static_cast<uint32_t>(idx);
  }
  if (a[2]) {
    std::memcpy(static_cast<uint8_t*>(p32(sa->pvData32)) + off * sa->cbElements, p32(a[2]), sa->cbElements);
  }
  return 0;
}

uint32_t w32_VariantTimeToSystemTime(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0;
  double vt = 0.0;
  std::memcpy(&vt, &a[0], 8);
  using Fn = int32_t (URN_MS_ABI *)(double, void*);
  auto fn = reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("oleaut32.dll", "VariantTimeToSystemTime"));
  return fn ? static_cast<uint32_t>(fn(vt, p32(a[2]))) : 0u;
}

uint32_t w32_VariantInit(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) std::memset(p32(a[0]), 0, 16);
  return 0;
}

uint32_t w32_VariantClear(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0x80070057u;
  auto* v = static_cast<uint8_t*>(p32(a[0]));
  uint16_t vt = 0;
  std::memcpy(&vt, v, 2);
  uint32_t ptr32 = 0;
  std::memcpy(&ptr32, v + 8, 4);
  if (vt == 8 && ptr32) { uint32_t fa[1] = {ptr32}; w32_SysFreeString(fa, nullptr); }
  else if ((vt == 9 || vt == 13) && ptr32) {
    uint32_t vtbl = *static_cast<const uint32_t*>(p32(ptr32));
    if (vtbl) {
      uint32_t rel_fn = static_cast<const uint32_t*>(p32(vtbl))[2];
      if (rel_fn) { uint32_t ra[1] = {ptr32}; cpu::call_guest32(rel_fn, ra, 1); }
    }
  }
  else if ((vt & 0x2000u) && ptr32) { uint32_t fa[1] = {ptr32}; w32_SafeArrayDestroy(fa, nullptr); }
  std::memset(v, 0, 16);
  return 0;
}

uint32_t w32_VarCmp(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT VarCmp(LPVARIANT pvarLeft, LPVARIANT pvarRight, LCID lcid, ULONG dwFlags)
  // Returns VARCMP_LT=0, VARCMP_EQ=1, VARCMP_GT=2, VARCMP_NULL=3
  if (!a[0] || !a[1]) return 3;
  const auto* L = static_cast<const uint8_t*>(p32(a[0]));
  const auto* R = static_cast<const uint8_t*>(p32(a[1]));
  uint16_t vtL = 0, vtR = 0;
  std::memcpy(&vtL, L, 2); std::memcpy(&vtR, R, 2);
  if (vtL == 1 /*VT_NULL*/ || vtR == 1) return 3;
  if (vtL == 0 /*VT_EMPTY*/ && vtR == 0) return 1;
  if (vtL == 8 /*VT_BSTR*/ && vtR == 8) {
    uint32_t pL = 0, pR = 0;
    std::memcpy(&pL, L + 8, 4); std::memcpy(&pR, R + 8, 4);
    std::u16string_view sL = pL ? std::u16string_view(static_cast<LPCWSTR>(p32(pL)), w16len(static_cast<LPCWSTR>(p32(pL)))) : std::u16string_view{};
    std::u16string_view sR = pR ? std::u16string_view(static_cast<LPCWSTR>(p32(pR)), w16len(static_cast<LPCWSTR>(p32(pR)))) : std::u16string_view{};
    int cmp = sL.compare(sR);
    return (cmp < 0) ? 0u : (cmp > 0) ? 2u : 1u;
  }
  auto to_num = [](const uint8_t* v, uint16_t vt) -> double {
    switch (vt) {
      case 2:  { int16_t x = 0; std::memcpy(&x, v + 8, 2); return x; }
      case 3:  { int32_t x = 0; std::memcpy(&x, v + 8, 4); return x; }
      case 4:  { float   x = 0; std::memcpy(&x, v + 8, 4); return x; }
      case 5:  { double  x = 0; std::memcpy(&x, v + 8, 8); return x; }
      case 11: { int16_t x = 0; std::memcpy(&x, v + 8, 2); return x ? 1.0 : 0.0; }
      case 17: return v[8];
      case 18: { uint16_t x = 0; std::memcpy(&x, v + 8, 2); return x; }
      case 19: { uint32_t x = 0; std::memcpy(&x, v + 8, 4); return x; }
      case 20: { int64_t  x = 0; std::memcpy(&x, v + 8, 8); return static_cast<double>(x); }
      case 21: { uint64_t x = 0; std::memcpy(&x, v + 8, 8); return static_cast<double>(x); }
      default: return 0.0;
    }
  };
  double dL = to_num(L, vtL), dR = to_num(R, vtR);
  return (dL < dR) ? 0u : (dL > dR) ? 2u : 1u;
}

uint32_t w32_VariantCopy(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0x80070057u;
  if (a[0] == a[1]) return 0;
  w32_VariantClear(a, nullptr);
  const auto* src = static_cast<const uint8_t*>(p32(a[1]));
  auto* dst = static_cast<uint8_t*>(p32(a[0]));
  std::memcpy(dst, src, 16);
  uint16_t vt = 0;
  std::memcpy(&vt, src, 2);
  if (vt == 8 /*VT_BSTR*/) {
    uint32_t bstr = 0;
    std::memcpy(&bstr, src + 8, 4);
    if (bstr) {
      uint32_t len_a[1] = {bstr};
      uint32_t cch = w32_SysStringLen(len_a, nullptr);
      uint32_t alloc_a[2] = {bstr, cch};
      uint32_t copy_bstr = w32_SysAllocStringLen(alloc_a, nullptr);
      std::memcpy(dst + 8, &copy_bstr, 4);
    }
  }
  return 0;
}

uint32_t w32_VariantChangeType(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT VariantChangeType(VARIANTARG* pvargDest, const VARIANTARG* pvarSrc, USHORT wFlags, VARTYPE vt)
  if (!a[0] || !a[1]) return 0x80070057u;
  uint16_t dst_vt = static_cast<uint16_t>(a[3] & 0xFFFFu);
  uint8_t src_copy[16]{};
  std::memcpy(src_copy, p32(a[1]), 16);
  uint16_t src_vt = 0;
  std::memcpy(&src_vt, src_copy, 2);
  if (src_vt == dst_vt) {
    uint32_t cp[2] = {a[0], a[1]};
    return w32_VariantCopy(cp, nullptr);
  }
  double num = 0.0;
  std::u16string str_val;
  if (src_vt == 8 /*VT_BSTR*/) {
    uint32_t bstr = 0;
    std::memcpy(&bstr, src_copy + 8, 4);
    if (bstr) str_val.assign(static_cast<LPCWSTR>(p32(bstr)), w16len(static_cast<LPCWSTR>(p32(bstr))));
    num = std::strtod(utf::utf16_to_utf8(str_val).c_str(), nullptr);
  } else {
    switch (src_vt) {
      case 2:  { int16_t x = 0;  std::memcpy(&x, src_copy + 8, 2); num = x; break; }
      case 3:
      case 22: { int32_t x = 0;  std::memcpy(&x, src_copy + 8, 4); num = x; break; }
      case 4:  { float x = 0;    std::memcpy(&x, src_copy + 8, 4); num = x; break; }
      case 5:  { double x = 0;   std::memcpy(&x, src_copy + 8, 8); num = x; break; }
      case 11: { int16_t x = 0;  std::memcpy(&x, src_copy + 8, 2); num = x ? -1.0 : 0.0; break; }
      case 17: num = src_copy[8]; break;
      case 18: { uint16_t x = 0; std::memcpy(&x, src_copy + 8, 2); num = x; break; }
      case 19:
      case 23: { uint32_t x = 0; std::memcpy(&x, src_copy + 8, 4); num = x; break; }
      case 20: { int64_t x = 0;  std::memcpy(&x, src_copy + 8, 8); num = static_cast<double>(x); break; }
      case 21: { uint64_t x = 0; std::memcpy(&x, src_copy + 8, 8); num = static_cast<double>(x); break; }
      default: break;
    }
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), "%.15g", num);
    str_val = utf::utf8_to_utf16(buf);
  }
  w32_VariantClear(a, nullptr);
  auto* dst = static_cast<uint8_t*>(p32(a[0]));
  std::memcpy(dst, &dst_vt, 2);
  switch (dst_vt) {
    case 0: case 1: break;
    case 2:  { int16_t x = static_cast<int16_t>(num);   std::memcpy(dst + 8, &x, 2); break; }
    case 3:
    case 22: { int32_t x = static_cast<int32_t>(num);   std::memcpy(dst + 8, &x, 4); break; }
    case 4:  { float x = static_cast<float>(num);       std::memcpy(dst + 8, &x, 4); break; }
    case 5:  { double x = num;                          std::memcpy(dst + 8, &x, 8); break; }
    case 8:  {
      void* tmp = low32_malloc((str_val.size() + 1) * 2);
      if (tmp) std::memcpy(tmp, str_val.data(), str_val.size() * 2);
      uint32_t sa[2] = {to32(tmp), static_cast<uint32_t>(str_val.size())};
      uint32_t bstr = w32_SysAllocStringLen(sa, nullptr);
      low32_free(tmp);
      std::memcpy(dst + 8, &bstr, 4);
      break;
    }
    case 11: { int16_t x = (num != 0.0) ? -1 : 0;       std::memcpy(dst + 8, &x, 2); break; }
    case 17: dst[8] = static_cast<uint8_t>(num); break;
    case 18: { uint16_t x = static_cast<uint16_t>(num); std::memcpy(dst + 8, &x, 2); break; }
    case 19:
    case 23: { uint32_t x = static_cast<uint32_t>(num); std::memcpy(dst + 8, &x, 4); break; }
    case 20: { int64_t x = static_cast<int64_t>(num);   std::memcpy(dst + 8, &x, 8); break; }
    case 21: { uint64_t x = static_cast<uint64_t>(num); std::memcpy(dst + 8, &x, 8); break; }
    default: return 0x80020005u; // DISP_E_TYPEMISMATCH
  }
  return 0;
}

uint32_t w32_VariantChangeTypeEx(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t va[4] = {a[0], a[1], a[3], a[4]};
  return w32_VariantChangeType(va, r);
}

uint32_t w32_SysReAllocStringLen(const uint32_t* a, cpu::Guest32Regs* r) {
  if (!a[0]) return 0;
  uint32_t old = *static_cast<uint32_t*>(p32(a[0]));
  uint32_t na[2] = {a[1], a[2]};
  uint32_t nb = w32_SysAllocStringLen(na, r);
  if (old) { uint32_t fa[1] = {old}; w32_SysFreeString(fa, r); }
  *static_cast<uint32_t*>(p32(a[0])) = nb;
  return nb ? 1u : 0u;
}

uint32_t w32_SafeArrayGetLBound(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[2]) return 0x80070057u;
  auto* sa = static_cast<SAFEARRAY32*>(p32(a[0]));
  uint32_t dim = (a[1] > 0 && a[1] <= sa->cDims) ? (a[1] - 1) : 0;
  *static_cast<int32_t*>(p32(a[2])) = sa->rgsabound[dim].lLbound;
  return 0;
}
uint32_t w32_SafeArrayGetUBound(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[2]) return 0x80070057u;
  auto* sa = static_cast<SAFEARRAY32*>(p32(a[0]));
  uint32_t dim = (a[1] > 0 && a[1] <= sa->cDims) ? (a[1] - 1) : 0;
  *static_cast<int32_t*>(p32(a[2])) = sa->rgsabound[dim].lLbound + static_cast<int32_t>(sa->rgsabound[dim].cElements) - 1;
  return 0;
}
uint32_t w32_SafeArrayPtrOfIndex(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1] || !a[2]) return 0x80070057u;
  auto* sa = static_cast<SAFEARRAY32*>(p32(a[0]));
  int32_t idx = *static_cast<const int32_t*>(p32(a[1])) - sa->rgsabound[0].lLbound;
  *static_cast<uint32_t*>(p32(a[2])) = sa->pvData32 + static_cast<uint32_t>(std::max(0, idx)) * sa->cbElements;
  return 0;
}
uint32_t w32_GetErrorInfo(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  return 1; // S_FALSE
}

uint32_t w32_CoLoadLibrary(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = HMODULE (URN_MS_ABI *)(LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "LoadLibraryW"));
  return (fn && a[0]) ? to32(fn(static_cast<LPCWSTR>(p32(a[0])))) : 0u;
}

// ---------------------------------------------------------------------------
// Real FFmpeg-backed COM IPicture (oleaut32!OleLoadPicture / ord_418)
// Used by HSP3 (`picload`) and VB/Win32 apps to decode JPEG/PNG/GIF/BMP streams.
// ---------------------------------------------------------------------------
struct OlePicture32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  int32_t  w = 0;
  int32_t  h = 0;
  uint32_t hbm = 0;
  std::vector<uint8_t> bgra; // top-down w * h * 4
};

uint32_t ipic_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  auto* pic = static_cast<OlePicture32*>(p32(a[0]));
  pic->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t ipic_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<OlePicture32*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t ipic_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* pic = static_cast<OlePicture32*>(p32(a[0]));
  uint32_t r = pic->refs.fetch_sub(1) - 1;
  if (r == 0) {
    if (pic->hbm) gdi32_impl::gdi_delete_object_core(pic->hbm);
    pic->~OlePicture32();
    low32_free(pic);
  }
  return r;
}
uint32_t ipic_get_Handle(const uint32_t* a, cpu::Guest32Regs*) {
  auto* pic = static_cast<OlePicture32*>(p32(a[0]));
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = pic->hbm;
  return 0;
}
uint32_t ipic_get_hPal(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  return 0;
}
uint32_t ipic_get_Type(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<int16_t*>(p32(a[1])) = 1; // PICTYPE_BITMAP
  return 0;
}
uint32_t ipic_get_Width(const uint32_t* a, cpu::Guest32Regs*) {
  auto* pic = static_cast<OlePicture32*>(p32(a[0]));
  // HIMETRIC at 96 DPI: MulDiv(px, 2540, 96)
  if (a[1]) *static_cast<int32_t*>(p32(a[1])) = static_cast<int32_t>((static_cast<int64_t>(pic->w) * 2540 + 48) / 96);
  return 0;
}
uint32_t ipic_get_Height(const uint32_t* a, cpu::Guest32Regs*) {
  auto* pic = static_cast<OlePicture32*>(p32(a[0]));
  if (a[1]) *static_cast<int32_t*>(p32(a[1])) = static_cast<int32_t>((static_cast<int64_t>(pic->h) * 2540 + 48) / 96);
  return 0;
}
uint32_t ipic_Render(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT Render(HDC hdc, long x, long y, long cx, long cy, OLE_XPOS_HIMETRIC xSrc, OLE_YPOS_HIMETRIC ySrc,
  //                OLE_XSIZE_HIMETRIC cxSrc, OLE_YSIZE_HIMETRIC cySrc, LPCRECT prcWBounds)
  auto* pic = static_cast<OlePicture32*>(p32(a[0]));
  if (!pic || pic->bgra.empty() || pic->w <= 0 || pic->h <= 0) return 0;
  uint32_t hdc = a[1];
  int32_t dx = static_cast<int32_t>(a[2]);
  int32_t dy = static_cast<int32_t>(a[3]);
  int32_t dw = static_cast<int32_t>(a[4]);
  int32_t dh = static_cast<int32_t>(a[5]);
  if (dw == 0 || dh == 0) return 0;

  std::lock_guard<std::mutex> glock(gdi32_impl::gdi_mutex());
  auto* dc = gdi32_impl::find_gdi_dc_locked(hdc);
  if (!dc || !dc->selected_bmp) return 0;
  auto* bo = gdi32_impl::find_gdi_obj_locked(dc->selected_bmp);
  if (!bo || bo->kind != gdi32_impl::GdiObjKind::Bitmap || !bo->bmp.bits) return 0;
  const auto& dst = bo->bmp;
  int32_t abs_dw = std::abs(dw), abs_dh = std::abs(dh);
  for (int32_t py = 0; py < abs_dh; ++py) {
    int32_t ty = dy + py;
    if (ty < 0 || ty >= dst.height) continue;
    int32_t sy = static_cast<int32_t>((static_cast<int64_t>(py) * pic->h) / abs_dh);
    sy = std::clamp(sy, 0, pic->h - 1);
    int32_t dst_row_idx = dst.bottom_up ? (dst.height - 1 - ty) : ty;
    uint8_t* drow = dst.bits + static_cast<size_t>(dst_row_idx) * dst.stride;
    const uint8_t* srow = pic->bgra.data() + static_cast<size_t>(sy) * pic->w * 4;
    for (int32_t px = 0; px < abs_dw; ++px) {
      int32_t tx = dx + px;
      if (tx < 0 || tx >= dst.width) continue;
      int32_t sx = static_cast<int32_t>((static_cast<int64_t>(px) * pic->w) / abs_dw);
      sx = std::clamp(sx, 0, pic->w - 1);
      const uint8_t* sp = srow + sx * 4;
      if (dst.bpp == 32) {
        std::memcpy(drow + tx * 4, sp, 4);
      } else if (dst.bpp == 24) {
        drow[tx * 3 + 0] = sp[0];
        drow[tx * 3 + 1] = sp[1];
        drow[tx * 3 + 2] = sp[2];
      }
    }
  }
  return 0;
}
uint32_t ipic_SelectPicture(const uint32_t* a, cpu::Guest32Regs*) {
  auto* pic = static_cast<OlePicture32*>(p32(a[0]));
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = a[1];
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = pic->hbm;
  return 0;
}
uint32_t ipic_get_Zero(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  return 0;
}

uint32_t get_ipicture_vtbl32() {
  static uint32_t s_vt = 0;
  if (s_vt) return s_vt;
  auto* v = static_cast<uint32_t*>(low32_calloc(17, sizeof(uint32_t)));
  auto set_slot = [&](int slot, uint32_t nargs, Custom32Fn fn) {
    std::string nm = "__ipic_s" + std::to_string(slot);
    reg32_custom("oleaut32.dll", nm, nargs, fn);
    v[slot] = to32(resolve_wow32_import("oleaut32.dll", nm, 0, false, true));
  };
  set_slot(0,  3, ipic_QI);
  set_slot(1,  1, ipic_AddRef);
  set_slot(2,  1, ipic_Release);
  set_slot(3,  2, ipic_get_Handle);
  set_slot(4,  2, ipic_get_hPal);
  set_slot(5,  2, ipic_get_Type);
  set_slot(6,  2, ipic_get_Width);
  set_slot(7,  2, ipic_get_Height);
  set_slot(8, 11, ipic_Render);
  set_slot(9,  2, w32_ole_ok0);
  set_slot(10, 2, ipic_get_Zero);
  set_slot(11, 4, ipic_SelectPicture);
  set_slot(12, 2, ipic_get_Zero);
  set_slot(13, 2, w32_ole_ok0);
  set_slot(14, 1, w32_ole_ok0);
  set_slot(15, 4, w32_ole_notimpl);
  set_slot(16, 2, ipic_get_Zero);
  s_vt = to32(v);
  return s_vt;
}

uint32_t w32_OleLoadPicture(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT OleLoadPicture(LPSTREAM lpstream, LONG lSize, BOOL fRunmode, REFIID riid, LPVOID* lplpvObj)
  if (!a[4]) return 0x80004003u;
  *static_cast<uint32_t*>(p32(a[4])) = 0;
  uint32_t stm = a[0];
  if (!stm) return 0x80070057u;
  uint32_t want_sz = a[1];

  // Read bytes from guest COM IStream (slot 3 = Read)
  uint32_t vtbl = *static_cast<uint32_t*>(p32(stm));
  uint32_t read_fn = static_cast<uint32_t*>(p32(vtbl))[3];
  std::vector<uint8_t> raw;
  void* chunk = low32_malloc(32768);
  auto* got = static_cast<uint32_t*>(low32_calloc(1, 4));
  while (chunk && got) {
    uint32_t req = 32768u;
    if (want_sz > 0) {
      if (raw.size() >= want_sz) break;
      req = std::min<uint32_t>(req, static_cast<uint32_t>(want_sz - raw.size()));
    }
    *got = 0;
    uint32_t rargs[4] = {stm, to32(chunk), req, to32(got)};
    cpu::backend().call_guest32(read_fn, rargs, 4);
    if (*got == 0) break;
    const auto* p = static_cast<const uint8_t*>(chunk);
    raw.insert(raw.end(), p, p + *got);
    if (*got < req || raw.size() > 64 * 1024 * 1024) break;
  }
  low32_free(got);
  low32_free(chunk);
  if (raw.empty()) return 0x800A01E1u; // CTL_E_INVALIDPICTURE

  // Decode via FFmpeg into BGRA32
  struct MemBuf { const uint8_t* ptr; size_t size; size_t pos; };
  MemBuf mb{raw.data(), raw.size(), 0};
  auto* av_buf = static_cast<uint8_t*>(av_malloc(32768));
  if (!av_buf) return 0x8007000Eu;
  AVIOContext* avio = avio_alloc_context(av_buf, 32768, 0, &mb,
    [](void* opq, uint8_t* dst, int sz) -> int {
      auto* m = static_cast<MemBuf*>(opq);
      if (m->pos >= m->size) return AVERROR_EOF;
      size_t n = std::min<size_t>(static_cast<size_t>(sz), m->size - m->pos);
      std::memcpy(dst, m->ptr + m->pos, n);
      m->pos += n;
      return static_cast<int>(n);
    }, nullptr,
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
    avformat_free_context(fmt); av_free(avio->buffer); avio_context_free(&avio);
    return 0x800A01E1u;
  }
  avformat_find_stream_info(fmt, nullptr);
  int vidx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  if (vidx < 0) { avformat_close_input(&fmt); avio_context_free(&avio); return 0x800A01E1u; }
  const AVCodec* codec = avcodec_find_decoder(fmt->streams[vidx]->codecpar->codec_id);
  AVCodecContext* cc = codec ? avcodec_alloc_context3(codec) : nullptr;
  if (!cc || avcodec_parameters_to_context(cc, fmt->streams[vidx]->codecpar) < 0 || avcodec_open2(cc, codec, nullptr) < 0) {
    if (cc) avcodec_free_context(&cc);
    avformat_close_input(&fmt); avio_context_free(&avio);
    return 0x800A01E1u;
  }
  AVPacket* pkt = av_packet_alloc();
  AVFrame* frm = av_frame_alloc();
  bool decoded = false;
  while (av_read_frame(fmt, pkt) >= 0) {
    if (pkt->stream_index == vidx && avcodec_send_packet(cc, pkt) >= 0 && avcodec_receive_frame(cc, frm) >= 0) {
      decoded = true; av_packet_unref(pkt); break;
    }
    av_packet_unref(pkt);
  }
  if (!decoded) { avcodec_send_packet(cc, nullptr); decoded = (avcodec_receive_frame(cc, frm) >= 0); }

  uint32_t hr = 0x800A01E1u;
  if (decoded && frm->width > 0 && frm->height > 0) {
    auto* pic = new (low32_calloc(1, sizeof(OlePicture32))) OlePicture32();
    pic->vtbl32 = get_ipicture_vtbl32();
    pic->w = frm->width;
    pic->h = frm->height;
    pic->bgra.resize(static_cast<size_t>(pic->w) * pic->h * 4);
    SwsContext* sws = sws_getContext(pic->w, pic->h, static_cast<AVPixelFormat>(frm->format),
                                     pic->w, pic->h, AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
    uint8_t* dst_s[4] = {pic->bgra.data(), nullptr, nullptr, nullptr};
    int dst_l[4] = {pic->w * 4, 0, 0, 0};
    sws_scale(sws, frm->data, frm->linesize, 0, pic->h, dst_s, dst_l);
    sws_freeContext(sws);

    // Also create a real GDI DIB HBITMAP for callers using IPicture::get_Handle
    uint32_t bmi[10]{};
    bmi[0] = 40; bmi[1] = static_cast<uint32_t>(pic->w); bmi[2] = static_cast<uint32_t>(-pic->h);
    bmi[3] = (32u << 16) | 1u;
    uint8_t* dib_bits = nullptr;
    pic->hbm = gdi32_impl::gdi_create_dib_section_core(bmi, &dib_bits);
    if (dib_bits) std::memcpy(dib_bits, pic->bgra.data(), pic->bgra.size());

    *static_cast<uint32_t*>(p32(a[4])) = to32(pic);
    hr = 0;
  }
  av_frame_free(&frm); av_packet_free(&pkt);
  avcodec_free_context(&cc); avformat_close_input(&fmt); avio_context_free(&avio);
  return hr;
}

uint32_t w32_CoCreateInstance(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = 0;
  if (a[0]) {
    const auto* g = static_cast<const uint32_t*>(p32(a[0]));
    if (g[0] == 0xe436ebb3u && (g[1] & 0xFFFFu) == 0x524fu) {
      return create_dshow_filter_graph32(a[3], a[4]);
    }
    if (g[0] == 0xb87beb7bu || g[0] == 0x51b4abf3u || g[0] == 0xfa10746cu ||
        g[0] == 0x6bc1cffaU || g[0] == 0x70e102b0u || g[0] == 0x79376820u || g[0] == 0xe30629d1u ||
        g[0] == 0x336475d0u || g[0] == 0xfeb50740u || g[0] == 0x4a2286e0u ||
        g[0] == 0x94297043u || g[0] == 0xc1f400a4u || g[0] == 0xc1f400a0u) {
      return create_dshow_renderer_filter32(g[0], a[3], a[4]);
    }
    if (g[0] == 0x3C305196u || g[0] == 0xD7B70EE0u) {
      return create_ddraw7_instance32(a[4]);
    }
    if (g[0] == 0x3901CC3Fu || g[0] == 0x47D4D946u) {
      return create_dsound_instance32(a[4]);
    }
    if (g[0] == 0x5A508685u || g[0] == 0xDB05EA35u || g[0] == 0x3EDA9B49u || g[0] == 0x4C5E637Au) {
      return audio::create_xaudio27_instance32(a[4]);
    }
    // CLSID_AudioReverb (XAudio2 2.7/2.8/2.9): {C2633B16-...}, {6F6EA3A9-...}, {F4769300-...}
    if (g[0] == 0xC2633B16u || g[0] == 0x6F6EA3A9u || g[0] == 0xF4769300u) {
      return audio::create_xaudio27_fx32(true, a[4]);
    }
    // CLSID_AudioVolumeMeter (XAudio2 2.7): {CAC1105F-...}, {4FC3B166-...}
    if (g[0] == 0xCAC1105Fu || g[0] == 0x4FC3B166u) {
      return audio::create_xaudio27_fx32(false, a[4]);
    }
    if (g[0] == 0xF414C260u) {
      return create_jscript_instance32(a[3], a[4]);
    }
    if (g[0] == 0xCACAF262u || g[0] == 0x317D06E8u) {
      return create_wic_factory32(a[4]);
    }
    // CLSID_MMDeviceEnumerator = {BCDE0395-E52F-467C-8E3D-C4579291692E}
    if (g[0] == 0xBCDE0395u) {
      return audio::create_wasapi_enumerator32(a[4]);
    }
    URN_INFO("ole32", "CoCreateInstance(32) CLSID={%08x-%04x-%04x-...} -> REGDB_E_CLASSNOTREG",
             g[0], g[1] & 0xFFFFu, g[1] >> 16);
  }
  return 0x80040154u;
}
uint32_t w32_CoGetContextToken(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) *static_cast<uint32_t*>(p32(a[0])) = 0x00C07001u;
  return 0;
}
uint32_t w32_CoTaskMemAlloc(const uint32_t* a, cpu::Guest32Regs*) { return to32(low32_malloc(a[0])); }
uint32_t w32_CoTaskMemFree(const uint32_t* a, cpu::Guest32Regs*)  { low32_free(p32(a[0])); return 0; }

} // namespace

void register_wow32_ole() {
  reg32_custom("ole32.dll", "CoTaskMemAlloc",        1, w32_CoTaskMemAlloc);
  reg32_custom("ole32.dll", "CoTaskMemFree",         1, w32_CoTaskMemFree);
  reg32_custom("ole32.dll", "CoTaskMemRealloc",      2, w32_CoTaskMemRealloc);
  reg32_custom("ole32.dll", "CoCreateInstance",      5, w32_CoCreateInstance);
  reg32_custom("ole32.dll", "CoGetContextToken",     1, w32_CoGetContextToken);
  reg32_fwd("ole32.dll",    "CoGetApartmentType",    2);
  reg32_fwd("ole32.dll",    "CoCreateGuid",          1);
  reg32_fwd("ole32.dll",    "IsEqualGUID",           2);
  reg32_custom("ole32.dll", "CreateStreamOnHGlobal", 3, w32_CreateStreamOnHGlobal);
  reg32_custom("ole32.dll", "GetHGlobalFromStream",  2, w32_GetHGlobalFromStream);
  reg32_custom("ole32.dll", "OleLockRunning",        3, w32_ole_ok0);
  reg32_custom("ole32.dll", "CoFreeUnusedLibraries", 0, w32_ole_ok0);
  reg32_custom("ole32.dll", "CoGetClassObject",      5, w32_CoGetClassObject);
  reg32_custom("ole32.dll", "CoSetProxyBlanket",     8, w32_ole_ok0);
  reg32_custom("ole32.dll", "StringFromGUID2",       3, w32_StringFromGUID2);
  reg32_custom("ole32.dll", "CLSIDFromString",       2, w32_CLSIDFromString);
  reg32_custom("ole32.dll", "CLSIDFromProgID",       2, w32_CLSIDFromProgID);
  reg32_custom("ole32.dll", "PropVariantClear",      1, w32_PropVariantClear);
  reg32_custom("ole32.dll", "CreateItemMoniker",     3, w32_CreateItemMoniker);
  reg32_custom("ole32.dll", "GetRunningObjectTable", 2, w32_out0_notimpl);
  reg32_custom("ole32.dll", "CoLoadLibrary",         2, w32_CoLoadLibrary);
  reg32_custom("ole32.dll", "CoFreeLibrary",         1, w32_ole_ok0);

  reg32_custom("combase.dll", "CoTaskMemAlloc",      1, w32_CoTaskMemAlloc);
  reg32_custom("combase.dll", "CoTaskMemFree",       1, w32_CoTaskMemFree);
  reg32_custom("combase.dll", "CoGetContextToken",   1, w32_CoGetContextToken);
  reg32_fwd("combase.dll",    "CoInitializeEx",      2);
  reg32_fwd("combase.dll",    "CoUninitialize",      0);
  reg32_fwd("combase.dll",    "CoGetApartmentType",  2);
  reg32_fwd("combase.dll",    "RoInitialize",        1);
  reg32_fwd("combase.dll",    "RoUninitialize",      0);

  auto reg_oa32 = [](const char* nm, const char* ord, uint32_t n, Custom32Fn f) {
    reg32_custom("oleaut32.dll", nm,  n, f);
    reg32_custom("oleaut32.dll", ord, n, f);
  };
  reg_oa32("SysAllocString",        "ord_2",   1, w32_SysAllocString);
  reg_oa32("SysAllocStringLen",     "ord_4",   2, w32_SysAllocStringLen);
  reg_oa32("SysReAllocStringLen",   "ord_5",   3, w32_SysReAllocStringLen);
  reg_oa32("SysFreeString",         "ord_6",   1, w32_SysFreeString);
  reg_oa32("SysStringLen",          "ord_7",   1, w32_SysStringLen);
  reg_oa32("VariantInit",           "ord_8",   1, w32_VariantInit);
  reg_oa32("VariantClear",          "ord_9",   1, w32_VariantClear);
  reg_oa32("VariantCopy",           "ord_10",  2, w32_VariantCopy);
  reg_oa32("VariantCopyInd",        "ord_11",  2, w32_VariantCopy);
  reg_oa32("VariantChangeType",     "ord_12",  4, w32_VariantChangeType);
  reg_oa32("VariantChangeTypeEx",   "ord_147", 5, w32_VariantChangeTypeEx);
  reg_oa32("SafeArrayCreate",       "ord_15",  3, w32_SafeArrayCreate);
  reg_oa32("SafeArrayDestroy",      "ord_16",  1, w32_SafeArrayDestroy);
  reg_oa32("SafeArrayGetDim",       "ord_17",  1, w32_SafeArrayGetDim);
  reg_oa32("SafeArrayGetUBound",    "ord_19",  3, w32_SafeArrayGetUBound);
  reg_oa32("SafeArrayGetLBound",    "ord_20",  3, w32_SafeArrayGetLBound);
  reg_oa32("SafeArrayAccessData",   "ord_23",  2, w32_SafeArrayAccessData);
  reg_oa32("SafeArrayUnaccessData", "ord_24",  1, w32_SafeArrayUnaccessData);
  reg_oa32("SafeArrayPutElement",   "ord_26",  3, w32_SafeArrayPutElement);
  reg_oa32("SafeArrayPtrOfIndex",   "ord_148", 3, w32_SafeArrayPtrOfIndex);
  reg_oa32("GetErrorInfo",          "ord_200", 2, w32_GetErrorInfo);
  reg_oa32("SysStringByteLen",      "ord_149", 1, w32_SysStringByteLen);
  reg_oa32("LoadTypeLib",           "ord_161", 2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t { return load_typelib32(a[0], a[1]); });
  reg_oa32("LoadRegTypeLib",        "ord_162", 5, w32_ole_notimpl);
  reg_oa32("VarCmp",                "ord_176", 4, w32_VarCmp);
  reg_oa32("VariantTimeToSystemTime","ord_185",3, w32_VariantTimeToSystemTime);
  reg_oa32("SafeArrayCreateVector", "ord_411", 3, w32_SafeArrayCreateVector);
  reg_oa32("OleLoadPicture",        "ord_418", 5, w32_OleLoadPicture);

}

} // namespace urn::win32
