#include "omg64/bridge.hpp"
#include "ashes/script/jscript_qjs.hpp"
#include "ashes/gpu/wow32_wic.hpp"
#include "ashes/script/typelib_msft.hpp"
#include "omg64/lowmem32.hpp"
#include "runtime/win32_types.hpp"
#include "ashes/audio/wasapi_sdl.hpp"
#include "ashes/audio/xaudio2_sdl.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

namespace urn::win32 {

namespace {

uint32_t w32_CoTaskMemRealloc(const uint32_t* a, cpu::Guest32Regs*) {
  return to32(low32_realloc(p32(a[0]), a[1]));
}

uint32_t w32_PropVariantClear(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::memset(p32(a[0]), 0, 16);
  return 0;
}

uint32_t alloc_bstr32_len(const char16_t* src, uint32_t cch) {
  uint32_t bytes = cch * 2u;
  auto* raw = static_cast<uint8_t*>(low32_calloc(1, 4u + bytes + 2u));
  if (!raw) return 0;
  std::memcpy(raw, &bytes, 4);
  auto* str = reinterpret_cast<char16_t*>(raw + 4);
  if (src && cch > 0) std::memcpy(str, src, bytes);
  str[cch] = 0;
  return to32(str);
}

void free_bstr32(uint32_t bstr32) {
  if (bstr32) low32_free(static_cast<uint8_t*>(p32(bstr32)) - 4);
}

uint32_t len_bstr32(uint32_t bstr32) {
  if (!bstr32) return 0;
  uint32_t bytes = 0;
  std::memcpy(&bytes, static_cast<const uint8_t*>(p32(bstr32)) - 4, 4);
  return bytes / 2u;
}

// 32-bit SAFEARRAY (24 bytes, vs 32 bytes on 64-bit) & VARIANT (16 bytes, vs 24 bytes on 64-bit)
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
  uint32_t bound[2] = {a[2], a[1]};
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
  if (vt == 8 && ptr32) free_bstr32(ptr32);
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
  if (!a[0] || !a[1]) return 3;
  const auto* L = static_cast<const uint8_t*>(p32(a[0]));
  const auto* R = static_cast<const uint8_t*>(p32(a[1]));
  uint16_t vtL = 0, vtR = 0;
  std::memcpy(&vtL, L, 2); std::memcpy(&vtR, R, 2);
  if (vtL == 1 || vtR == 1) return 3;
  if (vtL == 0 && vtR == 0) return 1;
  if (vtL == 8 && vtR == 8) {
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
  if (vt == 8) {
    uint32_t bstr = 0;
    std::memcpy(&bstr, src + 8, 4);
    if (bstr) {
      uint32_t copy_bstr = alloc_bstr32_len(static_cast<const char16_t*>(p32(bstr)), len_bstr32(bstr));
      std::memcpy(dst + 8, &copy_bstr, 4);
    }
  }
  return 0;
}

uint32_t w32_VariantChangeType(const uint32_t* a, cpu::Guest32Regs*) {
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
  if (src_vt == 8) {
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
      uint32_t bstr = alloc_bstr32_len(str_val.data(), static_cast<uint32_t>(str_val.size()));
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
    default: return 0x80020005u;
  }
  return 0;
}

uint32_t w32_VariantChangeTypeEx(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t va[4] = {a[0], a[1], a[3], a[4]};
  return w32_VariantChangeType(va, r);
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
    if (g[0] == 0xC2633B16u || g[0] == 0x6F6EA3A9u || g[0] == 0xF4769300u) {
      return audio::create_xaudio27_fx32(true, a[4]);
    }
    if (g[0] == 0xCAC1105Fu || g[0] == 0x4FC3B166u) {
      return audio::create_xaudio27_fx32(false, a[4]);
    }
    if (g[0] == 0xF414C260u) {
      return create_jscript_instance32(a[3], a[4]);
    }
    if (g[0] == 0xCACAF262u || g[0] == 0x317D06E8u) {
      return create_wic_factory32(a[4]);
    }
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
  reg32_custom("ole32.dll", "CoTaskMemAlloc",    1, w32_CoTaskMemAlloc);
  reg32_custom("ole32.dll", "CoTaskMemFree",     1, w32_CoTaskMemFree);
  reg32_custom("ole32.dll", "CoTaskMemRealloc",  2, w32_CoTaskMemRealloc);
  reg32_custom("ole32.dll", "CoCreateInstance",  5, w32_CoCreateInstance);
  reg32_custom("ole32.dll", "CoGetContextToken", 1, w32_CoGetContextToken);
  reg32_fwd("ole32.dll",    "CoGetApartmentType",2);
  reg32_fwd("ole32.dll",    "CoCreateGuid",      1);
  reg32_custom("ole32.dll", "PropVariantClear",  1, w32_PropVariantClear);

  reg32_custom("combase.dll", "CoTaskMemAlloc",    1, w32_CoTaskMemAlloc);
  reg32_custom("combase.dll", "CoTaskMemFree",     1, w32_CoTaskMemFree);
  reg32_custom("combase.dll", "CoGetContextToken", 1, w32_CoGetContextToken);
  reg32_fwd("combase.dll",    "CoInitializeEx",    2);
  reg32_fwd("combase.dll",    "CoUninitialize",    0);
  reg32_fwd("combase.dll",    "CoGetApartmentType",2);
  reg32_fwd("combase.dll",    "RoInitialize",      1);
  reg32_fwd("combase.dll",    "RoUninitialize",    0);

  auto reg_oa32 = [](const char* nm, const char* ord, uint32_t n, Custom32Fn f) {
    reg32_custom("oleaut32.dll", nm,  n, f);
    reg32_custom("oleaut32.dll", ord, n, f);
  };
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
  reg_oa32("LoadTypeLib",           "ord_161", 2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t { return load_typelib32(a[0], a[1]); });
  reg_oa32("VarCmp",                "ord_176", 4, w32_VarCmp);
  reg_oa32("SafeArrayCreateVector", "ord_411", 3, w32_SafeArrayCreateVector);
}

} // namespace urn::win32
