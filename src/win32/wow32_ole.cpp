#include "win32/wow32_bridge.hpp"
#include "win32/lowmem32.hpp"
#include "common/log.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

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

} // namespace

void register_wow32_ole() {
  reg32_custom("ole32.dll", "CreateStreamOnHGlobal", 3, w32_CreateStreamOnHGlobal);
  reg32_custom("ole32.dll", "GetHGlobalFromStream",  2, w32_GetHGlobalFromStream);
}

} // namespace urn::win32
