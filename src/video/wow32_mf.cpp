#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/win32_types.hpp"
#include "cpu/win32_thunk.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {

struct MfAttrVal {
  uint32_t type = 0; // 19=UINT32, 21=UINT64, 5=DOUBLE, 72=GUID, 31=STRING
  uint64_t u64 = 0;
  uint8_t  guid[16]{};
  std::u16string str;
};

struct MfObj32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  std::mutex mtx;
  std::unordered_map<std::string, MfAttrVal> attrs;
  // AsyncResult fields
  uint32_t obj32 = 0;
  uint32_t cb32 = 0;
  uint32_t state32 = 0;
  uint32_t status = 0;
  // Topology / Node fields
  uint32_t node_type = 0;
  std::vector<uint32_t> nodes;
};

std::string guid_key(uint32_t pguid32) {
  if (!pguid32) return {};
  return std::string(static_cast<const char*>(p32(pguid32)), 16);
}

uint32_t mf_build_vtbl(const char* tag, int slots,
                       const std::vector<std::pair<int, std::pair<uint32_t, Custom32Fn>>>& methods) {
  auto* v = static_cast<uint32_t*>(low32_calloc(static_cast<size_t>(slots), sizeof(uint32_t)));
  for (int i = 0; i < slots; ++i) {
    std::string nm = std::string("__mf32_") + tag + "_s" + std::to_string(i);
    v[i] = to32(resolve_wow32_import("mfplat.dll", nm, 0, false, true));
  }
  for (const auto& [slot, spec] : methods) {
    std::string nm = std::string("__mf32_") + tag + "_m" + std::to_string(slot);
    reg32_custom("mfplat.dll", nm, spec.first, spec.second);
    v[slot] = to32(resolve_wow32_import("mfplat.dll", nm, 0, false, true));
  }
  return to32(v);
}

uint32_t mf_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  auto* o = static_cast<MfObj32*>(p32(a[0]));
  o->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t mf_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<MfObj32*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t mf_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = static_cast<MfObj32*>(p32(a[0]));
  uint32_t r = o->refs.fetch_sub(1) - 1;
  if (r == 0) { o->~MfObj32(); low32_free(o); }
  return r;
}
uint32_t mf_ok0(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t mf_notimpl(const uint32_t*, cpu::Guest32Regs*) { return 0x80004001u; }

// IMFAttributes (slots 3..32)
uint32_t mfa_GetUINT32(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = static_cast<MfObj32*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(o->mtx);
  auto it = o->attrs.find(guid_key(a[1]));
  if (it == o->attrs.end()) return 0xC00D36E6u; // MF_E_ATTRIBUTENOTFOUND
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = static_cast<uint32_t>(it->second.u64);
  return 0;
}
uint32_t mfa_GetUINT64(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = static_cast<MfObj32*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(o->mtx);
  auto it = o->attrs.find(guid_key(a[1]));
  if (it == o->attrs.end()) return 0xC00D36E6u;
  if (a[2]) std::memcpy(p32(a[2]), &it->second.u64, 8);
  return 0;
}
uint32_t mfa_GetGUID(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = static_cast<MfObj32*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(o->mtx);
  auto it = o->attrs.find(guid_key(a[1]));
  if (it == o->attrs.end()) return 0xC00D36E6u;
  if (a[2]) std::memcpy(p32(a[2]), it->second.guid, 16);
  return 0;
}
uint32_t mfa_SetUINT32(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = static_cast<MfObj32*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(o->mtx);
  auto& v = o->attrs[guid_key(a[1])];
  v.type = 19; v.u64 = a[2];
  return 0;
}
uint32_t mfa_SetUINT64(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = static_cast<MfObj32*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(o->mtx);
  auto& v = o->attrs[guid_key(a[1])];
  v.type = 21; v.u64 = (static_cast<uint64_t>(a[3]) << 32) | a[2];
  return 0;
}
uint32_t mfa_SetGUID(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = static_cast<MfObj32*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(o->mtx);
  auto& v = o->attrs[guid_key(a[1])];
  v.type = 72;
  if (a[2]) std::memcpy(v.guid, p32(a[2]), 16);
  return 0;
}
uint32_t mfa_SetString(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = static_cast<MfObj32*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(o->mtx);
  auto& v = o->attrs[guid_key(a[1])];
  v.type = 31;
  if (a[2]) { auto* ws = static_cast<LPCWSTR>(p32(a[2])); v.str.assign(ws, w16len(ws)); }
  return 0;
}

uint32_t get_vtbl_mf_attrs() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = mf_build_vtbl("attrs", 33, {
      {0,{3,mf_QI}}, {1,{1,mf_AddRef}}, {2,{1,mf_Release}},
      {7,{3,mfa_GetUINT32}}, {8,{3,mfa_GetUINT64}}, {10,{3,mfa_GetGUID}},
      {21,{3,mfa_SetUINT32}}, {22,{4,mfa_SetUINT64}}, {24,{3,mfa_SetGUID}}, {25,{3,mfa_SetString}},
    });
  }
  return s_v;
}

// IMFAsyncResult (slots 3..7)
uint32_t mfar_GetState(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = static_cast<MfObj32*>(p32(a[0]));
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = o->state32;
  return o->state32 ? 0u : 0x80004003u;
}
uint32_t mfar_GetStatus(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<MfObj32*>(p32(a[0]))->status;
}
uint32_t mfar_SetStatus(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<MfObj32*>(p32(a[0]))->status = a[1];
  return 0;
}
uint32_t mfar_GetObject(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = static_cast<MfObj32*>(p32(a[0]));
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = o->obj32;
  return o->obj32 ? 0u : 0x80004003u;
}
uint32_t mfar_GetStateNoAddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<MfObj32*>(p32(a[0]))->state32;
}

uint32_t get_vtbl_mf_async() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = mf_build_vtbl("async", 8, {
      {0,{3,mf_QI}}, {1,{1,mf_AddRef}}, {2,{1,mf_Release}},
      {3,{2,mfar_GetState}}, {4,{1,mfar_GetStatus}}, {5,{2,mfar_SetStatus}},
      {6,{2,mfar_GetObject}}, {7,{1,mfar_GetStateNoAddRef}},
    });
  }
  return s_v;
}

// Exact SDK-matched vtables for IMFSourceResolver, IMFMediaSession, IMFTopology, IMFTopologyNode
uint32_t mfsr_CreateOutNull(const uint32_t* a, int out1, int out2) {
  if (out1 >= 0 && a[out1]) *static_cast<uint32_t*>(p32(a[out1])) = 0;
  if (out2 >= 0 && a[out2]) *static_cast<uint32_t*>(p32(a[out2])) = 0;
  return 0xC00D36C4u; // MF_E_UNSUPPORTED_BYTESTREAM_TYPE
}
uint32_t mfsr_CreateObjectFromURL(const uint32_t* a, cpu::Guest32Regs*)        { return mfsr_CreateOutNull(a, 4, 5); }
uint32_t mfsr_CreateObjectFromByteStream(const uint32_t* a, cpu::Guest32Regs*) { return mfsr_CreateOutNull(a, 5, 6); }
uint32_t mfsr_BeginFromURL(const uint32_t* a, cpu::Guest32Regs*)               { return mfsr_CreateOutNull(a, 5, -1); }
uint32_t mfsr_EndCreate(const uint32_t* a, cpu::Guest32Regs*)                  { return mfsr_CreateOutNull(a, 2, 3); }
uint32_t mfsr_BeginFromByteStream(const uint32_t* a, cpu::Guest32Regs*)        { return mfsr_CreateOutNull(a, 6, -1); }

uint32_t get_vtbl_mf_srcres() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = mf_build_vtbl("srcres", 10, {
      {0,{3,mf_QI}}, {1,{1,mf_AddRef}}, {2,{1,mf_Release}},
      {3,{6,mfsr_CreateObjectFromURL}},
      {4,{7,mfsr_CreateObjectFromByteStream}},
      {5,{7,mfsr_BeginFromURL}},
      {6,{4,mfsr_EndCreate}},
      {7,{8,mfsr_BeginFromByteStream}},
      {8,{4,mfsr_EndCreate}},
      {9,{2,mf_ok0}},
    });
  }
  return s_v;
}

uint32_t get_vtbl_mf_sess() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = mf_build_vtbl("sess", 17, {
      {0,{3,mf_QI}}, {1,{1,mf_AddRef}}, {2,{1,mf_Release}},
      {3,{3,mf_notimpl}}, // GetEvent
      {4,{3,mf_notimpl}}, // BeginGetEvent
      {5,{3,mf_notimpl}}, // EndGetEvent
      {6,{5,mf_ok0}},     // QueueEvent
      {7,{3,mf_ok0}},     // SetTopology
      {8,{1,mf_ok0}},     // ClearTopologies
      {9,{3,mf_ok0}},     // Start
      {10,{1,mf_ok0}},    // Pause
      {11,{1,mf_ok0}},    // Stop
      {12,{1,mf_ok0}},    // Close
      {13,{1,mf_ok0}},    // Shutdown
      {14,{2,mf_notimpl}},// GetClock
      {15,{2,mf_ok0}},    // GetSessionCapabilities
      {16,{5,mf_notimpl}},// GetFullTopology
    });
  }
  return s_v;
}

uint32_t mftopo_AddNode(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = static_cast<MfObj32*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(o->mtx);
  if (a[1]) o->nodes.push_back(a[1]);
  return 0;
}
uint32_t mftopo_GetNodeCount(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = static_cast<MfObj32*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(o->mtx);
  if (a[1]) *static_cast<uint16_t*>(p32(a[1])) = static_cast<uint16_t>(o->nodes.size());
  return 0;
}
uint32_t mftopo_GetNode(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = static_cast<MfObj32*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(o->mtx);
  if (!a[2] || a[1] >= o->nodes.size()) return 0x80070057u;
  uint32_t n = o->nodes[a[1]];
  static_cast<MfObj32*>(p32(n))->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = n;
  return 0;
}

uint32_t get_vtbl_mf_topo() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = mf_build_vtbl("topo", 43, {
      {0,{3,mf_QI}}, {1,{1,mf_AddRef}}, {2,{1,mf_Release}},
      {7,{3,mfa_GetUINT32}}, {8,{3,mfa_GetUINT64}}, {10,{3,mfa_GetGUID}},
      {21,{3,mfa_SetUINT32}}, {22,{4,mfa_SetUINT64}}, {24,{3,mfa_SetGUID}}, {25,{3,mfa_SetString}},
      {34,{2,mftopo_AddNode}}, {35,{2,mf_ok0}}, {36,{2,mftopo_GetNodeCount}},
      {37,{3,mftopo_GetNode}}, {38,{1,mf_ok0}},
    });
  }
  return s_v;
}

uint32_t mftnode_SetObject(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<MfObj32*>(p32(a[0]))->obj32 = a[1];
  return 0;
}
uint32_t mftnode_GetObject(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = static_cast<MfObj32*>(p32(a[0]));
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = o->obj32;
  return o->obj32 ? 0u : 0x80004005u;
}
uint32_t mftnode_GetNodeType(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = static_cast<MfObj32*>(p32(a[0]))->node_type;
  return 0;
}

uint32_t get_vtbl_mf_tnode() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = mf_build_vtbl("tnode", 49, {
      {0,{3,mf_QI}}, {1,{1,mf_AddRef}}, {2,{1,mf_Release}},
      {7,{3,mfa_GetUINT32}}, {8,{3,mfa_GetUINT64}}, {10,{3,mfa_GetGUID}},
      {21,{3,mfa_SetUINT32}}, {22,{4,mfa_SetUINT64}}, {24,{3,mfa_SetGUID}}, {25,{3,mfa_SetString}},
      {33,{2,mftnode_SetObject}}, {34,{2,mftnode_GetObject}}, {35,{2,mftnode_GetNodeType}},
      {40,{4,mf_ok0}}, {41,{2,mf_ok0}},
    });
  }
  return s_v;
}

MfObj32* alloc_mf_obj(uint32_t vtbl) {
  auto* o = new (low32_calloc(1, sizeof(MfObj32))) MfObj32();
  o->vtbl32 = vtbl;
  return o;
}

// ---------------------------------------------------------------------------
// mfplat.dll (10 functions)
// ---------------------------------------------------------------------------
uint32_t w32_MFStartup(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t w32_MFShutdown(const uint32_t*, cpu::Guest32Regs*) { return 0; }

uint32_t w32_MFCreateAttributes(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0x80070057u;
  *static_cast<uint32_t*>(p32(a[0])) = to32(alloc_mf_obj(get_vtbl_mf_attrs()));
  return 0;
}

uint32_t w32_MFCreateAsyncResult(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT MFCreateAsyncResult(IUnknown* punkObj, IMFAsyncCallback* pCb, IUnknown* punkState, IMFAsyncResult** ppRes)
  if (!a[3]) return 0x80070057u;
  auto* o = alloc_mf_obj(get_vtbl_mf_async());
  o->obj32 = a[0]; o->cb32 = a[1]; o->state32 = a[2];
  *static_cast<uint32_t*>(p32(a[3])) = to32(o);
  return 0;
}

uint32_t w32_MFCreateSourceResolver(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0x80070057u;
  *static_cast<uint32_t*>(p32(a[0])) = to32(alloc_mf_obj(get_vtbl_mf_srcres()));
  return 0;
}

uint32_t w32_MFAllocateWorkQueue(const uint32_t* a, cpu::Guest32Regs*) {
  static std::atomic<uint32_t> s_q{1};
  if (a[0]) *static_cast<uint32_t*>(p32(a[0])) = s_q.fetch_add(1);
  return 0;
}
uint32_t w32_MFUnlockWorkQueue(const uint32_t*, cpu::Guest32Regs*) { return 0; }

uint32_t w32_MFInvokeCallback(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0x80070057u;
  auto* ar = static_cast<MfObj32*>(p32(a[0]));
  if (ar->cb32) {
    // IMFAsyncCallback::Invoke is slot 4 (this, pAsyncResult)
    uint32_t vtbl = *static_cast<uint32_t*>(p32(ar->cb32));
    uint32_t invoke_fn = static_cast<uint32_t*>(p32(vtbl))[4];
    uint32_t args[2] = {ar->cb32, a[0]};
    return cpu::call_guest32(invoke_fn, args, 2);
  }
  return 0;
}

uint32_t w32_MFPutWorkItem(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT MFPutWorkItem(DWORD dwQueue, IMFAsyncCallback* pCb, IUnknown* pState)
  if (!a[1]) return 0x80070057u;
  auto* ar = alloc_mf_obj(get_vtbl_mf_async());
  ar->cb32 = a[1]; ar->state32 = a[2];
  uint32_t ar32 = to32(ar);
  uint32_t args[1] = {ar32};
  w32_MFInvokeCallback(args, nullptr);
  return 0;
}

uint32_t w32_MFFrameRateToAverageTimePerFrame(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT MFFrameRateToAverageTimePerFrame(UINT32 unNumerator, UINT32 unDenominator, UINT64* punAvgTimePerFrame)
  if (!a[2] || a[0] == 0) return 0x80070057u;
  uint64_t avg = (10000000ULL * static_cast<uint64_t>(a[1])) / static_cast<uint64_t>(a[0]);
  std::memcpy(p32(a[2]), &avg, 8);
  return 0;
}

// ---------------------------------------------------------------------------
// mf.dll (5 functions)
// ---------------------------------------------------------------------------
uint32_t w32_MFCreateMediaSession(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  *static_cast<uint32_t*>(p32(a[1])) = to32(alloc_mf_obj(get_vtbl_mf_sess()));
  return 0;
}

uint32_t w32_MFCreateTopology(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0x80070057u;
  *static_cast<uint32_t*>(p32(a[0])) = to32(alloc_mf_obj(get_vtbl_mf_topo()));
  return 0;
}

uint32_t w32_MFCreateTopologyNode(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  auto* o = alloc_mf_obj(get_vtbl_mf_tnode());
  o->node_type = a[0];
  *static_cast<uint32_t*>(p32(a[1])) = to32(o);
  return 0;
}

uint32_t w32_MFCreateAudioRendererActivate(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0x80070057u;
  *static_cast<uint32_t*>(p32(a[0])) = to32(alloc_mf_obj(get_vtbl_mf_attrs()));
  return 0;
}

uint32_t w32_MFCreateVideoRendererActivate(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  *static_cast<uint32_t*>(p32(a[1])) = to32(alloc_mf_obj(get_vtbl_mf_attrs()));
  return 0;
}

// ---------------------------------------------------------------------------
// propsys.dll (1 function): PropVariantToDouble
// ---------------------------------------------------------------------------
uint32_t w32_PropVariantToDouble(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0x80070057u;
  const auto* pv = static_cast<const uint8_t*>(p32(a[0]));
  uint16_t vt = 0;
  std::memcpy(&vt, pv, 2);
  double val = 0.0;
  switch (vt) {
    case 5 /*VT_R8*/:   std::memcpy(&val, pv + 8, 8); break;
    case 4 /*VT_R4*/:   { float f = 0; std::memcpy(&f, pv + 8, 4); val = f; break; }
    case 3 /*VT_I4*/:   { int32_t i = 0; std::memcpy(&i, pv + 8, 4); val = i; break; }
    case 19 /*VT_UI4*/: { uint32_t u = 0; std::memcpy(&u, pv + 8, 4); val = u; break; }
    case 20 /*VT_I8*/:  { int64_t i = 0; std::memcpy(&i, pv + 8, 8); val = static_cast<double>(i); break; }
    case 21 /*VT_UI8*/: { uint64_t u = 0; std::memcpy(&u, pv + 8, 8); val = static_cast<double>(u); break; }
    case 2 /*VT_I2*/:   { int16_t i = 0; std::memcpy(&i, pv + 8, 2); val = i; break; }
    case 11 /*VT_BOOL*/:{ int16_t b = 0; std::memcpy(&b, pv + 8, 2); val = b ? 1.0 : 0.0; break; }
    case 31 /*VT_LPWSTR*/: {
      uint32_t p = 0; std::memcpy(&p, pv + 8, 4);
      if (p) {
        auto* ws = static_cast<LPCWSTR>(p32(p));
        val = std::strtod(utf::utf16_to_utf8(std::u16string_view(ws, w16len(ws))).c_str(), nullptr);
      }
      break;
    }
    default: break;
  }
  std::memcpy(p32(a[1]), &val, 8);
  return 0;
}

uint32_t w32_PropVariantToInt64(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0x80070057u;
  const auto* pv = static_cast<const uint8_t*>(p32(a[0]));
  uint16_t vt = 0;
  std::memcpy(&vt, pv, 2);
  int64_t val = 0;
  switch (vt) {
    case 20 /*VT_I8*/:   std::memcpy(&val, pv + 8, 8); break;
    case 21 /*VT_UI8*/:  std::memcpy(&val, pv + 8, 8); break;
    case 3  /*VT_I4*/:   { int32_t i = 0; std::memcpy(&i, pv + 8, 4); val = i; break; }
    case 19 /*VT_UI4*/:  { uint32_t u = 0; std::memcpy(&u, pv + 8, 4); val = u; break; }
    case 2  /*VT_I2*/:   { int16_t i = 0; std::memcpy(&i, pv + 8, 2); val = i; break; }
    case 5  /*VT_R8*/:   { double d = 0; std::memcpy(&d, pv + 8, 8); val = static_cast<int64_t>(d); break; }
    case 4  /*VT_R4*/:   { float f = 0; std::memcpy(&f, pv + 8, 4); val = static_cast<int64_t>(f); break; }
    default: break;
  }
  std::memcpy(p32(a[1]), &val, 8);
  return 0;
}

uint32_t w32_MFCreateMediaType(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t aa[2] = {a[0], 4};
  return w32_MFCreateAttributes(aa, r);
}

struct MfMemBuf32 {
  uint32_t vtbl;
  std::atomic<uint32_t> ref{1};
  uint32_t data32 = 0;
  uint32_t cap = 0;
  uint32_t cur = 0;
};

uint32_t mfb_Lock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<MfMemBuf32*>(p32(a[0]));
  if (!b || !a[1]) return 0x80070057u;
  *static_cast<uint32_t*>(p32(a[1])) = b->data32;
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = b->cap;
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = b->cur;
  return 0;
}
uint32_t mfb_GetCurrentLength(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<MfMemBuf32*>(p32(a[0]));
  if (!b || !a[1]) return 0x80070057u;
  *static_cast<uint32_t*>(p32(a[1])) = b->cur;
  return 0;
}
uint32_t mfb_SetCurrentLength(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<MfMemBuf32*>(p32(a[0]));
  if (!b) return 0x80070057u;
  b->cur = std::min(a[1], b->cap);
  return 0;
}
uint32_t mfb_GetMaxLength(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<MfMemBuf32*>(p32(a[0]));
  if (!b || !a[1]) return 0x80070057u;
  *static_cast<uint32_t*>(p32(a[1])) = b->cap;
  return 0;
}
uint32_t w32_MFCreateMemoryBuffer(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  static uint32_t s_vt = 0;
  if (!s_vt) {
    auto* v = static_cast<uint32_t*>(low32_calloc(8, 4));
    auto thk = [](const char* n) { return to32(resolve_wow32_import("mfplat.dll", n, 0, false, true)); };
    v[0] = thk("__mf_QI"); v[1] = thk("__mf_AddRef"); v[2] = thk("__mf_Release");
    v[3] = thk("__mfb_Lock"); v[4] = thk("__mf_Ok");
    v[5] = thk("__mfb_GetCurLen"); v[6] = thk("__mfb_SetCurLen"); v[7] = thk("__mfb_GetMaxLen");
    s_vt = to32(v);
  }
  uint32_t cap = std::max<uint32_t>(a[0], 16u);
  void* mem = low32_calloc(1, sizeof(MfMemBuf32));
  auto* b = new (mem) MfMemBuf32{};
  b->vtbl = s_vt;
  b->cap = cap;
  b->data32 = to32(low32_calloc(1, cap));
  *static_cast<uint32_t*>(p32(a[1])) = to32(b);
  return 0;
}
uint32_t w32_MFCreateSample(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t aa[2] = {a[0], 4};
  return w32_MFCreateAttributes(aa, r);
}
uint32_t w32_MFCreateWaveFormatExFromMFMediaType(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  auto* wf = static_cast<uint8_t*>(low32_calloc(1, 18));
  uint16_t tag = 1, ch = 2, align = 4, bits = 16;
  uint32_t rate = 44100, avg = 176400;
  std::memcpy(wf + 0, &tag, 2); std::memcpy(wf + 2, &ch, 2);
  std::memcpy(wf + 4, &rate, 4); std::memcpy(wf + 8, &avg, 4);
  std::memcpy(wf + 12, &align, 2); std::memcpy(wf + 14, &bits, 2);
  *static_cast<uint32_t*>(p32(a[1])) = to32(wf);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 18u;
  return 0;
}
uint32_t w32_MFTEnumEx(const uint32_t* a, cpu::Guest32Regs*) {
  // a[0..3]=GUID guidCategory(16B), a[4]=Flags, a[5]=pInputType, a[6]=pOutputType, a[7]=pppMFTActivate, a[8]=pnumMFTActivate
  if (a[7]) *static_cast<uint32_t*>(p32(a[7])) = 0;
  if (a[8]) *static_cast<uint32_t*>(p32(a[8])) = 0;
  return 0;
}
uint32_t w32_MFCreateSourceReaderFromByteStream(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0;
  return 0xC00D36C4u; // MF_E_UNSUPPORTED_BYTESTREAM_TYPE
}

} // namespace

void register_wow32_mf() {
  reg32_custom("mfplat.dll",  "MFStartup",                          2, w32_MFStartup);
  reg32_custom("mfplat.dll",  "MFShutdown",                         0, w32_MFShutdown);
  reg32_custom("mfplat.dll",  "MFCreateAttributes",                 2, w32_MFCreateAttributes);
  reg32_custom("mfplat.dll",  "MFCreateMediaType",                  1, w32_MFCreateMediaType);
  reg32_custom("mfplat.dll",  "MFCreateMemoryBuffer",               2, w32_MFCreateMemoryBuffer);
  reg32_custom("mfplat.dll",  "MFCreateSample",                     1, w32_MFCreateSample);
  reg32_custom("mfplat.dll",  "MFCreateWaveFormatExFromMFMediaType",4, w32_MFCreateWaveFormatExFromMFMediaType);
  reg32_custom("mfplat.dll",  "MFTEnumEx",                          9, w32_MFTEnumEx);
  reg32_custom("mfplat.dll",  "__mfb_Lock",                         4, mfb_Lock);
  reg32_custom("mfplat.dll",  "__mfb_GetCurLen",                    2, mfb_GetCurrentLength);
  reg32_custom("mfplat.dll",  "__mfb_SetCurLen",                    2, mfb_SetCurrentLength);
  reg32_custom("mfplat.dll",  "__mfb_GetMaxLen",                    2, mfb_GetMaxLength);
  reg32_custom("mfplat.dll",  "MFCreateAsyncResult",                4, w32_MFCreateAsyncResult);
  reg32_custom("mfplat.dll",  "MFCreateSourceResolver",             1, w32_MFCreateSourceResolver);
  reg32_custom("mfplat.dll",  "MFAllocateWorkQueue",                1, w32_MFAllocateWorkQueue);
  reg32_custom("mfplat.dll",  "MFUnlockWorkQueue",                  1, w32_MFUnlockWorkQueue);
  reg32_custom("mfplat.dll",  "MFPutWorkItem",                      3, w32_MFPutWorkItem);
  reg32_custom("mfplat.dll",  "MFInvokeCallback",                   1, w32_MFInvokeCallback);
  reg32_custom("mfplat.dll",  "MFFrameRateToAverageTimePerFrame",   3, w32_MFFrameRateToAverageTimePerFrame);

  reg32_custom("mfreadwrite.dll", "MFCreateSourceReaderFromByteStream", 3, w32_MFCreateSourceReaderFromByteStream);

  reg32_custom("mf.dll",      "MFCreateMediaSession",               2, w32_MFCreateMediaSession);
  reg32_custom("mf.dll",      "MFCreateTopology",                   1, w32_MFCreateTopology);
  reg32_custom("mf.dll",      "MFCreateTopologyNode",               2, w32_MFCreateTopologyNode);
  reg32_custom("mf.dll",      "MFCreateAudioRendererActivate",      1, w32_MFCreateAudioRendererActivate);
  reg32_custom("mf.dll",      "MFCreateVideoRendererActivate",      2, w32_MFCreateVideoRendererActivate);

  reg32_custom("propsys.dll", "PropVariantToDouble",                2, w32_PropVariantToDouble);
  reg32_custom("propsys.dll", "PropVariantToInt64",                 2, w32_PropVariantToInt64);

  reg32_custom("mfplat.dll",  "MFCreateFile",                       5, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = 0u;
    return 0xC00D36C4u;
  });
  reg32_custom("mfplat.dll",  "MFCreateMFByteStreamOnStream",       2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0u;
    return 0xC00D36C4u;
  });
  reg32_custom("wmvcore.dll", "WMCreateReader",                     3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0u;
    return 0x80004002u; // E_NOINTERFACE
  });
}

} // namespace urn::win32
