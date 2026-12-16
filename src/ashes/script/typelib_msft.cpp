#include "ashes/script/typelib_msft.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/wow32_bridge.hpp"
#include "ashes/gpu/wow32_d2d1_internal.hpp"
#include "cpu/win32_thunk.hpp"
#include "runtime/runtime.hpp"
#include "ashes/vfs/vfs.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {

constexpr uint32_t kSOk               = 0x00000000u;
constexpr uint32_t kENotImpl          = 0x80004001u;
constexpr uint32_t kENoInterface      = 0x80004002u;
constexpr uint32_t kEPointer          = 0x80004003u;
constexpr uint32_t kEInvalidArg       = 0x80070057u;
constexpr uint32_t kDispEUnknownName  = 0x80020006u;
constexpr uint32_t kDispEMemberNotFound = 0x80020003u;
constexpr uint32_t kTypeEElementNotFound = 0x8002802Bu;
constexpr uint32_t kTypeECantLoadLibrary = 0x80029C4Au;

struct Variant32 {
  uint16_t vt;
  uint16_t r1, r2, r3;
  uint8_t  data[8];
};
static_assert(sizeof(Variant32) == 16);

struct DispParams32 {
  uint32_t rgvarg32;
  uint32_t rgdispidNamedArgs32;
  uint32_t cArgs;
  uint32_t cNamedArgs;
};

struct MsftParam {
  uint16_t vt = 0;       // resolved base VARTYPE (or pointed-to VARTYPE if is_ptr)
  bool     is_ptr = false;
  uint32_t flags = 0;    // PARAMFLAG_FIN=1, FOUT=2, FRETVAL=8, FOPT=16
};

struct MsftFunc {
  std::string name;
  std::string name_lc;
  int32_t     memid = 0;
  uint16_t    vft = 0;
  uint16_t    invkind = 1; // 1=FUNC, 2=PROPERTYGET, 4=PROPERTYPUT
  uint16_t    nrargs = 0;
  uint16_t    nropt = 0;
  std::vector<MsftParam> params;
};

struct MsftTypeInfoData {
  uint32_t guid[4]{};
  uint32_t typekind = 0;
  std::string name;
  std::vector<MsftFunc> funcs;
  std::unordered_map<std::string, size_t> name_to_idx;
  std::unordered_map<int32_t, size_t> memid_to_idx;
};

struct TypeLib32;
struct TypeInfo32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  TypeLib32* lib = nullptr;
  size_t index = 0;
};

struct TypeLib32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  std::vector<MsftTypeInfoData> tis;
  std::vector<TypeInfo32*> ti_objs;
};

template <typename T>
T rd(const uint8_t* p, size_t off) {
  T v{};
  std::memcpy(&v, p + off, sizeof(T));
  return v;
}

std::string ascii_lc(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool guid_eq(uint32_t riid32, uint32_t d1, uint32_t d2, uint32_t d3, uint32_t d4) {
  if (!riid32) return false;
  const auto* g = static_cast<const uint32_t*>(p32(riid32));
  return g[0] == d1 && g[1] == d2 && g[2] == d3 && g[3] == d4;
}

uint16_t resolve_msft_dt(const uint8_t* blob, size_t len, uint32_t td_off, uint32_t td_len,
                         uint32_t dt, bool* out_is_ptr) {
  *out_is_ptr = false;
  if (dt & 0x80000000u) {
    return static_cast<uint16_t>(dt & 0x0FFFu);
  }
  if (td_off != 0xFFFFFFFFu && td_off + dt + 8 <= len && dt + 8 <= td_len) {
    uint16_t vt = rd<uint16_t>(blob, td_off + dt);
    if (vt == 26 /*VT_PTR*/ || vt == 27 /*VT_SAFEARRAY*/) {
      *out_is_ptr = true;
      uint32_t inner = rd<uint32_t>(blob, td_off + dt + 4);
      if (inner & 0x80000000u) return static_cast<uint16_t>(inner & 0x0FFFu);
      bool dummy = false;
      return resolve_msft_dt(blob, len, td_off, td_len, inner, &dummy);
    }
    return vt & 0x0FFFu;
  }
  return 0;
}

bool parse_msft_blob(const uint8_t* blob, size_t len, TypeLib32* out) {
  if (len < 0x60 || std::memcmp(blob, "MSFT\x02\x00\x01\x00", 8) != 0) return false;
  uint32_t varflags    = rd<uint32_t>(blob, 0x14);
  uint32_t nrtypeinfos = rd<uint32_t>(blob, 0x20);
  size_t hdr_end = (varflags & 0x100u) ? 0x50u : 0x54u;
  if (hdr_end + nrtypeinfos * 4 + 15 * 16 > len) return false;

  // Verify seg[0] offset sanity (handles optional lcid2 field)
  size_t seg_base = hdr_end + nrtypeinfos * 4;
  uint32_t seg0_off = rd<uint32_t>(blob, seg_base);
  if (seg0_off != seg_base + 15 * 16) {
    hdr_end = (hdr_end == 0x54u) ? 0x50u : 0x54u;
    seg_base = hdr_end + nrtypeinfos * 4;
  }
  if (seg_base + 15 * 16 > len) return false;

  uint32_t ti_offs_base = static_cast<uint32_t>(hdr_end);
  uint32_t seg_ti_off   = rd<uint32_t>(blob, seg_base + 0 * 16);
  uint32_t seg_guid_off = rd<uint32_t>(blob, seg_base + 5 * 16);
  uint32_t seg_name_off = rd<uint32_t>(blob, seg_base + 7 * 16);
  uint32_t seg_td_off   = rd<uint32_t>(blob, seg_base + 9 * 16);
  uint32_t seg_td_len   = rd<uint32_t>(blob, seg_base + 9 * 16 + 4);

  auto get_name = [&](uint32_t no) -> std::string {
    if (no == 0xFFFFFFFFu || seg_name_off == 0xFFFFFFFFu) return {};
    size_t o = static_cast<size_t>(seg_name_off) + no;
    if (o + 12 > len) return {};
    uint8_t nlen = blob[o + 8];
    if (o + 12 + nlen > len) return {};
    return std::string(reinterpret_cast<const char*>(blob + o + 12), nlen);
  };

  out->tis.resize(nrtypeinfos);
  for (uint32_t i = 0; i < nrtypeinfos; ++i) {
    uint32_t tio = rd<uint32_t>(blob, ti_offs_base + i * 4);
    size_t to = static_cast<size_t>(seg_ti_off) + tio;
    if (to + 100 > len) continue;

    MsftTypeInfoData& td = out->tis[i];
    uint32_t tk      = rd<uint32_t>(blob, to + 0x00);
    uint32_t memoff  = rd<uint32_t>(blob, to + 0x04);
    uint32_t celem   = rd<uint32_t>(blob, to + 0x18);
    uint32_t guid_o  = rd<uint32_t>(blob, to + 0x2C);
    uint32_t name_o  = rd<uint32_t>(blob, to + 0x34);

    td.typekind = tk & 0xFu;
    td.name = get_name(name_o);
    if (guid_o != 0xFFFFFFFFu && seg_guid_off != 0xFFFFFFFFu &&
        static_cast<size_t>(seg_guid_off) + guid_o + 16 <= len) {
      std::memcpy(td.guid, blob + seg_guid_off + guid_o, 16);
    }

    uint16_t cf = static_cast<uint16_t>(celem & 0xFFFFu);
    if (cf > 0 && memoff != 0xFFFFFFFFu && memoff + 4 <= len) {
      uint32_t cb = rd<uint32_t>(blob, memoff);
      size_t arr_start = static_cast<size_t>(memoff) + 4 + cb;
      if (arr_start + cf * 8 <= len) {
        td.funcs.reserve(cf);
        size_t pos = static_cast<size_t>(memoff) + 4;
        for (uint16_t f = 0; f < cf; ++f) {
          if (pos + 24 > arr_start) break;
          uint16_t recsize = rd<uint16_t>(blob, pos + 0);
          uint16_t vft     = rd<uint16_t>(blob, pos + 12);
          uint32_t fk      = rd<uint32_t>(blob, pos + 16);
          uint16_t nrargs  = rd<uint16_t>(blob, pos + 20);
          uint16_t nropt   = rd<uint16_t>(blob, pos + 22);
          if (recsize < 24 || pos + recsize > arr_start) break;

          MsftFunc fn;
          fn.memid   = rd<int32_t>(blob, arr_start + f * 4);
          fn.name    = get_name(rd<uint32_t>(blob, arr_start + cf * 4 + f * 4));
          fn.name_lc = ascii_lc(fn.name);
          fn.vft     = vft;
          fn.invkind = static_cast<uint16_t>((fk >> 3) & 0xFu);
          if (fn.invkind == 0) fn.invkind = 1;
          fn.nrargs  = nrargs;
          fn.nropt   = nropt;

          if (nrargs > 0 && pos + recsize >= pos + 24 + nrargs * 12) {
            size_t pbase = pos + recsize - nrargs * 12;
            fn.params.reserve(nrargs);
            for (uint16_t a = 0; a < nrargs; ++a) {
              uint32_t pdt    = rd<uint32_t>(blob, pbase + a * 12 + 0);
              uint32_t pflags = rd<uint32_t>(blob, pbase + a * 12 + 8);
              MsftParam mp;
              mp.is_ptr = false;
              mp.vt = resolve_msft_dt(blob, len, seg_td_off, seg_td_len, pdt, &mp.is_ptr);
              mp.flags = pflags;
              fn.params.push_back(mp);
            }
          }
          td.name_to_idx[fn.name_lc] = td.funcs.size();
          td.memid_to_idx[fn.memid]  = td.funcs.size();
          td.funcs.push_back(std::move(fn));
          pos += recsize;
        }
      }
    }
  }
  return true;
}

uint32_t get_vtbl_typelib32();
uint32_t get_vtbl_typeinfo32();

// --- ITypeInfo32 ---
uint32_t ti_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return kEPointer;
  if (guid_eq(a[1], 0, 0, 0x000000C0u, 0x46000000u) ||
      guid_eq(a[1], 0x00020401u, 0, 0x000000C0u, 0x46000000u)) {
    static_cast<TypeInfo32*>(p32(a[0]))->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = a[0];
    return kSOk;
  }
  *static_cast<uint32_t*>(p32(a[2])) = 0;
  return kENoInterface;
}
uint32_t ti_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<TypeInfo32*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t ti_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ti = static_cast<TypeInfo32*>(p32(a[0]));
  return ti->refs.fetch_sub(1) - 1;
}
uint32_t ti_NotImpl(const uint32_t*, cpu::Guest32Regs*) { return kENotImpl; }
uint32_t ti_Noop(const uint32_t*, cpu::Guest32Regs*) { return kSOk; }

uint32_t ti_GetIDsOfNames(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ti = static_cast<TypeInfo32*>(p32(a[0]));
  if (!a[1] || !a[3] || a[2] == 0) return kEInvalidArg;
  const auto& td = ti->lib->tis[ti->index];
  const auto* rgsz = static_cast<const uint32_t*>(p32(a[1]));
  auto* rgmemid = static_cast<int32_t*>(p32(a[3]));
  std::string nm = ascii_lc(utf::utf16_to_utf8(static_cast<const char16_t*>(p32(rgsz[0]))));
  auto it = td.name_to_idx.find(nm);
  if (it == td.name_to_idx.end()) {
    rgmemid[0] = -1;
    return kDispEUnknownName;
  }
  rgmemid[0] = td.funcs[it->second].memid;
  for (uint32_t i = 1; i < a[2]; ++i) rgmemid[i] = -1;
  return kSOk;
}

uint32_t variant_to_arg32(const Variant32* v, uint16_t target_vt) {
  if (!v) return 0;
  uint16_t vt = v->vt;
  switch (target_vt) {
    case 2 /*VT_I2*/:
    case 3 /*VT_I4*/:
    case 18 /*VT_UI2*/:
    case 19 /*VT_UI4*/:
    case 22 /*VT_INT*/:
    case 23 /*VT_UINT*/: {
      if (vt == 3 || vt == 19) { uint32_t x = 0; std::memcpy(&x, v->data, 4); return x; }
      if (vt == 2 || vt == 18) { int16_t x = 0; std::memcpy(&x, v->data, 2); return static_cast<uint32_t>(static_cast<int32_t>(x)); }
      if (vt == 5) { double d = 0; std::memcpy(&d, v->data, 8); return static_cast<uint32_t>(static_cast<int32_t>(d)); }
      if (vt == 4) { float f = 0; std::memcpy(&f, v->data, 4); return static_cast<uint32_t>(static_cast<int32_t>(f)); }
      if (vt == 11) { int16_t b = 0; std::memcpy(&b, v->data, 2); return b ? 1u : 0u; }
      return 0;
    }
    case 11 /*VT_BOOL*/: {
      if (vt == 11) { int16_t b = 0; std::memcpy(&b, v->data, 2); return b ? 0xFFFFFFFFu : 0u; }
      if (vt == 3) { int32_t x = 0; std::memcpy(&x, v->data, 4); return x ? 0xFFFFFFFFu : 0u; }
      return 0;
    }
    case 4 /*VT_R4*/: {
      float f = 0.0f;
      if (vt == 4) std::memcpy(&f, v->data, 4);
      else if (vt == 5) { double d = 0; std::memcpy(&d, v->data, 8); f = static_cast<float>(d); }
      else if (vt == 3) { int32_t x = 0; std::memcpy(&x, v->data, 4); f = static_cast<float>(x); }
      uint32_t bits = 0; std::memcpy(&bits, &f, 4);
      return bits;
    }
    case 8 /*VT_BSTR*/:
    case 9 /*VT_DISPATCH*/:
    case 13 /*VT_UNKNOWN*/:
    default: {
      uint32_t p = 0;
      std::memcpy(&p, v->data, 4);
      return p;
    }
  }
}

uint32_t ti_Invoke(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT Invoke(PVOID pvInstance, MEMBERID memid, WORD wFlags, DISPPARAMS* pDispParams,
  //                VARIANT* pVarResult, EXCEPINFO* pExcepInfo, UINT* puArgErr)
  auto* ti = static_cast<TypeInfo32*>(p32(a[0]));
  uint32_t pvInst = a[1];
  int32_t memid = static_cast<int32_t>(a[2]);
  if (!pvInst) return kEInvalidArg;
  const auto& td = ti->lib->tis[ti->index];
  auto it = td.memid_to_idx.find(memid);
  if (it == td.memid_to_idx.end()) return kDispEMemberNotFound;
  const MsftFunc& fn = td.funcs[it->second];

  uint32_t vtbl = *static_cast<const uint32_t*>(p32(pvInst));
  if (!vtbl) return kEPointer;
  uint32_t method_va = static_cast<const uint32_t*>(p32(vtbl))[fn.vft / 4];
  if (!method_va) return kENotImpl;

  const auto* dp = a[4] ? static_cast<const DispParams32*>(p32(a[4])) : nullptr;
  uint32_t cArgs = dp ? dp->cArgs : 0;
  const auto* vargs = (dp && dp->rgvarg32) ? static_cast<const Variant32*>(p32(dp->rgvarg32)) : nullptr;

  std::vector<uint32_t> call_args;
  call_args.push_back(pvInst);

  bool has_retval = false;
  uint16_t ret_vt = 0;
  uint8_t* ret_buf = nullptr;
  uint32_t in_idx = 0;

  for (size_t i = 0; i < fn.params.size(); ++i) {
    const MsftParam& mp = fn.params[i];
    if (mp.flags & 8u /*PARAMFLAG_FRETVAL*/) {
      has_retval = true;
      ret_vt = mp.vt;
      ret_buf = static_cast<uint8_t*>(low32_calloc(1, 16));
      call_args.push_back(to32(ret_buf));
      continue;
    }
    const Variant32* v = (vargs && in_idx < cArgs) ? &vargs[cArgs - 1 - in_idx] : nullptr;
    ++in_idx;
    if (mp.vt == 5 /*VT_R8*/ && !mp.is_ptr) {
      double d = 0.0;
      if (v) {
        if (v->vt == 5) std::memcpy(&d, v->data, 8);
        else if (v->vt == 3) { int32_t x = 0; std::memcpy(&x, v->data, 4); d = static_cast<double>(x); }
        else if (v->vt == 4) { float f = 0; std::memcpy(&f, v->data, 4); d = static_cast<double>(f); }
      }
      uint32_t lo = 0, hi = 0;
      std::memcpy(&lo, reinterpret_cast<const uint8_t*>(&d), 4);
      std::memcpy(&hi, reinterpret_cast<const uint8_t*>(&d) + 4, 4);
      call_args.push_back(lo);
      call_args.push_back(hi);
    } else if (mp.vt == 12 /*VT_VARIANT*/ && !mp.is_ptr) {
      uint32_t words[4]{};
      if (v) std::memcpy(words, v, 16);
      for (int w = 0; w < 4; ++w) call_args.push_back(words[w]);
    } else {
      call_args.push_back(variant_to_arg32(v, mp.vt));
    }
  }

  uint32_t hr = cpu::call_guest32(method_va, call_args.data(), static_cast<uint32_t>(call_args.size()));

  if (hr == 0 && has_retval && ret_buf && a[5]) {
    auto* vr = static_cast<Variant32*>(p32(a[5]));
    std::memset(vr, 0, sizeof(*vr));
    if (ret_vt == 12 /*VT_VARIANT*/) {
      std::memcpy(vr, ret_buf, 16);
    } else if (ret_vt == 5 /*VT_R8*/) {
      vr->vt = 5;
      std::memcpy(vr->data, ret_buf, 8);
    } else if (ret_vt == 4 /*VT_R4*/) {
      vr->vt = 4;
      std::memcpy(vr->data, ret_buf, 4);
    } else if (ret_vt == 11 /*VT_BOOL*/) {
      vr->vt = 11;
      std::memcpy(vr->data, ret_buf, 2);
    } else {
      vr->vt = ret_vt ? ret_vt : 3 /*VT_I4*/;
      std::memcpy(vr->data, ret_buf, 4);
    }
  }
  if (ret_buf) low32_free(ret_buf);
  return hr;
}

uint32_t get_vtbl_typeinfo32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = d2d32::build_com_vtbl32("oleaut32.dll", "ITypeInfo", 22, {
      {0,  {3, ti_QI}},
      {1,  {1, ti_AddRef}},
      {2,  {1, ti_Release}},
      {3,  {2, ti_NotImpl}},
      {4,  {2, ti_NotImpl}},
      {5,  {3, ti_NotImpl}},
      {6,  {3, ti_NotImpl}},
      {7,  {5, ti_NotImpl}},
      {8,  {3, ti_NotImpl}},
      {9,  {3, ti_NotImpl}},
      {10, {4, ti_GetIDsOfNames}},
      {11, {8, ti_Invoke}},
      {12, {6, ti_NotImpl}},
      {13, {6, ti_NotImpl}},
      {14, {3, ti_NotImpl}},
      {15, {4, ti_NotImpl}},
      {16, {4, ti_NotImpl}},
      {17, {3, ti_NotImpl}},
      {18, {3, ti_NotImpl}},
      {19, {2, ti_Noop}},
      {20, {2, ti_Noop}},
      {21, {2, ti_Noop}},
    });
  }
  return s_v;
}

// --- ITypeLib32 ---
uint32_t tl_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return kEPointer;
  if (guid_eq(a[1], 0, 0, 0x000000C0u, 0x46000000u) ||
      guid_eq(a[1], 0x00020402u, 0, 0x000000C0u, 0x46000000u)) {
    static_cast<TypeLib32*>(p32(a[0]))->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = a[0];
    return kSOk;
  }
  *static_cast<uint32_t*>(p32(a[2])) = 0;
  return kENoInterface;
}
uint32_t tl_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<TypeLib32*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t tl_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* tl = static_cast<TypeLib32*>(p32(a[0]));
  uint32_t r = tl->refs.fetch_sub(1) - 1;
  if (r == 0) {
    for (auto* ti : tl->ti_objs) {
      if (ti) { ti->~TypeInfo32(); low32_free(ti); }
    }
    tl->~TypeLib32();
    low32_free(tl);
  }
  return r;
}
uint32_t tl_GetTypeInfoCount(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<TypeLib32*>(p32(a[0]))->tis.size());
}
uint32_t tl_GetTypeInfo(const uint32_t* a, cpu::Guest32Regs*) {
  auto* tl = static_cast<TypeLib32*>(p32(a[0]));
  if (!a[2]) return kEPointer;
  if (a[1] >= tl->ti_objs.size()) {
    *static_cast<uint32_t*>(p32(a[2])) = 0;
    return kTypeEElementNotFound;
  }
  TypeInfo32* ti = tl->ti_objs[a[1]];
  ti->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = to32(ti);
  return kSOk;
}
uint32_t tl_GetTypeInfoType(const uint32_t* a, cpu::Guest32Regs*) {
  auto* tl = static_cast<TypeLib32*>(p32(a[0]));
  if (!a[2]) return kEPointer;
  if (a[1] >= tl->tis.size()) return kTypeEElementNotFound;
  *static_cast<uint32_t*>(p32(a[2])) = tl->tis[a[1]].typekind;
  return kSOk;
}
uint32_t tl_GetTypeInfoOfGuid(const uint32_t* a, cpu::Guest32Regs*) {
  auto* tl = static_cast<TypeLib32*>(p32(a[0]));
  if (!a[1] || !a[2]) return kEPointer;
  const auto* g = static_cast<const uint32_t*>(p32(a[1]));
  for (size_t i = 0; i < tl->tis.size(); ++i) {
    if (std::memcmp(tl->tis[i].guid, g, 16) == 0) {
      TypeInfo32* ti = tl->ti_objs[i];
      ti->refs.fetch_add(1);
      *static_cast<uint32_t*>(p32(a[2])) = to32(ti);
      return kSOk;
    }
  }
  *static_cast<uint32_t*>(p32(a[2])) = 0;
  return kTypeEElementNotFound;
}
uint32_t tl_NotImpl(const uint32_t*, cpu::Guest32Regs*) { return kENotImpl; }
uint32_t tl_Noop(const uint32_t*, cpu::Guest32Regs*) { return kSOk; }

uint32_t get_vtbl_typelib32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = d2d32::build_com_vtbl32("oleaut32.dll", "ITypeLib", 13, {
      {0,  {3, tl_QI}},
      {1,  {1, tl_AddRef}},
      {2,  {1, tl_Release}},
      {3,  {1, tl_GetTypeInfoCount}},
      {4,  {3, tl_GetTypeInfo}},
      {5,  {3, tl_GetTypeInfoType}},
      {6,  {3, tl_GetTypeInfoOfGuid}},
      {7,  {2, tl_NotImpl}},
      {8,  {2, tl_NotImpl}},
      {9,  {6, tl_NotImpl}},
      {10, {4, tl_NotImpl}},
      {11, {6, tl_NotImpl}},
      {12, {2, tl_Noop}},
    });
  }
  return s_v;
}

} // namespace

uint32_t load_typelib32(uint32_t szFile32, uint32_t pptlib32) {
  if (!pptlib32) return kEPointer;
  *static_cast<uint32_t*>(p32(pptlib32)) = 0;
  if (!szFile32) return kEInvalidArg;

  std::string win_path = utf::utf16_to_utf8(static_cast<const char16_t*>(p32(szFile32)));
  auto host_p = Runtime::instance().vfs.to_host_path(win_path, false);
  std::ifstream f(host_p, std::ios::binary | std::ios::ate);
  if (!f) {
    URN_WARN("oleaut32", "LoadTypeLib('%s') -> cannot open", win_path.c_str());
    return kTypeECantLoadLibrary;
  }
  size_t sz = static_cast<size_t>(f.tellg());
  std::vector<uint8_t> raw(sz);
  f.seekg(0, std::ios::beg);
  f.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(sz));

  static const uint8_t kMsftSig[8] = {'M','S','F','T',0x02,0x00,0x01,0x00};
  auto it = std::search(raw.begin(), raw.end(), std::begin(kMsftSig), std::end(kMsftSig));
  if (it == raw.end()) {
    URN_WARN("oleaut32", "LoadTypeLib('%s') -> no MSFT TypeLib found", win_path.c_str());
    return kTypeECantLoadLibrary;
  }
  size_t off = static_cast<size_t>(it - raw.begin());

  auto* tl = new (low32_calloc(1, sizeof(TypeLib32))) TypeLib32();
  tl->vtbl32 = get_vtbl_typelib32();
  if (!parse_msft_blob(raw.data() + off, raw.size() - off, tl)) {
    tl->~TypeLib32();
    low32_free(tl);
    return kTypeECantLoadLibrary;
  }
  tl->ti_objs.resize(tl->tis.size(), nullptr);
  for (size_t i = 0; i < tl->tis.size(); ++i) {
    auto* ti = new (low32_calloc(1, sizeof(TypeInfo32))) TypeInfo32();
    ti->vtbl32 = get_vtbl_typeinfo32();
    ti->lib = tl;
    ti->index = i;
    tl->ti_objs[i] = ti;
  }
  *static_cast<uint32_t*>(p32(pptlib32)) = to32(tl);
  URN_INFO("oleaut32", "LoadTypeLib('%s') -> loaded %zu TypeInfos", win_path.c_str(), tl->tis.size());
  return kSOk;
}

} // namespace urn::win32
