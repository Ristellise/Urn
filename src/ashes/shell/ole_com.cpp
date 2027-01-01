#include "runtime/win32_types.hpp"
#include "runtime/lowmem32.hpp"
#include "cpu/exec_backend.hpp"
#include "runtime/runtime.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

namespace urn::win32 {

namespace {

struct GUID_W {
  uint32_t d1;
  uint16_t d2, d3;
  uint8_t  d4[8];
};

// ---------------------------------------------------------------------------
// 64-bit ole32.dll (4 missing)
// ---------------------------------------------------------------------------
URN_MS_ABI int32_t ole_StringFromGUID2(const GUID_W* g, LPWSTR out, int32_t cch) {
  if (!g || !out || cch < 39) return 0;
  char buf[64];
  std::snprintf(buf, sizeof(buf),
                "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                g->d1, g->d2, g->d3,
                g->d4[0], g->d4[1], g->d4[2], g->d4[3],
                g->d4[4], g->d4[5], g->d4[6], g->d4[7]);
  std::u16string w = utf::utf8_to_utf16(buf);
  std::memcpy(out, w.data(), (w.size() + 1) * sizeof(char16_t));
  return static_cast<int32_t>(w.size() + 1);
}

struct PROPVARIANT64 {
  uint16_t vt;
  uint16_t r1, r2, r3;
  uint64_t val1;
  uint64_t val2;
};

URN_MS_ABI int32_t ole_PropVariantCopy(PROPVARIANT64* dst, const PROPVARIANT64* src) {
  if (!dst || !src) return static_cast<int32_t>(0x80070057u);
  *dst = *src;
  if (src->vt == 31 /*VT_LPWSTR*/ && src->val1) {
    auto* ws = reinterpret_cast<LPCWSTR>(static_cast<uintptr_t>(src->val1));
    size_t n = (w16len(ws) + 1) * sizeof(char16_t);
    void* cp = std::malloc(n);
    if (cp) std::memcpy(cp, ws, n);
    dst->val1 = reinterpret_cast<uintptr_t>(cp);
  } else if (src->vt == 30 /*VT_LPSTR*/ && src->val1) {
    auto* cs = reinterpret_cast<const char*>(static_cast<uintptr_t>(src->val1));
    size_t n = std::strlen(cs) + 1;
    void* cp = std::malloc(n);
    if (cp) std::memcpy(cp, cs, n);
    dst->val1 = reinterpret_cast<uintptr_t>(cp);
  }
  return 0;
}

URN_MS_ABI int32_t ole_CoSetProxyBlanket(void*, DWORD, DWORD, LPCWSTR, DWORD, DWORD, void*, DWORD) {
  return 0; // S_OK
}

struct FreeThreadedMarshaler64 {
  void** vtbl;
  std::atomic<uint32_t> refs{1};
};
URN_MS_ABI int32_t ftm_QI(FreeThreadedMarshaler64* self, const void*, void** ppv) {
  if (!ppv) return static_cast<int32_t>(0x80004003u);
  self->refs.fetch_add(1);
  *ppv = self;
  return 0;
}
URN_MS_ABI uint32_t ftm_AddRef(FreeThreadedMarshaler64* self) { return self->refs.fetch_add(1) + 1; }
URN_MS_ABI uint32_t ftm_Release(FreeThreadedMarshaler64* self) {
  uint32_t r = self->refs.fetch_sub(1) - 1;
  if (r == 0) delete self;
  return r;
}
URN_MS_ABI int32_t ftm_NotImpl(FreeThreadedMarshaler64*) { return static_cast<int32_t>(0x80004001u); }

URN_MS_ABI int32_t ole_CoCreateFreeThreadedMarshaler(void*, void** ppunk) {
  if (!ppunk) return static_cast<int32_t>(0x80004003u);
  static void* s_noop = ::urn::cpu::wrap_com64_slot(&ftm_NotImpl);
  static void* s_vtbl[9] = {
    ::urn::cpu::wrap_com64_slot(&ftm_QI),
    ::urn::cpu::wrap_com64_slot(&ftm_AddRef),
    ::urn::cpu::wrap_com64_slot(&ftm_Release),
    s_noop, s_noop, s_noop, s_noop, s_noop, s_noop,
  };
  *ppunk = new FreeThreadedMarshaler64{s_vtbl};
  return 0;
}

// ---------------------------------------------------------------------------
// 64-bit oleaut32.dll BSTR / VARIANT / SAFEARRAY (15 ordinals + named exports)
// ---------------------------------------------------------------------------
// Real Windows BSTR layout: [uint32_t byte_len][char16_t chars...][0x0000]
URN_MS_ABI char16_t* oa_SysAllocStringLen(const char16_t* src, uint32_t cch) {
  uint32_t bytes = cch * 2u;
  auto* raw = static_cast<uint8_t*>(std::malloc(4u + bytes + 2u));
  if (!raw) return nullptr;
  std::memcpy(raw, &bytes, 4);
  auto* str = reinterpret_cast<char16_t*>(raw + 4);
  if (src && cch > 0) std::memcpy(str, src, bytes);
  else if (cch > 0) std::memset(str, 0, bytes);
  str[cch] = 0;
  return str;
}

URN_MS_ABI char16_t* oa_SysAllocString(const char16_t* src) {
  if (!src) return nullptr;
  return oa_SysAllocStringLen(src, static_cast<uint32_t>(w16len(src)));
}

URN_MS_ABI void oa_SysFreeString(char16_t* bstr) {
  if (!bstr) return;
  std::free(reinterpret_cast<uint8_t*>(bstr) - 4);
}

URN_MS_ABI uint32_t oa_SysStringLen(const char16_t* bstr) {
  if (!bstr) return 0;
  uint32_t bytes = 0;
  std::memcpy(&bytes, reinterpret_cast<const uint8_t*>(bstr) - 4, 4);
  return bytes / 2u;
}

struct VARIANT64 {
  uint16_t vt;
  uint16_t r1, r2, r3;
  uint64_t data1;
  uint64_t data2;
};

struct SAFEARRAYBOUND_W {
  uint32_t cElements;
  int32_t  lLbound;
};

struct SAFEARRAY64 {
  uint16_t cDims;
  uint16_t fFeatures;
  uint32_t cbElements;
  uint32_t cLocks;
  uint32_t pad;
  void*    pvData;
  SAFEARRAYBOUND_W rgsabound[1];
};

static uint32_t vt_elem_size(uint16_t vt) {
  switch (vt) {
    case 16: case 17: return 1;
    case 2: case 11: case 18: return 2;
    case 3: case 4: case 10: case 19: case 22: case 23: return 4;
    case 5: case 6: case 7: case 8: case 9: case 13: case 20: case 21: return 8;
    case 12: return sizeof(VARIANT64);
    default: return 8;
  }
}

URN_MS_ABI void oa_VariantInit(VARIANT64* v) {
  if (v) std::memset(v, 0, sizeof(*v));
}

URN_MS_ABI int32_t oa_SafeArrayDestroy(SAFEARRAY64* sa) {
  if (!sa) return 0;
  if (sa->pvData) std::free(sa->pvData);
  std::free(reinterpret_cast<uint8_t*>(sa) - 4); // stored vt prefix
  return 0;
}

URN_MS_ABI int32_t oa_VariantClear(VARIANT64* v) {
  if (!v) return static_cast<int32_t>(0x80070057u);
  if (v->vt == 8 /*VT_BSTR*/ && v->data1) {
    oa_SysFreeString(reinterpret_cast<char16_t*>(static_cast<uintptr_t>(v->data1)));
  } else if ((v->vt & 0x2000u /*VT_ARRAY*/) && v->data1) {
    oa_SafeArrayDestroy(reinterpret_cast<SAFEARRAY64*>(static_cast<uintptr_t>(v->data1)));
  }
  std::memset(v, 0, sizeof(*v));
  return 0;
}

URN_MS_ABI int32_t oa_VariantChangeType(VARIANT64* dst, const VARIANT64* src, uint16_t, uint16_t vt) {
  if (!dst || !src) return static_cast<int32_t>(0x80070057u);
  if (src->vt == vt) {
    if (dst != src) {
      *dst = *src;
      if (vt == 8 /*VT_BSTR*/ && src->data1) {
        auto* bs = reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(src->data1));
        dst->data1 = reinterpret_cast<uintptr_t>(oa_SysAllocStringLen(bs, oa_SysStringLen(bs)));
      }
    }
    return 0;
  }
  double num = 0.0;
  if (src->vt == 3 /*VT_I4*/) num = static_cast<double>(static_cast<int32_t>(src->data1));
  else if (src->vt == 5 /*VT_R8*/) std::memcpy(&num, &src->data1, 8);
  else if (src->vt == 11 /*VT_BOOL*/) num = (src->data1 & 0xFFFFu) ? 1.0 : 0.0;
  else if (src->vt == 8 /*VT_BSTR*/ && src->data1) {
    auto* ws = reinterpret_cast<LPCWSTR>(static_cast<uintptr_t>(src->data1));
    num = std::strtod(utf::wstr_to_utf8(ws).c_str(), nullptr);
  }
  std::memset(dst, 0, sizeof(*dst));
  dst->vt = vt;
  if (vt == 3) dst->data1 = static_cast<uint32_t>(static_cast<int32_t>(num));
  else if (vt == 5) std::memcpy(&dst->data1, &num, 8);
  else if (vt == 11) dst->data1 = (num != 0.0) ? 0xFFFFu : 0u;
  else if (vt == 8) {
    char tmp[64];
    std::snprintf(tmp, sizeof(tmp), "%g", num);
    std::u16string w = utf::utf8_to_utf16(tmp);
    dst->data1 = reinterpret_cast<uintptr_t>(oa_SysAllocString(w.c_str()));
  }
  return 0;
}

URN_MS_ABI SAFEARRAY64* oa_SafeArrayCreate(uint16_t vt, uint32_t cDims, const SAFEARRAYBOUND_W* bounds) {
  if (cDims == 0 || !bounds) return nullptr;
  size_t hdr_sz = sizeof(SAFEARRAY64) + (cDims - 1) * sizeof(SAFEARRAYBOUND_W);
  auto* raw = static_cast<uint8_t*>(std::calloc(1, 4 + hdr_sz));
  if (!raw) return nullptr;
  uint32_t vt32 = vt;
  std::memcpy(raw, &vt32, 4);
  auto* sa = reinterpret_cast<SAFEARRAY64*>(raw + 4);
  sa->cDims = static_cast<uint16_t>(cDims);
  sa->fFeatures = 0x0080u; // FADF_HAVEVARTYPE
  sa->cbElements = vt_elem_size(vt);
  size_t total = 1;
  for (uint32_t i = 0; i < cDims; ++i) {
    sa->rgsabound[i] = bounds[i];
    total *= bounds[i].cElements;
  }
  sa->pvData = std::calloc(std::max<size_t>(1, total), sa->cbElements);
  return sa;
}

URN_MS_ABI SAFEARRAY64* oa_SafeArrayCreateVector(uint16_t vt, int32_t lLbound, uint32_t cElements) {
  SAFEARRAYBOUND_W b{cElements, lLbound};
  return oa_SafeArrayCreate(vt, 1, &b);
}

URN_MS_ABI int32_t oa_SafeArrayPutElement(SAFEARRAY64* sa, const int32_t* indices, void* pv) {
  if (!sa || !indices || !sa->pvData || sa->cDims == 0) return static_cast<int32_t>(0x80070057u);
  size_t off = 0;
  for (int32_t d = static_cast<int32_t>(sa->cDims) - 1; d >= 0; --d) {
    const auto& b = sa->rgsabound[sa->cDims - 1 - d];
    int32_t idx = indices[d] - b.lLbound;
    if (idx < 0 || static_cast<uint32_t>(idx) >= b.cElements) return static_cast<int32_t>(0x8002000Bu);
    off = off * b.cElements + static_cast<uint32_t>(idx);
  }
  uint8_t* dst = static_cast<uint8_t*>(sa->pvData) + off * sa->cbElements;
  uint32_t vt = 0;
  std::memcpy(&vt, reinterpret_cast<const uint8_t*>(sa) - 4, 4);
  if (vt == 8 /*VT_BSTR*/) {
    auto* copy = oa_SysAllocString(static_cast<const char16_t*>(pv));
    std::memcpy(dst, &copy, sizeof(copy));
  } else if (pv) {
    std::memcpy(dst, pv, sa->cbElements);
  }
  return 0;
}

URN_MS_ABI int32_t oa_VarUI4FromStr(LPCWSTR str_in, DWORD /*lcid*/, DWORD /*flags*/, uint32_t* out) {
  if (!str_in || !out) return static_cast<int32_t>(0x80070057u);
  std::string s = utf::wstr_to_utf8(str_in);
  char* end = nullptr;
  unsigned long v = std::strtoul(s.c_str(), &end, 0);
  if (end == s.c_str()) return static_cast<int32_t>(0x80020005u); // DISP_E_TYPEMISMATCH
  *out = static_cast<uint32_t>(v);
  return 0;
}

URN_MS_ABI int32_t oa_VariantTimeToSystemTime(double vtime, SYSTEMTIME* st) {
  if (!st) return 0;
  time_t sec = static_cast<time_t>(std::llround((vtime - 25569.0) * 86400.0));
  struct tm g{};
  gmtime_r(&sec, &g);
  st->wYear = static_cast<WORD>(g.tm_year + 1900);
  st->wMonth = static_cast<WORD>(g.tm_mon + 1);
  st->wDayOfWeek = static_cast<WORD>(g.tm_wday);
  st->wDay = static_cast<WORD>(g.tm_mday);
  st->wHour = static_cast<WORD>(g.tm_hour);
  st->wMinute = static_cast<WORD>(g.tm_min);
  st->wSecond = static_cast<WORD>(g.tm_sec);
  st->wMilliseconds = 0;
  return 1;
}

URN_MS_ABI uint32_t oa_SafeArrayGetDim(const SAFEARRAY64* sa) {
  return sa ? sa->cDims : 0;
}

URN_MS_ABI int32_t oa_SafeArrayGetLBound(const SAFEARRAY64* sa, uint32_t dim, int32_t* out) {
  if (!sa || !out || dim == 0 || dim > sa->cDims) return static_cast<int32_t>(0x8002000Bu);
  *out = sa->rgsabound[sa->cDims - dim].lLbound;
  return 0;
}

URN_MS_ABI int32_t oa_SafeArrayGetUBound(const SAFEARRAY64* sa, uint32_t dim, int32_t* out) {
  if (!sa || !out || dim == 0 || dim > sa->cDims) return static_cast<int32_t>(0x8002000Bu);
  const auto& b = sa->rgsabound[sa->cDims - dim];
  *out = b.lLbound + static_cast<int32_t>(b.cElements) - 1;
  return 0;
}

URN_MS_ABI int32_t oa_SafeArrayAccessData(SAFEARRAY64* sa, void** ppv) {
  if (!sa || !ppv) return static_cast<int32_t>(0x80070057u);
  ++sa->cLocks;
  *ppv = sa->pvData;
  return 0;
}

URN_MS_ABI int32_t oa_SafeArrayUnaccessData(SAFEARRAY64* sa) {
  if (!sa) return static_cast<int32_t>(0x80070057u);
  if (sa->cLocks > 0) --sa->cLocks;
  return 0;
}

URN_MS_ABI int32_t oa_SafeArrayGetVartype(const SAFEARRAY64* sa, uint16_t* pvt) {
  if (!sa || !pvt) return static_cast<int32_t>(0x80070057u);
  uint32_t vt32 = 0;
  std::memcpy(&vt32, reinterpret_cast<const uint8_t*>(sa) - 4, 4);
  *pvt = static_cast<uint16_t>(vt32);
  return 0;
}

thread_local void* t_ole_err_info = nullptr;

URN_MS_ABI LONG oa_SetErrorInfo(DWORD, void* perr) {
  t_ole_err_info = perr;
  return 0;
}
URN_MS_ABI LONG oa_GetErrorInfo(DWORD, void** pperr) {
  if (!pperr) return static_cast<LONG>(0x80070057u);
  *pperr = t_ole_err_info;
  t_ole_err_info = nullptr;
  return (*pperr) ? 0 : 1; // S_OK or S_FALSE
}
URN_MS_ABI LONG oa_CreateErrorInfo(void** pperr) {
  if (pperr) *pperr = nullptr;
  return static_cast<LONG>(0x80004001u); // E_NOTIMPL
}
URN_MS_ABI uint32_t oa_SysStringByteLen(const char16_t* bstr) {
  if (!bstr) return 0;
  uint32_t bytes = 0;
  std::memcpy(&bytes, reinterpret_cast<const uint8_t*>(bstr) - 4, 4);
  return bytes;
}
URN_MS_ABI char16_t* oa_SysAllocStringByteLen(const char* psz, uint32_t len) {
  auto* raw = static_cast<uint8_t*>(low32_calloc(1, len + 6));
  if (!raw) return nullptr;
  std::memcpy(raw, &len, 4);
  if (psz && len > 0) std::memcpy(raw + 4, psz, len);
  return reinterpret_cast<char16_t*>(raw + 4);
}
URN_MS_ABI BOOL oa_SysReAllocStringLen(char16_t** pbstr, const char16_t* psz, uint32_t len) {
  if (!pbstr) return 0;
  char16_t* nb = oa_SysAllocStringLen(psz, len);
  if (!nb) return 0;
  if (*pbstr) oa_SysFreeString(*pbstr);
  *pbstr = nb;
  return 1;
}
URN_MS_ABI LONG oa_VariantCopy(VARIANT64* dst, const VARIANT64* src) {
  if (!dst || !src) return static_cast<LONG>(0x80070057u);
  if (dst == src) return 0;
  oa_VariantClear(dst);
  *dst = *src;
  if (src->vt == 8 /*VT_BSTR*/ && src->data1) {
    auto* s = reinterpret_cast<const char16_t*>(src->data1);
    dst->data1 = reinterpret_cast<uint64_t>(oa_SysAllocStringLen(s, oa_SysStringLen(s)));
  }
  return 0;
}
URN_MS_ABI LONG oa_VariantChangeTypeEx(VARIANT64* dst, const VARIANT64* src, DWORD, uint16_t flags, uint16_t vt) {
  return oa_VariantChangeType(dst, src, flags, vt);
}
URN_MS_ABI LONG oa_SafeArrayPtrOfIndex(SAFEARRAY64* psa, const int32_t* indices, void** ppv) {
  if (!psa || !indices || !ppv || !psa->pvData) return static_cast<LONG>(0x80070057u);
  int32_t idx = indices[0] - psa->rgsabound[0].lLbound;
  if (idx < 0 || static_cast<uint32_t>(idx) >= psa->rgsabound[0].cElements) return static_cast<LONG>(0x8002000Bu);
  *ppv = static_cast<uint8_t*>(psa->pvData) + static_cast<size_t>(idx) * psa->cbElements;
  return 0;
}
URN_MS_ABI LONG oa_VarCmp(const VARIANT64* l, const VARIANT64* r, DWORD, DWORD) {
  if (!l || !r) return static_cast<LONG>(0x80070057u);
  if (l->vt == r->vt && l->data1 == r->data1) return 1; // VARCMP_EQ
  return (static_cast<int64_t>(l->data1) < static_cast<int64_t>(r->data1)) ? 0 : 2;
}
URN_MS_ABI LONG oa_LoadTypeLib(LPCWSTR, void** pptlib) {
  if (pptlib) *pptlib = nullptr;
  return static_cast<LONG>(0x80004001u);
}
URN_MS_ABI LONG oa_LoadRegTypeLib(const void*, uint16_t, uint16_t, DWORD, void** pptlib) {
  if (pptlib) *pptlib = nullptr;
  return static_cast<LONG>(0x80004001u);
}
URN_MS_ABI LONG oa_OleLoadPicture(void*, int32_t, BOOL, const void*, void** ppv) {
  if (ppv) *ppv = nullptr;
  return static_cast<LONG>(0x80004001u);
}
URN_MS_ABI LONG oa_SafeArrayGetElement(void* psa_raw, const int32_t* indices, void* out) {
  if (!psa_raw || !indices || !out) return static_cast<LONG>(0x80070057u);
  if (Runtime::instance().is_32bit_process()) {
    struct SA32 { uint16_t dims, feat; uint32_t cb, locks, data; uint32_t cnt; int32_t lb; };
    auto* sa = static_cast<const SA32*>(psa_raw);
    if (!sa->data) return static_cast<LONG>(0x80070057u);
    int32_t idx = indices[0] - sa->lb;
    if (idx < 0 || static_cast<uint32_t>(idx) >= sa->cnt) return static_cast<LONG>(0x8002000Bu);
    const auto* base = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(sa->data));
    std::memcpy(out, base + static_cast<size_t>(idx) * sa->cb, sa->cb);
    return 0;
  }
  auto* psa = static_cast<const SAFEARRAY64*>(psa_raw);
  if (!psa->pvData) return static_cast<LONG>(0x80070057u);
  int32_t idx = indices[0] - psa->rgsabound[0].lLbound;
  if (idx < 0 || static_cast<uint32_t>(idx) >= psa->rgsabound[0].cElements) return static_cast<LONG>(0x8002000Bu);
  std::memcpy(out, static_cast<const uint8_t*>(psa->pvData) + static_cast<size_t>(idx) * psa->cbElements, psa->cbElements);
  return 0;
}
URN_MS_ABI uint32_t oa_SafeArrayGetElemsize(const void* psa_raw) {
  if (!psa_raw) return 0;
  uint32_t cb = 0;
  std::memcpy(&cb, static_cast<const uint8_t*>(psa_raw) + 4, 4);
  return cb;
}
URN_MS_ABI LONG oa_OleCreatePictureIndirect(const void*, const void*, BOOL, void** ppv) {
  if (ppv) *ppv = nullptr;
  return static_cast<LONG>(0x80004001u);
}

URN_MS_ABI LONG ole_CLSIDFromString(LPCWSTR str, GUID_W* out) {
  if (!out) return static_cast<LONG>(0x80070057u);
  std::memset(out, 0, sizeof(*out));
  if (!str) return 0;
  std::string s = utf::wstr_to_utf8(str);
  if (!s.empty() && s.front() == '{') s.erase(0, 1);
  unsigned d1 = 0, d2 = 0, d3 = 0, b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0, b6 = 0, b7 = 0;
  if (std::sscanf(s.c_str(), "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x",
                  &d1, &d2, &d3, &b0, &b1, &b2, &b3, &b4, &b5, &b6, &b7) == 11) {
    out->d1 = d1; out->d2 = static_cast<uint16_t>(d2); out->d3 = static_cast<uint16_t>(d3);
    out->d4[0] = b0; out->d4[1] = b1; out->d4[2] = b2; out->d4[3] = b3;
    out->d4[4] = b4; out->d4[5] = b5; out->d4[6] = b6; out->d4[7] = b7;
    return 0;
  }
  return static_cast<LONG>(0x800401F3u); // CO_E_CLASSSTRING
}
URN_MS_ABI LONG ole_CLSIDFromProgID(LPCWSTR, GUID_W* out) {
  if (out) std::memset(out, 0, sizeof(*out));
  return static_cast<LONG>(0x800401F3u);
}
URN_MS_ABI HMODULE ole_CoLoadLibrary(LPCWSTR lib, BOOL) {
  if (!lib) return nullptr;
  auto* m = Runtime::instance().load_module(utf::wstr_to_utf8(lib));
  return m ? reinterpret_cast<HMODULE>(m->base) : nullptr;
}
URN_MS_ABI void ole_CoFreeLibrary(HMODULE) {}
URN_MS_ABI void ole_CoFreeUnusedLibraries() {}
URN_MS_ABI LONG ole_OleLockRunning(void*, BOOL, BOOL) { return 0; }
URN_MS_ABI LONG ole_CoGetClassObject(const void*, DWORD, void*, const void*, void** ppv) {
  if (ppv) *ppv = nullptr;
  return static_cast<LONG>(0x80040154u); // REGDB_E_CLASSNOTREG
}
URN_MS_ABI LONG ole_CreateItemMoniker(LPCWSTR, LPCWSTR, void** ppmk) {
  if (ppmk) *ppmk = nullptr;
  return static_cast<LONG>(0x80004001u);
}
URN_MS_ABI LONG ole_GetRunningObjectTable(DWORD, void** pprot) {
  if (pprot) *pprot = nullptr;
  return static_cast<LONG>(0x80004001u);
}
URN_MS_ABI LONG ole_CreateStreamOnHGlobal(HANDLE, BOOL, void** ppstm) {
  if (ppstm) *ppstm = nullptr;
  return static_cast<LONG>(0x80004001u);
}
URN_MS_ABI LONG ole_GetHGlobalFromStream(void*, HANDLE* phglobal) {
  if (phglobal) *phglobal = nullptr;
  return static_cast<LONG>(0x80004001u);
}

URN_MS_ABI BOOL ole_IsEqualGUID(const void* g1, const void* g2) {
  if (!g1 || !g2) return (g1 == g2) ? 1 : 0;
  return (std::memcmp(g1, g2, 16) == 0) ? 1 : 0;
}

} // namespace

void register_oleaut_com(Runtime& rt) {
  rt.register_api("ole32.dll", "IsEqualGUID",                   &ole_IsEqualGUID);
  rt.register_api("ole32.dll", "StringFromGUID2",               &ole_StringFromGUID2);
  rt.register_api_both<&ole_PropVariantCopy>("ole32.dll",       "PropVariantCopy");
  rt.register_api("ole32.dll", "CoSetProxyBlanket",             &ole_CoSetProxyBlanket);
  rt.register_api_both<&ole_CoCreateFreeThreadedMarshaler>("ole32.dll", "CoCreateFreeThreadedMarshaler");
  rt.register_api("ole32.dll", "CLSIDFromString",               &ole_CLSIDFromString);
  rt.register_api_both<&ole_CLSIDFromString>("ole32.dll",       "IIDFromString");
  rt.register_api("ole32.dll", "CLSIDFromProgID",               &ole_CLSIDFromProgID);
  rt.register_api("ole32.dll", "CoLoadLibrary",                 &ole_CoLoadLibrary);
  rt.register_api_both("ole32.dll", "CoFreeLibrary",            &ole_CoFreeLibrary);
  rt.register_api_both("ole32.dll", "CoFreeUnusedLibraries",    &ole_CoFreeUnusedLibraries);
  rt.register_api_both("ole32.dll", "OleLockRunning",           &ole_OleLockRunning);
  rt.register_api("ole32.dll", "CoGetClassObject",              &ole_CoGetClassObject);
  rt.register_api("ole32.dll", "CreateItemMoniker",             &ole_CreateItemMoniker);
  rt.register_api("ole32.dll", "GetRunningObjectTable",         &ole_GetRunningObjectTable);
  rt.register_api("ole32.dll", "CreateStreamOnHGlobal",         &ole_CreateStreamOnHGlobal);
  rt.register_api("ole32.dll", "GetHGlobalFromStream",          &ole_GetHGlobalFromStream);

  auto reg_oa = [&](const char* name, const char* ord, void* fn) {
    rt.register_api("oleaut32.dll", name, fn);
    rt.register_api("oleaut32.dll", ord,  fn);
  };
  reg_oa("SysAllocString",        "ord_2",  reinterpret_cast<void*>(&oa_SysAllocString));
  reg_oa("SysAllocStringLen",     "ord_4",  reinterpret_cast<void*>(&oa_SysAllocStringLen));
  reg_oa("SysReAllocStringLen",   "ord_5",  reinterpret_cast<void*>(&oa_SysReAllocStringLen));
  reg_oa("SysFreeString",         "ord_6",  reinterpret_cast<void*>(&oa_SysFreeString));
  reg_oa("SysStringLen",          "ord_7",  reinterpret_cast<void*>(&oa_SysStringLen));
  reg_oa("VariantInit",           "ord_8",  reinterpret_cast<void*>(&oa_VariantInit));
  reg_oa("VariantClear",          "ord_9",  reinterpret_cast<void*>(&oa_VariantClear));
  reg_oa("VariantCopy",           "ord_10", reinterpret_cast<void*>(&oa_VariantCopy));
  reg_oa("VariantCopyInd",        "ord_11", reinterpret_cast<void*>(&oa_VariantCopy));
  reg_oa("VariantChangeType",     "ord_12", reinterpret_cast<void*>(&oa_VariantChangeType));
  reg_oa("VariantChangeTypeEx",   "ord_147",reinterpret_cast<void*>(&oa_VariantChangeTypeEx));
  reg_oa("SafeArrayCreate",       "ord_15", reinterpret_cast<void*>(&oa_SafeArrayCreate));
  reg_oa("SafeArrayDestroy",      "ord_16", reinterpret_cast<void*>(&oa_SafeArrayDestroy));
  reg_oa("SafeArrayGetDim",       "ord_17", reinterpret_cast<void*>(&oa_SafeArrayGetDim));
  reg_oa("SafeArrayGetUBound",    "ord_19", reinterpret_cast<void*>(&oa_SafeArrayGetUBound));
  reg_oa("SafeArrayGetLBound",    "ord_20", reinterpret_cast<void*>(&oa_SafeArrayGetLBound));
  reg_oa("SafeArrayAccessData",   "ord_23", reinterpret_cast<void*>(&oa_SafeArrayAccessData));
  reg_oa("SafeArrayUnaccessData", "ord_24", reinterpret_cast<void*>(&oa_SafeArrayUnaccessData));
  rt.register_api_both<&oa_SafeArrayGetElement>("oleaut32.dll",    "SafeArrayGetElement");
  rt.register_api_both<&oa_SafeArrayGetElement>("oleaut32.dll",    "ord_25");
  reg_oa("SafeArrayPutElement",   "ord_26", reinterpret_cast<void*>(&oa_SafeArrayPutElement));
  rt.register_api_both<&oa_SafeArrayGetElemsize>("oleaut32.dll",   "SafeArrayGetElemsize");
  rt.register_api_both<&oa_SafeArrayGetElemsize>("oleaut32.dll",   "ord_27");
  reg_oa("SafeArrayPtrOfIndex",   "ord_148",reinterpret_cast<void*>(&oa_SafeArrayPtrOfIndex));
  rt.register_api_both<&oa_SafeArrayGetVartype>("oleaut32.dll",    "SafeArrayGetVartype");
  rt.register_api_both<&oa_SafeArrayGetVartype>("oleaut32.dll",    "ord_77");
  reg_oa("SysStringByteLen",      "ord_149",reinterpret_cast<void*>(&oa_SysStringByteLen));
  rt.register_api_both<&oa_SysAllocStringByteLen>("oleaut32.dll",  "SysAllocStringByteLen");
  rt.register_api_both<&oa_SysAllocStringByteLen>("oleaut32.dll",  "ord_150");
  reg_oa("LoadTypeLib",           "ord_161",reinterpret_cast<void*>(&oa_LoadTypeLib));
  reg_oa("LoadRegTypeLib",        "ord_162",reinterpret_cast<void*>(&oa_LoadRegTypeLib));
  reg_oa("VarCmp",                "ord_176",reinterpret_cast<void*>(&oa_VarCmp));
  reg_oa("VariantTimeToSystemTime","ord_185",reinterpret_cast<void*>(&oa_VariantTimeToSystemTime));
  reg_oa("GetErrorInfo",          "ord_200",reinterpret_cast<void*>(&oa_GetErrorInfo));
  rt.register_api_both<&oa_SetErrorInfo>("oleaut32.dll",           "SetErrorInfo");
  rt.register_api_both<&oa_SetErrorInfo>("oleaut32.dll",           "ord_201");
  rt.register_api_both<&oa_CreateErrorInfo>("oleaut32.dll",        "CreateErrorInfo");
  rt.register_api_both<&oa_CreateErrorInfo>("oleaut32.dll",        "ord_202");
  rt.register_api_both("oleaut32.dll", "VarUI4FromStr", &oa_VarUI4FromStr);
  rt.register_api_both("oleaut32.dll", "ord_277",       &oa_VarUI4FromStr);
  reg_oa("SafeArrayCreateVector", "ord_411",reinterpret_cast<void*>(&oa_SafeArrayCreateVector));
  reg_oa("OleLoadPicture",        "ord_418",reinterpret_cast<void*>(&oa_OleLoadPicture));
  rt.register_api_both<&oa_OleCreatePictureIndirect>("oleaut32.dll", "OleCreatePictureIndirect");
  rt.register_api_both<&oa_OleCreatePictureIndirect>("oleaut32.dll", "ord_419");
}

} // namespace urn::win32
