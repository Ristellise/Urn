#include "runtime/win32_types.hpp"
#include "omg64/bridge.hpp"
#include "omg64/com.hpp"
#include "omg64/lowmem32.hpp"
#include "ashes/gpu/gdi_internal.hpp"
#include "ashes/gpu/wow32_wic.hpp"
#include "cpu/exec_backend.hpp"
#include "runtime/runtime.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>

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

struct FreeThreadedMarshaler {
  omg64::ComHeader vt{};
  std::atomic<uint32_t> refs{1};
};
URN_MS_ABI int32_t ftm_QI(FreeThreadedMarshaler* self, const void*, void** ppv) {
  if (!ppv) return static_cast<int32_t>(0x80004003u);
  self->refs.fetch_add(1);
  *ppv = self;
  return 0;
}
URN_MS_ABI uint32_t ftm_AddRef(FreeThreadedMarshaler* self) { return self->refs.fetch_add(1) + 1; }
URN_MS_ABI uint32_t ftm_Release(FreeThreadedMarshaler* self) {
  uint32_t r = self->refs.fetch_sub(1) - 1;
  if (r == 0) { self->~FreeThreadedMarshaler(); low32_free(self); }
  return r;
}

URN_MS_ABI int32_t ole_CoCreateFreeThreadedMarshaler(void*, void** ppunk) {
  if (!ppunk) return static_cast<int32_t>(0x80004003u);
  static omg64::ComVtblDual s_vt = omg64::build_com_vtbl_dual("ole32.dll", "IMarshal_FTM", 9, {
    {0, omg64::com_slot_dual<&ftm_QI>()},
    {1, omg64::com_slot_dual<&ftm_AddRef>()},
    {2, omg64::com_slot_dual<&ftm_Release>()},
  }, 0x80004001u);
  auto* m = new (low32_calloc(1, sizeof(FreeThreadedMarshaler))) FreeThreadedMarshaler();
  s_vt.bind(&m->vt, Runtime::instance().is_32bit_process());
  *ppunk = m;
  return 0;
}

// ---------------------------------------------------------------------------
// Dual-ABI oleaut32.dll BSTR / VARIANT / SAFEARRAY
// ---------------------------------------------------------------------------
// Real Windows BSTR layout: [uint32_t byte_len][char16_t chars...][0x0000]
URN_MS_ABI char16_t* oa_SysAllocStringLen(const char16_t* src, uint32_t cch) {
  uint32_t bytes = cch * 2u;
  size_t total = 4u + bytes + 2u;
  auto* raw = static_cast<uint8_t*>(
      Runtime::instance().is_32bit_process() ? low32_calloc(1, total) : std::calloc(1, total));
  if (!raw) return nullptr;
  std::memcpy(raw, &bytes, 4);
  auto* str = reinterpret_cast<char16_t*>(raw + 4);
  if (src && cch > 0) std::memcpy(str, src, bytes);
  str[cch] = 0;
  return str;
}

URN_MS_ABI char16_t* oa_SysAllocString(const char16_t* src) {
  if (!src) return nullptr;
  return oa_SysAllocStringLen(src, static_cast<uint32_t>(w16len(src)));
}

URN_MS_ABI void oa_SysFreeString(char16_t* bstr) {
  if (!bstr) return;
  uint8_t* raw = reinterpret_cast<uint8_t*>(bstr) - 4;
  if (is_low32_ptr(raw)) low32_free(raw);
  else std::free(raw);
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
  size_t total = 6u + len;
  auto* raw = static_cast<uint8_t*>(
      Runtime::instance().is_32bit_process() ? low32_calloc(1, total) : std::calloc(1, total));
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
// ---------------------------------------------------------------------------
// Dual-ABI COM IPicture (oleaut32!OleLoadPicture / ord_418)
// ---------------------------------------------------------------------------
struct OlePicture {
  omg64::ComHeader vt{};
  std::atomic<uint32_t> refs{1};
  int32_t  w = 0;
  int32_t  h = 0;
  uint32_t hbm = 0;
  std::vector<uint8_t> bgra;
};

URN_MS_ABI int32_t ipic_QI(OlePicture* self, const void*, void** ppv) {
  if (!ppv) return static_cast<int32_t>(0x80004003u);
  self->refs.fetch_add(1);
  *ppv = self;
  return 0;
}
URN_MS_ABI uint32_t ipic_AddRef(OlePicture* self) {
  return self->refs.fetch_add(1) + 1;
}
URN_MS_ABI uint32_t ipic_Release(OlePicture* self) {
  uint32_t r = self->refs.fetch_sub(1) - 1;
  if (r == 0) {
    if (self->hbm) gdi32_impl::gdi_delete_object_core(self->hbm);
    self->~OlePicture();
    low32_free(self);
  }
  return r;
}
URN_MS_ABI int32_t ipic_get_Handle(OlePicture* self, uint32_t* ph) {
  if (ph) *ph = self->hbm;
  return 0;
}
URN_MS_ABI int32_t ipic_get_hPal(OlePicture*, uint32_t* ph) {
  if (ph) *ph = 0;
  return 0;
}
URN_MS_ABI int32_t ipic_get_Type(OlePicture*, int16_t* pt) {
  if (pt) *pt = 1; // PICTYPE_BITMAP
  return 0;
}
URN_MS_ABI int32_t ipic_get_Width(OlePicture* self, int32_t* pw) {
  if (pw) *pw = static_cast<int32_t>((static_cast<int64_t>(self->w) * 2540 + 48) / 96);
  return 0;
}
URN_MS_ABI int32_t ipic_get_Height(OlePicture* self, int32_t* ph) {
  if (ph) *ph = static_cast<int32_t>((static_cast<int64_t>(self->h) * 2540 + 48) / 96);
  return 0;
}
URN_MS_ABI int32_t ipic_Render(OlePicture* pic, HANDLE hdc, int32_t dx, int32_t dy, int32_t dw, int32_t dh,
                               int32_t /*xSrc*/, int32_t /*ySrc*/, int32_t /*cxSrc*/, int32_t /*cySrc*/, const void*) {
  if (!pic || pic->bgra.empty() || pic->w <= 0 || pic->h <= 0 || dw == 0 || dh == 0) return 0;
  uint32_t hdc32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hdc));
  std::lock_guard<std::mutex> glock(gdi32_impl::gdi_mutex());
  auto* dc = gdi32_impl::find_gdi_dc_locked(hdc32);
  if (!dc || !dc->selected_bmp) return 0;
  auto* bo = gdi32_impl::find_gdi_obj_locked(dc->selected_bmp);
  if (!bo || bo->kind != gdi32_impl::GdiObjKind::Bitmap || !bo->bmp.bits) return 0;
  const auto& dst = bo->bmp;
  int32_t abs_dw = std::abs(dw), abs_dh = std::abs(dh);
  for (int32_t py = 0; py < abs_dh; ++py) {
    int32_t ty = dy + py;
    if (ty < 0 || ty >= dst.height) continue;
    int32_t sy = std::clamp(static_cast<int32_t>((static_cast<int64_t>(py) * pic->h) / abs_dh), 0, pic->h - 1);
    int32_t dst_row_idx = dst.bottom_up ? (dst.height - 1 - ty) : ty;
    uint8_t* drow = dst.bits + static_cast<size_t>(dst_row_idx) * dst.stride;
    const uint8_t* srow = pic->bgra.data() + static_cast<size_t>(sy) * pic->w * 4;
    for (int32_t px = 0; px < abs_dw; ++px) {
      int32_t tx = dx + px;
      if (tx < 0 || tx >= dst.width) continue;
      int32_t sx = std::clamp(static_cast<int32_t>((static_cast<int64_t>(px) * pic->w) / abs_dw), 0, pic->w - 1);
      const uint8_t* sp = srow + sx * 4;
      if (dst.bpp == 32) std::memcpy(drow + tx * 4, sp, 4);
      else if (dst.bpp == 24) { drow[tx * 3 + 0] = sp[0]; drow[tx * 3 + 1] = sp[1]; drow[tx * 3 + 2] = sp[2]; }
    }
  }
  return 0;
}
URN_MS_ABI int32_t ipic_set_hPal(OlePicture*, uint32_t) { return 0; }
URN_MS_ABI int32_t ipic_get_CurDC(OlePicture*, void** phdc) { if (phdc) *phdc = nullptr; return 0; }
URN_MS_ABI int32_t ipic_SelectPicture(OlePicture* pic, void* hdc, void** phdc_out, uint32_t* phbmp_out) {
  if (phdc_out) *phdc_out = hdc;
  if (phbmp_out) *phbmp_out = pic->hbm;
  return 0;
}
URN_MS_ABI int32_t ipic_get_KeepOriginalFormat(OlePicture*, int32_t* pf) { if (pf) *pf = 0; return 0; }
URN_MS_ABI int32_t ipic_put_KeepOriginalFormat(OlePicture*, int32_t) { return 0; }
URN_MS_ABI int32_t ipic_PictureChanged(OlePicture*) { return 0; }
URN_MS_ABI int32_t ipic_SaveAsFile(OlePicture*, void*, int32_t, int32_t*) { return static_cast<int32_t>(0x80004001u); }
URN_MS_ABI int32_t ipic_get_Attributes(OlePicture*, uint32_t* pattr) { if (pattr) *pattr = 0; return 0; }

const omg64::ComVtblDual& get_vtbl_ipicture() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("oleaut32.dll", "IPicture", 17, {
    {0,  omg64::com_slot_dual<&ipic_QI>()},
    {1,  omg64::com_slot_dual<&ipic_AddRef>()},
    {2,  omg64::com_slot_dual<&ipic_Release>()},
    {3,  omg64::com_slot_dual<&ipic_get_Handle>()},
    {4,  omg64::com_slot_dual<&ipic_get_hPal>()},
    {5,  omg64::com_slot_dual<&ipic_get_Type>()},
    {6,  omg64::com_slot_dual<&ipic_get_Width>()},
    {7,  omg64::com_slot_dual<&ipic_get_Height>()},
    {8,  omg64::com_slot_dual<&ipic_Render>()},
    {9,  omg64::com_slot_dual<&ipic_set_hPal>()},
    {10, omg64::com_slot_dual<&ipic_get_CurDC>()},
    {11, omg64::com_slot_dual<&ipic_SelectPicture>()},
    {12, omg64::com_slot_dual<&ipic_get_KeepOriginalFormat>()},
    {13, omg64::com_slot_dual<&ipic_put_KeepOriginalFormat>()},
    {14, omg64::com_slot_dual<&ipic_PictureChanged>()},
    {15, omg64::com_slot_dual<&ipic_SaveAsFile>()},
    {16, omg64::com_slot_dual<&ipic_get_Attributes>()},
  });
  return s_v;
}

URN_MS_ABI LONG oa_OleLoadPicture(void* lpstream, int32_t lSize, BOOL, const void*, void** ppv) {
  if (!ppv) return static_cast<LONG>(0x80004003u);
  *ppv = nullptr;
  if (!lpstream) return static_cast<LONG>(0x80070057u);
  std::vector<uint8_t> raw;
  size_t max_b = (lSize > 0) ? static_cast<size_t>(lSize) : 0;
  if (!omg64::read_com_istream(lpstream, raw, max_b, /*seek_start=*/false)) {
    return static_cast<LONG>(0x800A01E1u); // CTL_E_INVALIDPICTURE
  }
  uint32_t w = 0, h = 0;
  std::vector<uint8_t> bgra;
  if (!wic_decode_bytes_bgra(raw.data(), raw.size(), w, h, bgra) || w == 0 || h == 0) {
    return static_cast<LONG>(0x800A01E1u);
  }
  auto* pic = new (low32_calloc(1, sizeof(OlePicture))) OlePicture();
  get_vtbl_ipicture().bind(&pic->vt, Runtime::instance().is_32bit_process());
  pic->w = static_cast<int32_t>(w);
  pic->h = static_cast<int32_t>(h);
  pic->bgra = std::move(bgra);
  uint32_t bmi[10]{};
  bmi[0] = 40; bmi[1] = w; bmi[2] = static_cast<uint32_t>(-pic->h); bmi[3] = (32u << 16) | 1u;
  uint8_t* dib_bits = nullptr;
  pic->hbm = gdi32_impl::gdi_create_dib_section_core(bmi, &dib_bits);
  if (dib_bits) std::memcpy(dib_bits, pic->bgra.data(), pic->bgra.size());
  *ppv = pic;
  return 0;
}

// ---------------------------------------------------------------------------
// Dual-ABI COM IStream on HGLOBAL (ole32!CreateStreamOnHGlobal + GetHGlobalFromStream)
// ---------------------------------------------------------------------------
void* hg_alloc(size_t sz) {
  if (Runtime::instance().is_32bit_process()) return low32_calloc(1, sz ? sz : 1);
  using Fn = void* (URN_MS_ABI *)(DWORD, SIZE_T);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "GlobalAlloc"));
  return fn ? fn(0x0040u /*GPTR*/, sz ? sz : 1) : std::calloc(1, sz ? sz : 1);
}
void* hg_realloc(void* p, size_t old_sz, size_t new_sz) {
  if (!p) return hg_alloc(new_sz);
  if (Runtime::instance().is_32bit_process()) {
    auto* nb = static_cast<uint8_t*>(low32_realloc(p, new_sz));
    if (nb && new_sz > old_sz) std::memset(nb + old_sz, 0, new_sz - old_sz);
    return nb;
  }
  using Fn = void* (URN_MS_ABI *)(HANDLE, SIZE_T, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "GlobalReAlloc"));
  return fn ? fn(p, new_sz, 0x0040u) : std::realloc(p, new_sz);
}
void hg_free(void* p) {
  if (!p) return;
  if (is_low32_ptr(p)) { low32_free(p); return; }
  using Fn = HANDLE (URN_MS_ABI *)(HANDLE);
  if (auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "GlobalFree"))) fn(p);
  else std::free(p);
}
size_t hg_size(void* p) {
  if (!p) return 0;
  if (is_low32_ptr(p)) return low32_msize(p);
  using HeapFn = HANDLE (URN_MS_ABI *)();
  using SzFn   = SIZE_T (URN_MS_ABI *)(HANDLE, DWORD, const void*);
  auto hfn  = reinterpret_cast<HeapFn>(dll_host64("kernel32.dll", "GetProcessHeap"));
  auto szfn = reinterpret_cast<SzFn>(dll_host64("kernel32.dll", "HeapSize"));
  if (hfn && szfn) {
    SIZE_T s = szfn(hfn(), 0, p);
    if (s != static_cast<SIZE_T>(-1)) return s;
  }
  return 0;
}

struct HGlobalStream {
  omg64::ComHeader vt{};
  std::atomic<uint32_t> refs{1};
  std::mutex mtx;
  uint8_t* buf = nullptr;
  size_t   size = 0;
  size_t   capacity = 0;
  size_t   pos = 0;
  bool     delete_on_release = true;
};

const omg64::ComVtblDual& get_vtbl_hglobal_stream();

URN_MS_ABI int32_t hgs_QI(HGlobalStream* self, const void*, void** ppv) {
  if (!ppv) return static_cast<int32_t>(0x80004003u);
  self->refs.fetch_add(1);
  *ppv = self;
  return 0;
}
URN_MS_ABI uint32_t hgs_AddRef(HGlobalStream* self) {
  return self->refs.fetch_add(1) + 1;
}
URN_MS_ABI uint32_t hgs_Release(HGlobalStream* self) {
  uint32_t r = self->refs.fetch_sub(1) - 1;
  if (r == 0) {
    if (self->delete_on_release && self->buf) hg_free(self->buf);
    self->~HGlobalStream();
    low32_free(self);
  }
  return r;
}
URN_MS_ABI int32_t hgs_Read(HGlobalStream* s, void* pv, uint32_t cb, uint32_t* pcbRead) {
  std::lock_guard<std::mutex> lock(s->mtx);
  size_t avail = (s->pos < s->size) ? (s->size - s->pos) : 0;
  uint32_t n = static_cast<uint32_t>(std::min<size_t>(cb, avail));
  if (n > 0 && pv && s->buf) {
    std::memcpy(pv, s->buf + s->pos, n);
    s->pos += n;
  }
  if (pcbRead) *pcbRead = n;
  return (n < cb) ? 1 : 0;
}
URN_MS_ABI int32_t hgs_Write(HGlobalStream* s, const void* pv, uint32_t cb, uint32_t* pcbWritten) {
  std::lock_guard<std::mutex> lock(s->mtx);
  size_t end = s->pos + cb;
  if (end > s->capacity) {
    size_t new_cap = std::max<size_t>(end, std::max<size_t>(s->capacity * 2, 4096));
    auto* nb = static_cast<uint8_t*>(hg_realloc(s->buf, s->capacity, new_cap));
    if (!nb) return static_cast<int32_t>(0x8007000Eu);
    s->buf = nb;
    s->capacity = new_cap;
  }
  if (cb > 0 && pv && s->buf) {
    std::memcpy(s->buf + s->pos, pv, cb);
    s->pos += cb;
    if (s->pos > s->size) s->size = s->pos;
  }
  if (pcbWritten) *pcbWritten = cb;
  return 0;
}
URN_MS_ABI int32_t hgs_Seek(HGlobalStream* s, int64_t move, uint32_t origin, uint64_t* pnew) {
  std::lock_guard<std::mutex> lock(s->mtx);
  int64_t base = 0;
  if (origin == 0) base = 0;
  else if (origin == 1) base = static_cast<int64_t>(s->pos);
  else if (origin == 2) base = static_cast<int64_t>(s->size);
  else return static_cast<int32_t>(0x80030001u);
  int64_t np = base + move;
  if (np < 0) return static_cast<int32_t>(0x80030019u);
  s->pos = static_cast<size_t>(np);
  if (pnew) *pnew = static_cast<uint64_t>(s->pos);
  return 0;
}
URN_MS_ABI int32_t hgs_SetSize(HGlobalStream* s, uint64_t nsz) {
  std::lock_guard<std::mutex> lock(s->mtx);
  if (nsz > s->capacity) {
    auto* nb = static_cast<uint8_t*>(hg_realloc(s->buf, s->capacity, static_cast<size_t>(nsz)));
    if (!nb) return static_cast<int32_t>(0x8007000Eu);
    s->buf = nb;
    s->capacity = static_cast<size_t>(nsz);
  }
  s->size = static_cast<size_t>(nsz);
  return 0;
}
URN_MS_ABI int32_t hgs_CopyTo(HGlobalStream* s, void* pstm, uint64_t cb, uint64_t* pcbR, uint64_t* pcbW) {
  if (!pstm) return static_cast<int32_t>(0x80030009u);
  std::vector<uint8_t> tmp;
  {
    std::lock_guard<std::mutex> lock(s->mtx);
    size_t avail = (s->pos < s->size) ? (s->size - s->pos) : 0;
    size_t n = static_cast<size_t>(std::min<uint64_t>(cb, avail));
    if (n > 0 && s->buf) tmp.assign(s->buf + s->pos, s->buf + s->pos + n);
    s->pos += n;
  }
  uint32_t written = 0;
  if (!tmp.empty()) {
    if (Runtime::instance().is_32bit_process()) {
      void* low = low32_malloc(tmp.size());
      std::memcpy(low, tmp.data(), tmp.size());
      auto* wout = static_cast<uint32_t*>(low32_calloc(1, 4));
      uint32_t vt32 = *static_cast<const uint32_t*>(pstm);
      uint32_t wfn  = static_cast<const uint32_t*>(p32(vt32))[4];
      uint32_t wa[4] = {to32(pstm), to32(low), static_cast<uint32_t>(tmp.size()), to32(wout)};
      cpu::call_guest32(wfn, wa, 4);
      written = *wout;
      low32_free(wout);
      low32_free(low);
    } else {
      const auto* vt64 = *static_cast<void* const* const*>(pstm);
      if (vt64 && vt64[4]) {
        cpu::backend().call_guest64(reinterpret_cast<uint64_t>(vt64[4]),
                                    reinterpret_cast<uint64_t>(pstm),
                                    reinterpret_cast<uint64_t>(tmp.data()),
                                    tmp.size(),
                                    reinterpret_cast<uint64_t>(&written));
      }
    }
  }
  if (pcbR) *pcbR = tmp.size();
  if (pcbW) *pcbW = written;
  return 0;
}
URN_MS_ABI int32_t hgs_Commit(HGlobalStream*, uint32_t) { return 0; }
URN_MS_ABI int32_t hgs_Revert(HGlobalStream*) { return 0; }
URN_MS_ABI int32_t hgs_LockRegion(HGlobalStream*, uint64_t, uint64_t, uint32_t) { return static_cast<int32_t>(0x80030001u); }
URN_MS_ABI int32_t hgs_UnlockRegion(HGlobalStream*, uint64_t, uint64_t, uint32_t) { return static_cast<int32_t>(0x80030001u); }
URN_MS_ABI int32_t hgs_Stat(HGlobalStream* s, uint8_t* st, uint32_t) {
  if (!st) return static_cast<int32_t>(0x80030009u);
  std::lock_guard<std::mutex> lock(s->mtx);
  uint64_t sz = s->size;
  if (Runtime::instance().is_32bit_process()) {
    std::memset(st, 0, 72);
    *reinterpret_cast<uint32_t*>(st + 4) = 2;
    std::memcpy(st + 8, &sz, 8);
  } else {
    std::memset(st, 0, 80);
    *reinterpret_cast<uint32_t*>(st + 8) = 2;
    std::memcpy(st + 16, &sz, 8);
  }
  return 0;
}
URN_MS_ABI int32_t hgs_Clone(HGlobalStream* s, void** ppstm) {
  if (!ppstm) return static_cast<int32_t>(0x80030009u);
  std::lock_guard<std::mutex> lock(s->mtx);
  auto* c = new (low32_calloc(1, sizeof(HGlobalStream))) HGlobalStream();
  get_vtbl_hglobal_stream().bind(&c->vt, Runtime::instance().is_32bit_process());
  if (s->size > 0 && s->buf) {
    c->buf = static_cast<uint8_t*>(hg_alloc(s->size));
    std::memcpy(c->buf, s->buf, s->size);
    c->size = s->size;
    c->capacity = s->size;
  }
  c->pos = s->pos;
  c->delete_on_release = true;
  *ppstm = c;
  return 0;
}

const omg64::ComVtblDual& get_vtbl_hglobal_stream() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("ole32.dll", "IStream", 14, {
    {0,  omg64::com_slot_dual<&hgs_QI>()},
    {1,  omg64::com_slot_dual<&hgs_AddRef>()},
    {2,  omg64::com_slot_dual<&hgs_Release>()},
    {3,  omg64::com_slot_dual<&hgs_Read>()},
    {4,  omg64::com_slot_dual<&hgs_Write>()},
    {5,  omg64::com_slot_dual<&hgs_Seek>()},
    {6,  omg64::com_slot_dual<&hgs_SetSize>()},
    {7,  omg64::com_slot_dual<&hgs_CopyTo>()},
    {8,  omg64::com_slot_dual<&hgs_Commit>()},
    {9,  omg64::com_slot_dual<&hgs_Revert>()},
    {10, omg64::com_slot_dual<&hgs_LockRegion>()},
    {11, omg64::com_slot_dual<&hgs_UnlockRegion>()},
    {12, omg64::com_slot_dual<&hgs_Stat>()},
    {13, omg64::com_slot_dual<&hgs_Clone>()},
  });
  return s_v;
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
URN_MS_ABI LONG ole_CLSIDFromProgID(LPCWSTR prog_w, GUID_W* out) {
  if (out) std::memset(out, 0, sizeof(*out));
  if (!prog_w || !out) return static_cast<LONG>(0x80070057u);
  std::string prog = utf::ascii_lower(utf::wstr_to_utf8(prog_w));
  if (prog == "jscript" || prog == "jscript.encode" || prog == "javascript" || prog == "ecmascript") {
    const uint32_t clsid[4] = {0xf414c260u, 0x11cf6ac0u, 0xaa00d1b6u, 0x58bbbb00u};
    std::memcpy(out, clsid, 16);
    return 0;
  }
  URN_INFO("ole32", "CLSIDFromProgID(%s) -> CO_E_CLASSSTRING", prog.c_str());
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
URN_MS_ABI LONG ole_CreateStreamOnHGlobal(HANDLE hGlobal, BOOL fDeleteOnRelease, void** ppstm) {
  if (!ppstm) return static_cast<LONG>(0x80070057u);
  auto* s = new (low32_calloc(1, sizeof(HGlobalStream))) HGlobalStream();
  get_vtbl_hglobal_stream().bind(&s->vt, Runtime::instance().is_32bit_process());
  s->delete_on_release = (fDeleteOnRelease != 0);
  if (hGlobal) {
    size_t sz = hg_size(hGlobal);
    s->buf = static_cast<uint8_t*>(hGlobal);
    s->size = sz;
    s->capacity = sz;
  }
  *ppstm = s;
  return 0;
}
URN_MS_ABI LONG ole_GetHGlobalFromStream(void* pstm, HANDLE* phglobal) {
  if (!pstm || !phglobal) return static_cast<LONG>(0x80070057u);
  auto* s = static_cast<HGlobalStream*>(pstm);
  std::lock_guard<std::mutex> lock(s->mtx);
  *phglobal = s->buf;
  return 0;
}

URN_MS_ABI BOOL ole_IsEqualGUID(const void* g1, const void* g2) {
  if (!g1 || !g2) return (g1 == g2) ? 1 : 0;
  return (std::memcmp(g1, g2, 16) == 0) ? 1 : 0;
}

} // namespace

void register_oleaut_com(Runtime& rt) {
  rt.register_api_both<&ole_IsEqualGUID>("ole32.dll",           "IsEqualGUID");
  rt.register_api_both<&ole_StringFromGUID2>("ole32.dll",       "StringFromGUID2");
  rt.register_api_both<&ole_PropVariantCopy>("ole32.dll",       "PropVariantCopy");
  rt.register_api_both<&ole_CoSetProxyBlanket>("ole32.dll",     "CoSetProxyBlanket");
  rt.register_api_both<&ole_CoCreateFreeThreadedMarshaler>("ole32.dll", "CoCreateFreeThreadedMarshaler");
  rt.register_api_both<&ole_CLSIDFromString>("ole32.dll",       "CLSIDFromString");
  rt.register_api_both<&ole_CLSIDFromString>("ole32.dll",       "IIDFromString");
  rt.register_api_both<&ole_CLSIDFromProgID>("ole32.dll",       "CLSIDFromProgID");
  rt.register_api_both<&ole_CoLoadLibrary>("ole32.dll",         "CoLoadLibrary");
  rt.register_api_both("ole32.dll", "CoFreeLibrary",            &ole_CoFreeLibrary);
  rt.register_api_both("ole32.dll", "CoFreeUnusedLibraries",    &ole_CoFreeUnusedLibraries);
  rt.register_api_both("ole32.dll", "OleLockRunning",           &ole_OleLockRunning);
  rt.register_api_both<&ole_CoGetClassObject>("ole32.dll",      "CoGetClassObject");
  rt.register_api_both<&ole_CreateItemMoniker>("ole32.dll",     "CreateItemMoniker");
  rt.register_api_both<&ole_GetRunningObjectTable>("ole32.dll", "GetRunningObjectTable");
  rt.register_api_both<&ole_CreateStreamOnHGlobal>("ole32.dll", "CreateStreamOnHGlobal");
  rt.register_api_both<&ole_GetHGlobalFromStream>("ole32.dll",  "GetHGlobalFromStream");

  auto reg_oa = [&](const char* name, const char* ord, void* fn) {
    rt.register_api("oleaut32.dll", name, fn);
    rt.register_api("oleaut32.dll", ord,  fn);
  };
  rt.register_api_both<&oa_SysAllocString>("oleaut32.dll",        "SysAllocString");
  rt.register_api_both<&oa_SysAllocString>("oleaut32.dll",        "ord_2");
  rt.register_api_both<&oa_SysAllocStringLen>("oleaut32.dll",     "SysAllocStringLen");
  rt.register_api_both<&oa_SysAllocStringLen>("oleaut32.dll",     "ord_4");
  rt.register_api_both<&oa_SysReAllocStringLen>("oleaut32.dll",   "SysReAllocStringLen");
  rt.register_api_both<&oa_SysReAllocStringLen>("oleaut32.dll",   "ord_5");
  rt.register_api_both<&oa_SysFreeString>("oleaut32.dll",         "SysFreeString");
  rt.register_api_both<&oa_SysFreeString>("oleaut32.dll",         "ord_6");
  rt.register_api_both<&oa_SysStringLen>("oleaut32.dll",          "SysStringLen");
  rt.register_api_both<&oa_SysStringLen>("oleaut32.dll",          "ord_7");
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
  rt.register_api_both<&oa_SysStringByteLen>("oleaut32.dll",       "SysStringByteLen");
  rt.register_api_both<&oa_SysStringByteLen>("oleaut32.dll",       "ord_149");
  rt.register_api_both<&oa_SysAllocStringByteLen>("oleaut32.dll",  "SysAllocStringByteLen");
  rt.register_api_both<&oa_SysAllocStringByteLen>("oleaut32.dll",  "ord_150");
  reg_oa("LoadTypeLib",           "ord_161",reinterpret_cast<void*>(&oa_LoadTypeLib));
  rt.register_api_both<&oa_LoadRegTypeLib>("oleaut32.dll",         "LoadRegTypeLib");
  rt.register_api_both<&oa_LoadRegTypeLib>("oleaut32.dll",         "ord_162");
  reg_oa("VarCmp",                "ord_176",reinterpret_cast<void*>(&oa_VarCmp));
  rt.register_api_both<&oa_VariantTimeToSystemTime>("oleaut32.dll","VariantTimeToSystemTime");
  rt.register_api_both<&oa_VariantTimeToSystemTime>("oleaut32.dll","ord_185");
  rt.register_api_both<&oa_GetErrorInfo>("oleaut32.dll",           "GetErrorInfo");
  rt.register_api_both<&oa_GetErrorInfo>("oleaut32.dll",           "ord_200");
  rt.register_api_both<&oa_SetErrorInfo>("oleaut32.dll",           "SetErrorInfo");
  rt.register_api_both<&oa_SetErrorInfo>("oleaut32.dll",           "ord_201");
  rt.register_api_both<&oa_CreateErrorInfo>("oleaut32.dll",        "CreateErrorInfo");
  rt.register_api_both<&oa_CreateErrorInfo>("oleaut32.dll",        "ord_202");
  rt.register_api_both("oleaut32.dll", "VarUI4FromStr", &oa_VarUI4FromStr);
  rt.register_api_both("oleaut32.dll", "ord_277",       &oa_VarUI4FromStr);
  reg_oa("SafeArrayCreateVector", "ord_411",reinterpret_cast<void*>(&oa_SafeArrayCreateVector));
  rt.register_api_both<&oa_OleLoadPicture>("oleaut32.dll",         "OleLoadPicture");
  rt.register_api_both<&oa_OleLoadPicture>("oleaut32.dll",         "ord_418");
  rt.register_api_both<&oa_OleCreatePictureIndirect>("oleaut32.dll", "OleCreatePictureIndirect");
  rt.register_api_both<&oa_OleCreatePictureIndirect>("oleaut32.dll", "ord_419");
}

} // namespace urn::win32
