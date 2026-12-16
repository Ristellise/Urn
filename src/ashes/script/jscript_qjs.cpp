#include "ashes/script/jscript_qjs.hpp"
#include "common/log.hpp"

#ifndef URN_WITH_QUICKJS

namespace urn::win32 {

uint32_t create_jscript_instance32(uint32_t /*riid32*/, uint32_t ppv32) {
  if (ppv32) {
    *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(ppv32)) = 0;
  }
  URN_WARN("jscript", "CoCreateInstance(CLSID_JScript) requested, but Urn was built without QuickJS-ng");
  return 0x80004001u; // E_NOTIMPL
}

} // namespace urn::win32

#else

#include "runtime/lowmem32.hpp"
#include "runtime/wow32_bridge.hpp"
#include "runtime/win32_types.hpp"
#include "cpu/win32_thunk.hpp"
#include "ashes/gpu/wow32_d2d1_internal.hpp"
#include "common/utf.hpp"

#include <quickjs.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace urn::win32 {

namespace {

constexpr uint32_t kSOk                 = 0x00000000u;
constexpr uint32_t kENotImpl            = 0x80004001u;
constexpr uint32_t kENoInterface        = 0x80004002u;
constexpr uint32_t kEPointer            = 0x80004003u;
constexpr uint32_t kEInvalidArg         = 0x80070057u;
constexpr uint32_t kDispEUnknownName    = 0x80020006u;
constexpr uint32_t kDispEMemberNotFound = 0x80020003u;
constexpr uint32_t kDispEException      = 0x80020009u;
constexpr uint32_t kTypeEElementNotFound = 0x8002802Bu;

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
static_assert(sizeof(DispParams32) == 16);

enum : uint16_t {
  kVtEmpty    = 0,
  kVtNull     = 1,
  kVtI2       = 2,
  kVtI4       = 3,
  kVtR4       = 4,
  kVtR8       = 5,
  kVtBstr     = 8,
  kVtDispatch = 9,
  kVtBool     = 11,
  kVtVariant  = 12,
  kVtUnknown  = 13,
  kVtI1       = 16,
  kVtUI1      = 17,
  kVtUI2      = 18,
  kVtUI4      = 19,
  kVtByRef    = 0x4000,
};

uint32_t alloc_bstr32(const std::string& utf8) {
  std::u16string u16 = utf::utf8_to_utf16(utf8);
  uint32_t cch = static_cast<uint32_t>(u16.size());
  uint32_t bytes = cch * 2u;
  auto* raw = static_cast<uint8_t*>(low32_malloc(4u + bytes + 2u));
  if (!raw) return 0;
  std::memcpy(raw, &bytes, 4);
  auto* str = reinterpret_cast<char16_t*>(raw + 4);
  if (bytes > 0) std::memcpy(str, u16.data(), bytes);
  str[cch] = 0;
  return to32(str);
}

void free_bstr32(uint32_t bstr32) {
  if (!bstr32) return;
  low32_free(static_cast<uint8_t*>(p32(bstr32)) - 4);
}

std::string read_bstr32(uint32_t bstr32) {
  if (!bstr32) return {};
  return utf::utf16_to_utf8(static_cast<const char16_t*>(p32(bstr32)));
}

uint32_t guest_vtbl_slot(uint32_t obj32, uint32_t slot) {
  if (!obj32) return 0;
  uint32_t vtbl = *static_cast<const uint32_t*>(p32(obj32));
  if (!vtbl) return 0;
  return static_cast<const uint32_t*>(p32(vtbl))[slot];
}

uint32_t guest_addref(uint32_t obj32) {
  if (!obj32) return 0;
  uint32_t fn = guest_vtbl_slot(obj32, 1);
  if (!fn) return 0;
  uint32_t a[1] = {obj32};
  return cpu::call_guest32(fn, a, 1);
}

uint32_t guest_release(uint32_t obj32) {
  if (!obj32) return 0;
  uint32_t fn = guest_vtbl_slot(obj32, 2);
  if (!fn) return 0;
  uint32_t a[1] = {obj32};
  return cpu::call_guest32(fn, a, 1);
}

uint32_t guest_qi(uint32_t obj32, const uint32_t guid4[4], uint32_t* out32) {
  if (out32) *out32 = 0;
  if (!obj32 || !out32) return kEPointer;
  uint32_t fn = guest_vtbl_slot(obj32, 0);
  if (!fn) return kENoInterface;
  auto* g = static_cast<uint32_t*>(low32_malloc(16));
  auto* pp = static_cast<uint32_t*>(low32_malloc(4));
  std::memcpy(g, guid4, 16);
  *pp = 0;
  uint32_t a[3] = {obj32, to32(g), to32(pp)};
  uint32_t hr = cpu::call_guest32(fn, a, 3);
  *out32 = *pp;
  low32_free(g);
  low32_free(pp);
  return hr;
}

bool guid_eq(uint32_t riid32, uint32_t d1, uint32_t d2, uint32_t d3, uint32_t d4) {
  if (!riid32) return false;
  const auto* g = static_cast<const uint32_t*>(p32(riid32));
  return g[0] == d1 && g[1] == d2 && g[2] == d3 && g[3] == d4;
}

struct JScriptEngine32;
struct JScriptParse32;
struct ScriptDispatch32;

struct JScriptParse32 {
  uint32_t vtbl32 = 0;
  JScriptEngine32* engine = nullptr;
};

struct JScriptEngine32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  JScriptParse32* parse = nullptr;
  uint32_t site32 = 0;
  uint32_t state = 0;
  JSRuntime* rt = nullptr;
  JSContext* ctx = nullptr;

  std::mutex mtx;
  std::vector<std::string> disp_names;
  std::unordered_map<std::string, int32_t> disp_map;
  std::unordered_set<ScriptDispatch32*> live_disps;
  std::unordered_map<std::string, uint32_t> named_items;
  std::vector<std::pair<std::string, uint32_t>> pending_items;
  std::vector<std::string> pending_scripts;
};

struct ScriptDispatch32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  JScriptEngine32* engine = nullptr;
  JSValue js_obj = JS_UNDEFINED;
};

struct GuestDispWrap {
  JScriptEngine32* engine = nullptr;
  uint32_t disp32 = 0;
};

JSClassID g_guest_disp_class_id = 0;
std::once_flag g_qjs_class_once;

void guest_disp_finalizer(JSRuntime*, JSValue val) {
  auto* w = static_cast<GuestDispWrap*>(JS_GetOpaque(val, g_guest_disp_class_id));
  if (w) {
    if (w->disp32) guest_release(w->disp32);
    delete w;
  }
}

JSClassDef g_guest_disp_class_def = {
  "GuestIDispatch",
  guest_disp_finalizer,
  nullptr,
  nullptr,
  nullptr,
};

void ensure_qjs_class(JSRuntime* rt) {
  std::call_once(g_qjs_class_once, [rt]() {
    JS_NewClassID(rt, &g_guest_disp_class_id);
  });
}

uint32_t get_vtbl_script_disp32();
uint32_t get_vtbl_activescript32();
uint32_t get_vtbl_activescript_parse32();

JSValue wrap_guest_disp(JScriptEngine32* eng, uint32_t disp32);

JSValue variant32_to_js(JScriptEngine32* eng, const Variant32* v) {
  JSContext* ctx = eng->ctx;
  if (!v) return JS_UNDEFINED;
  uint16_t vt = v->vt;
  if ((vt & kVtByRef) && (vt & 0xFFFu) == kVtVariant) {
    uint32_t pv = 0;
    std::memcpy(&pv, v->data, 4);
    return pv ? variant32_to_js(eng, static_cast<const Variant32*>(p32(pv))) : JS_UNDEFINED;
  }
  switch (vt) {
    case kVtEmpty: return JS_UNDEFINED;
    case kVtNull:  return JS_NULL;
    case kVtI2: { int16_t x = 0; std::memcpy(&x, v->data, 2); return JS_NewInt32(ctx, x); }
    case kVtI4: { int32_t x = 0; std::memcpy(&x, v->data, 4); return JS_NewInt32(ctx, x); }
    case kVtUI2: { uint16_t x = 0; std::memcpy(&x, v->data, 2); return JS_NewInt32(ctx, x); }
    case kVtUI4: { uint32_t x = 0; std::memcpy(&x, v->data, 4); return JS_NewFloat64(ctx, static_cast<double>(x)); }
    case kVtI1: { int8_t x = 0; std::memcpy(&x, v->data, 1); return JS_NewInt32(ctx, x); }
    case kVtUI1: { uint8_t x = 0; std::memcpy(&x, v->data, 1); return JS_NewInt32(ctx, x); }
    case kVtR4: { float x = 0; std::memcpy(&x, v->data, 4); return JS_NewFloat64(ctx, x); }
    case kVtR8: { double x = 0; std::memcpy(&x, v->data, 8); return JS_NewFloat64(ctx, x); }
    case kVtBool: { int16_t b = 0; std::memcpy(&b, v->data, 2); return JS_NewBool(ctx, b != 0); }
    case kVtBstr: {
      uint32_t bstr = 0;
      std::memcpy(&bstr, v->data, 4);
      std::string s = read_bstr32(bstr);
      return JS_NewStringLen(ctx, s.data(), s.size());
    }
    case kVtDispatch:
    case kVtUnknown: {
      uint32_t d = 0;
      std::memcpy(&d, v->data, 4);
      if (!d) return JS_NULL;
      if (*static_cast<const uint32_t*>(p32(d)) == get_vtbl_script_disp32()) {
        auto* sd = static_cast<ScriptDispatch32*>(p32(d));
        return JS_DupValue(ctx, sd->js_obj);
      }
      return wrap_guest_disp(eng, d);
    }
    default:
      return JS_UNDEFINED;
  }
}

void js_to_variant32(JScriptEngine32* eng, JSValueConst val, Variant32* out) {
  if (!out) return;
  std::memset(out, 0, sizeof(*out));
  JSContext* ctx = eng->ctx;
  if (JS_IsUndefined(val)) { out->vt = kVtEmpty; return; }
  if (JS_IsNull(val))      { out->vt = kVtNull; return; }
  if (JS_IsBool(val)) {
    out->vt = kVtBool;
    int16_t b = JS_ToBool(ctx, val) ? -1 : 0;
    std::memcpy(out->data, &b, 2);
    return;
  }
  if (JS_IsNumber(val)) {
    double d = 0;
    JS_ToFloat64(ctx, &d, val);
    if (std::isfinite(d) && d >= -2147483648.0 && d <= 2147483647.0 && std::floor(d) == d) {
      out->vt = kVtI4;
      int32_t iv = static_cast<int32_t>(d);
      std::memcpy(out->data, &iv, 4);
    } else {
      out->vt = kVtR8;
      std::memcpy(out->data, &d, 8);
    }
    return;
  }
  if (JS_IsString(val)) {
    const char* cs = JS_ToCString(ctx, val);
    out->vt = kVtBstr;
    uint32_t bstr = alloc_bstr32(cs ? cs : "");
    if (cs) JS_FreeCString(ctx, cs);
    std::memcpy(out->data, &bstr, 4);
    return;
  }
  if (JS_IsObject(val)) {
    JSValue target = JS_GetPropertyStr(ctx, val, "__urn_disp_target");
    if (!JS_IsUndefined(target)) {
      auto* w = static_cast<GuestDispWrap*>(JS_GetOpaque(target, g_guest_disp_class_id));
      JS_FreeValue(ctx, target);
      if (w && w->disp32) {
        guest_addref(w->disp32);
        out->vt = kVtDispatch;
        std::memcpy(out->data, &w->disp32, 4);
        return;
      }
    } else {
      JS_FreeValue(ctx, target);
    }
    auto* sd = new (low32_calloc(1, sizeof(ScriptDispatch32))) ScriptDispatch32();
    sd->vtbl32 = get_vtbl_script_disp32();
    sd->engine = eng;
    sd->js_obj = JS_DupValue(ctx, val);
    {
      std::lock_guard<std::mutex> lock(eng->mtx);
      eng->live_disps.insert(sd);
    }
    uint32_t p = to32(sd);
    out->vt = kVtDispatch;
    std::memcpy(out->data, &p, 4);
    return;
  }
  out->vt = kVtEmpty;
}

void clear_variant32(Variant32* v) {
  if (!v) return;
  if (v->vt == kVtBstr) {
    uint32_t b = 0; std::memcpy(&b, v->data, 4);
    free_bstr32(b);
  } else if (v->vt == kVtDispatch || v->vt == kVtUnknown) {
    uint32_t p = 0; std::memcpy(&p, v->data, 4);
    if (p) guest_release(p);
  }
  std::memset(v, 0, sizeof(*v));
}

JSValue invoke_guest_dispid(JScriptEngine32* eng, uint32_t disp32, int32_t dispid,
                            uint16_t flags, int argc, JSValueConst* argv) {
  uint32_t invoke_fn = guest_vtbl_slot(disp32, 6);
  if (!invoke_fn) return JS_UNDEFINED;

  Variant32* vargs = argc > 0 ? static_cast<Variant32*>(low32_calloc(argc, sizeof(Variant32))) : nullptr;
  for (int i = 0; i < argc; ++i) {
    js_to_variant32(eng, argv[argc - 1 - i], &vargs[i]);
  }
  auto* dp = static_cast<DispParams32*>(low32_calloc(1, sizeof(DispParams32)));
  dp->rgvarg32 = to32(vargs);
  dp->cArgs = static_cast<uint32_t>(argc);

  uint32_t named_put = 0xFFFFFFFDu; // DISPID_PROPERTYPUT = -3
  uint32_t* pnamed = nullptr;
  if (flags & (4u | 8u)) {
    pnamed = static_cast<uint32_t*>(low32_malloc(4));
    *pnamed = named_put;
    dp->rgdispidNamedArgs32 = to32(pnamed);
    dp->cNamedArgs = 1;
  }

  auto* iid_null = static_cast<uint32_t*>(low32_calloc(4, 4));
  auto* vres = static_cast<Variant32*>(low32_calloc(1, sizeof(Variant32)));
  auto* excep = static_cast<uint8_t*>(low32_calloc(1, 32));
  auto* argerr = static_cast<uint32_t*>(low32_calloc(1, 4));

  uint32_t a[9] = {
    disp32,
    static_cast<uint32_t>(dispid),
    to32(iid_null),
    0x0400u,
    flags,
    to32(dp),
    to32(vres),
    to32(excep),
    to32(argerr),
  };
  uint32_t hr = cpu::call_guest32(invoke_fn, a, 9);

  JSValue ret = (hr == 0) ? variant32_to_js(eng, vres) : JS_UNDEFINED;
  clear_variant32(vres);
  for (int i = 0; i < argc; ++i) clear_variant32(&vargs[i]);
  if (vargs) low32_free(vargs);
  if (pnamed) low32_free(pnamed);
  low32_free(dp);
  low32_free(iid_null);
  low32_free(vres);
  low32_free(excep);
  low32_free(argerr);
  return ret;
}

bool guest_get_dispid(uint32_t disp32, const char* name, int32_t* out_id) {
  uint32_t fn = guest_vtbl_slot(disp32, 5); // GetIDsOfNames
  if (!fn) return false;
  std::u16string u16 = utf::utf8_to_utf16(name);
  auto* iid_null = static_cast<uint32_t*>(low32_calloc(4, 4));
  auto* wname = static_cast<char16_t*>(low32_malloc((u16.size() + 1) * 2));
  std::memcpy(wname, u16.data(), u16.size() * 2);
  wname[u16.size()] = 0;
  auto* arr = static_cast<uint32_t*>(low32_malloc(4));
  *arr = to32(wname);
  auto* dispid = static_cast<int32_t*>(low32_malloc(4));
  *dispid = -1;
  uint32_t a[6] = {disp32, to32(iid_null), to32(arr), 1, 0x0400u, to32(dispid)};
  uint32_t hr = cpu::call_guest32(fn, a, 6);
  *out_id = *dispid;
  low32_free(iid_null);
  low32_free(wname);
  low32_free(arr);
  low32_free(dispid);
  return hr == 0;
}

JSValue js_guest_method_trampoline(JSContext* ctx, JSValueConst,
                                   int argc, JSValueConst* argv,
                                   int, JSValue* func_data) {
  uint64_t eng_u = 0;
  int64_t disp32_i = 0;
  int32_t dispid = 0;
  JS_ToIndex(ctx, &eng_u, func_data[0]);
  JS_ToInt64(ctx, &disp32_i, func_data[1]);
  JS_ToInt32(ctx, &dispid, func_data[2]);
  auto* eng = reinterpret_cast<JScriptEngine32*>(static_cast<uintptr_t>(eng_u));
  uint32_t disp32 = static_cast<uint32_t>(disp32_i);
  return invoke_guest_dispid(eng, disp32, dispid, 1u /*DISPATCH_METHOD*/ | 2u /*DISPATCH_PROPERTYGET*/, argc, argv);
}

JSValue js_proxy_get(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  if (argc < 2) return JS_UNDEFINED;
  auto* w = static_cast<GuestDispWrap*>(JS_GetOpaque(argv[0], g_guest_disp_class_id));
  if (!w || !w->disp32 || JS_IsSymbol(argv[1])) return JS_UNDEFINED;

  const char* prop = JS_ToCString(ctx, argv[1]);
  if (!prop) return JS_UNDEFINED;
  std::string name(prop);
  JS_FreeCString(ctx, prop);

  if (name == "__urn_disp_target") return JS_DupValue(ctx, argv[0]);
  if (name == "toString" || name == "valueOf") return JS_UNDEFINED;

  int32_t dispid = -1;
  if (!guest_get_dispid(w->disp32, name.c_str(), &dispid)) return JS_UNDEFINED;

  JSValue fdata[3] = {
    JS_NewInt64(ctx, static_cast<int64_t>(reinterpret_cast<uintptr_t>(w->engine))),
    JS_NewInt64(ctx, static_cast<int64_t>(w->disp32)),
    JS_NewInt32(ctx, dispid),
  };
  JSValue fn = JS_NewCFunctionData(ctx, js_guest_method_trampoline, 0, 0, 3, fdata);
  JS_FreeValue(ctx, fdata[0]);
  JS_FreeValue(ctx, fdata[1]);
  JS_FreeValue(ctx, fdata[2]);
  return fn;
}

JSValue js_proxy_set(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  if (argc < 3) return JS_FALSE;
  auto* w = static_cast<GuestDispWrap*>(JS_GetOpaque(argv[0], g_guest_disp_class_id));
  if (!w || !w->disp32 || JS_IsSymbol(argv[1])) return JS_FALSE;
  const char* prop = JS_ToCString(ctx, argv[1]);
  if (!prop) return JS_FALSE;
  int32_t dispid = -1;
  bool ok = guest_get_dispid(w->disp32, prop, &dispid);
  JS_FreeCString(ctx, prop);
  if (!ok) return JS_FALSE;
  JSValueConst val = argv[2];
  JSValue r = invoke_guest_dispid(w->engine, w->disp32, dispid, 4u /*DISPATCH_PROPERTYPUT*/, 1, &val);
  JS_FreeValue(ctx, r);
  return JS_TRUE;
}

JSValue wrap_guest_disp(JScriptEngine32* eng, uint32_t disp32) {
  JSContext* ctx = eng->ctx;
  ensure_qjs_class(eng->rt);
  JS_NewClass(eng->rt, g_guest_disp_class_id, &g_guest_disp_class_def);
  JSValue target = JS_NewObjectClass(ctx, static_cast<int>(g_guest_disp_class_id));
  auto* w = new GuestDispWrap{eng, disp32};
  guest_addref(disp32);
  JS_SetOpaque(target, w);

  JSValue handler = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, handler, "get", JS_NewCFunction(ctx, js_proxy_get, "get", 3));
  JS_SetPropertyStr(ctx, handler, "set", JS_NewCFunction(ctx, js_proxy_set, "set", 4));
  JSValue proxy = JS_NewProxy(ctx, target, handler);
  JS_FreeValue(ctx, target);
  JS_FreeValue(ctx, handler);
  return proxy;
}

// --- ScriptDispatch32 COM Methods ---
uint32_t sdisp_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return kEPointer;
  if (guid_eq(a[1], 0, 0, 0x000000C0u, 0x46000000u) ||
      guid_eq(a[1], 0x00020400u, 0, 0x000000C0u, 0x46000000u)) {
    static_cast<ScriptDispatch32*>(p32(a[0]))->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = a[0];
    return kSOk;
  }
  *static_cast<uint32_t*>(p32(a[2])) = 0;
  return kENoInterface;
}
uint32_t sdisp_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<ScriptDispatch32*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t sdisp_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sd = static_cast<ScriptDispatch32*>(p32(a[0]));
  uint32_t r = sd->refs.fetch_sub(1) - 1;
  if (r == 0) {
    if (sd->engine && sd->engine->ctx) {
      std::lock_guard<std::mutex> lock(sd->engine->mtx);
      sd->engine->live_disps.erase(sd);
      JS_FreeValue(sd->engine->ctx, sd->js_obj);
    }
    sd->~ScriptDispatch32();
    low32_free(sd);
  }
  return r;
}
uint32_t sdisp_GetTypeInfoCount(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  return kSOk;
}
uint32_t sdisp_GetTypeInfo(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0;
  return kENotImpl;
}
uint32_t sdisp_GetIDsOfNames(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sd = static_cast<ScriptDispatch32*>(p32(a[0]));
  uint32_t cNames = a[3];
  if (!a[2] || !a[5] || cNames == 0) return kEInvalidArg;
  const auto* rgsz = static_cast<const uint32_t*>(p32(a[2]));
  auto* rgdisp = static_cast<int32_t*>(p32(a[5]));

  JScriptEngine32* eng = sd->engine;
  std::string name = utf::utf16_to_utf8(static_cast<const char16_t*>(p32(rgsz[0])));
  JSValue prop = JS_GetPropertyStr(eng->ctx, sd->js_obj, name.c_str());
  bool exists = !JS_IsUndefined(prop);
  JS_FreeValue(eng->ctx, prop);
  if (!exists) {
    rgdisp[0] = -1;
    return kDispEUnknownName;
  }

  std::lock_guard<std::mutex> lock(eng->mtx);
  auto it = eng->disp_map.find(name);
  int32_t id = 0;
  if (it != eng->disp_map.end()) {
    id = it->second;
  } else {
    id = static_cast<int32_t>(eng->disp_names.size()) + 1;
    eng->disp_names.push_back(name);
    eng->disp_map[name] = id;
  }
  rgdisp[0] = id;
  for (uint32_t i = 1; i < cNames; ++i) rgdisp[i] = -1;
  return kSOk;
}
uint32_t sdisp_Invoke(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sd = static_cast<ScriptDispatch32*>(p32(a[0]));
  int32_t dispid = static_cast<int32_t>(a[1]);
  uint16_t flags = static_cast<uint16_t>(a[4]);
  JScriptEngine32* eng = sd->engine;
  std::string name;
  {
    std::lock_guard<std::mutex> lock(eng->mtx);
    if (dispid <= 0 || static_cast<size_t>(dispid) > eng->disp_names.size()) return kDispEMemberNotFound;
    name = eng->disp_names[static_cast<size_t>(dispid - 1)];
  }
  JSContext* ctx = eng->ctx;
  if (flags & 1u /*DISPATCH_METHOD*/) {
    if (name.rfind("ScriptCall_", 0) == 0) {
      static int s_sc_cnt = 0;
      if (++s_sc_cnt <= 20) URN_INFO("jscript", "Invoke %s()", name.c_str());
    }
    JSValue fn = JS_GetPropertyStr(ctx, sd->js_obj, name.c_str());
    if (!JS_IsFunction(ctx, fn)) {
      if (flags & 2u /*DISPATCH_PROPERTYGET*/) {
        if (a[6]) js_to_variant32(eng, fn, static_cast<Variant32*>(p32(a[6])));
        JS_FreeValue(ctx, fn);
        return kSOk;
      }
      JS_FreeValue(ctx, fn);
      return kDispEMemberNotFound;
    }
    std::vector<JSValue> args;
    if (a[5]) {
      const auto* dp = static_cast<const DispParams32*>(p32(a[5]));
      if (dp->cArgs > 0 && dp->rgvarg32) {
        const auto* vargs = static_cast<const Variant32*>(p32(dp->rgvarg32));
        args.reserve(dp->cArgs);
        for (uint32_t i = 0; i < dp->cArgs; ++i) {
          args.push_back(variant32_to_js(eng, &vargs[dp->cArgs - 1 - i]));
        }
      }
    }
    JSValue res = JS_Call(ctx, fn, sd->js_obj, static_cast<int>(args.size()), args.empty() ? nullptr : args.data());
    for (JSValue& v : args) JS_FreeValue(ctx, v);
    JS_FreeValue(ctx, fn);
    if (JS_IsException(res)) {
      JSValue exc = JS_GetException(ctx);
      const char* es = JS_ToCString(ctx, exc);
      URN_WARN("jscript", "Exception in %s(): %s", name.c_str(), es ? es : "(unknown)");
      if (es) JS_FreeCString(ctx, es);
      JS_FreeValue(ctx, exc);
      JS_FreeValue(ctx, res);
      return kDispEException;
    }
    if (a[6]) js_to_variant32(eng, res, static_cast<Variant32*>(p32(a[6])));
    JS_FreeValue(ctx, res);
    return kSOk;
  }
  if (flags & 2u /*DISPATCH_PROPERTYGET*/) {
    JSValue prop = JS_GetPropertyStr(ctx, sd->js_obj, name.c_str());
    if (a[6]) js_to_variant32(eng, prop, static_cast<Variant32*>(p32(a[6])));
    JS_FreeValue(ctx, prop);
    return kSOk;
  }
  if ((flags & (4u | 8u)) && a[5]) {
    const auto* dp = static_cast<const DispParams32*>(p32(a[5]));
    if (dp->cArgs > 0 && dp->rgvarg32) {
      const auto* vargs = static_cast<const Variant32*>(p32(dp->rgvarg32));
      JS_SetPropertyStr(ctx, sd->js_obj, name.c_str(), variant32_to_js(eng, &vargs[0]));
      return kSOk;
    }
  }
  return kDispEMemberNotFound;
}

uint32_t get_vtbl_script_disp32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = d2d32::build_com_vtbl32("jscript.dll", "sdisp", 7, {
      {0, {3, sdisp_QI}},
      {1, {1, sdisp_AddRef}},
      {2, {1, sdisp_Release}},
      {3, {2, sdisp_GetTypeInfoCount}},
      {4, {4, sdisp_GetTypeInfo}},
      {5, {6, sdisp_GetIDsOfNames}},
      {6, {9, sdisp_Invoke}},
    });
  }
  return s_v;
}

// --- IActiveScript & IActiveScriptParse32 ---
uint32_t js_qi_common(JScriptEngine32* eng, uint32_t riid32, uint32_t ppv32) {
  if (!ppv32) return kEPointer;
  if (guid_eq(riid32, 0, 0, 0x000000C0u, 0x46000000u) ||
      guid_eq(riid32, 0xBB1A2AE1u, 0x11CFA4F9u, 0x8000208Fu, 0x64D02C5Fu)) {
    eng->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(ppv32)) = to32(eng);
    return kSOk;
  }
  if (guid_eq(riid32, 0xBB1A2AE2u, 0x11CFA4F9u, 0x8000208Fu, 0x64D02C5Fu)) {
    eng->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(ppv32)) = to32(eng->parse);
    return kSOk;
  }
  *static_cast<uint32_t*>(p32(ppv32)) = 0;
  return kENoInterface;
}

uint32_t as_QI(const uint32_t* a, cpu::Guest32Regs*) {
  return js_qi_common(static_cast<JScriptEngine32*>(p32(a[0])), a[1], a[2]);
}
uint32_t as_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<JScriptEngine32*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t as_Close(const uint32_t* a, cpu::Guest32Regs*) {
  auto* eng = static_cast<JScriptEngine32*>(p32(a[0]));
  eng->state = 4;
  if (eng->site32) { guest_release(eng->site32); eng->site32 = 0; }
  for (auto& kv : eng->named_items) {
    if (kv.second) guest_release(kv.second);
  }
  eng->named_items.clear();
  if (eng->ctx) {
    for (auto* sd : eng->live_disps) {
      JS_FreeValue(eng->ctx, sd->js_obj);
      sd->js_obj = JS_UNDEFINED;
      sd->engine = nullptr;
    }
    eng->live_disps.clear();
    JS_FreeContext(eng->ctx);
    eng->ctx = nullptr;
  }
  if (eng->rt) { JS_FreeRuntime(eng->rt); eng->rt = nullptr; }
  return kSOk;
}
uint32_t as_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* eng = static_cast<JScriptEngine32*>(p32(a[0]));
  uint32_t r = eng->refs.fetch_sub(1) - 1;
  if (r == 0) {
    as_Close(a, nullptr);
    if (eng->parse) {
      eng->parse->~JScriptParse32();
      low32_free(eng->parse);
    }
    eng->~JScriptEngine32();
    low32_free(eng);
  }
  return r;
}

uint32_t as_SetScriptSite(const uint32_t* a, cpu::Guest32Regs*) {
  auto* eng = static_cast<JScriptEngine32*>(p32(a[0]));
  if (!a[1]) return kEInvalidArg;
  if (eng->site32) guest_release(eng->site32);
  eng->site32 = a[1];
  guest_addref(eng->site32);
  eng->state = 3;
  return kSOk;
}
uint32_t as_GetScriptSite(const uint32_t* a, cpu::Guest32Regs*) {
  auto* eng = static_cast<JScriptEngine32*>(p32(a[0]));
  if (!a[2]) return kEPointer;
  if (!eng->site32) { *static_cast<uint32_t*>(p32(a[2])) = 0; return 0x80004005u; }
  return guest_qi(eng->site32, static_cast<const uint32_t*>(p32(a[1])), static_cast<uint32_t*>(p32(a[2])));
}
uint32_t resolve_named_item(JScriptEngine32* eng, const std::string& name, uint32_t flags) {
  if (!eng->site32) return kEInvalidArg;
  if (eng->named_items.count(name)) return kSOk;
  uint32_t fn = guest_vtbl_slot(eng->site32, 4); // GetItemInfo
  if (!fn) return kENotImpl;
  std::u16string u16 = utf::utf8_to_utf16(name);
  auto* wname = static_cast<char16_t*>(low32_malloc((u16.size() + 1) * 2));
  std::memcpy(wname, u16.data(), u16.size() * 2);
  wname[u16.size()] = 0;
  auto* ppunk = static_cast<uint32_t*>(low32_calloc(1, 4));
  uint32_t ga[5] = {eng->site32, to32(wname), 1u, to32(ppunk), 0};
  uint32_t hr = cpu::call_guest32(fn, ga, 5);
  uint32_t punk = *ppunk;
  low32_free(wname);
  low32_free(ppunk);
  if (hr != 0 || !punk) {
    URN_WARN("jscript", "GetItemInfo(%s) failed hr=0x%08x", name.c_str(), hr);
    return hr ? hr : kTypeEElementNotFound;
  }
  static const uint32_t iid_disp[4] = {0x00020400u, 0, 0x000000C0u, 0x46000000u};
  uint32_t disp = 0;
  if (guest_qi(punk, iid_disp, &disp) != 0 || !disp) disp = punk;
  else guest_release(punk);

  eng->named_items[name] = disp;
  JSValue glob = JS_GetGlobalObject(eng->ctx);
  JSAtom atom = JS_NewAtom(eng->ctx, name.c_str());
  JS_DeleteProperty(eng->ctx, glob, atom, 0);
  JS_DefinePropertyValue(eng->ctx, glob, atom, wrap_guest_disp(eng, disp), JS_PROP_C_W_E);
  JS_FreeAtom(eng->ctx, atom);
  JS_FreeValue(eng->ctx, glob);
  URN_INFO("jscript", "Resolved named item %s (flags=0x%x) -> disp=0x%08x", name.c_str(), flags, disp);
  return kSOk;
}
JSValue js_lazy_named_item_getter(JSContext* ctx, JSValueConst, int, JSValueConst*, int, JSValueConst* func_data) {
  int64_t eng_i = 0;
  uint32_t flags = 0;
  JS_ToInt64(ctx, &eng_i, func_data[0]);
  JS_ToUint32(ctx, &flags, func_data[2]);
  const char* name_c = JS_ToCString(ctx, func_data[1]);
  if (!name_c) return JS_UNDEFINED;
  std::string name(name_c);
  JS_FreeCString(ctx, name_c);
  auto* eng = reinterpret_cast<JScriptEngine32*>(static_cast<uintptr_t>(eng_i));
  if (!eng || !eng->ctx) return JS_UNDEFINED;
  if (resolve_named_item(eng, name, flags) != kSOk) return JS_UNDEFINED;
  JSValue glob = JS_GetGlobalObject(ctx);
  JSValue val = JS_GetPropertyStr(ctx, glob, name.c_str());
  JS_FreeValue(ctx, glob);
  return val;
}
void install_lazy_named_item(JScriptEngine32* eng, const std::string& name, uint32_t flags) {
  JSContext* ctx = eng->ctx;
  JSValue fdata[3] = {
    JS_NewInt64(ctx, static_cast<int64_t>(reinterpret_cast<uintptr_t>(eng))),
    JS_NewString(ctx, name.c_str()),
    JS_NewUint32(ctx, flags),
  };
  JSValue getter = JS_NewCFunctionData(ctx, js_lazy_named_item_getter, 0, 0, 3, fdata);
  JS_FreeValue(ctx, fdata[0]);
  JS_FreeValue(ctx, fdata[1]);
  JS_FreeValue(ctx, fdata[2]);
  JSValue glob = JS_GetGlobalObject(ctx);
  JSAtom atom = JS_NewAtom(ctx, name.c_str());
  JS_DefinePropertyGetSet(ctx, glob, atom, getter, JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
  JS_FreeAtom(ctx, atom);
  JS_FreeValue(ctx, glob);
  URN_INFO("jscript", "Installed lazy getter for named item %s (flags=0x%x)", name.c_str(), flags);
}
uint32_t as_SetScriptState(const uint32_t* a, cpu::Guest32Regs*) {
  auto* eng = static_cast<JScriptEngine32*>(p32(a[0]));
  URN_INFO("jscript", "SetScriptState(%u -> %u)", eng->state, a[1]);
  eng->state = a[1];
  if (a[1] == 1u /*STARTED*/ || a[1] == 2u /*CONNECTED*/) {
    auto items = std::move(eng->pending_items);
    eng->pending_items.clear();
    for (const auto& it : items) {
      if (resolve_named_item(eng, it.first, it.second) != kSOk) {
        install_lazy_named_item(eng, it.first, it.second);
      }
    }
    auto scripts = std::move(eng->pending_scripts);
    eng->pending_scripts.clear();
    for (const auto& code : scripts) {
      JSValue res = JS_Eval(eng->ctx, code.data(), code.size(), "<script>", JS_EVAL_TYPE_GLOBAL);
      if (JS_IsException(res)) {
        JSValue exc = JS_GetException(eng->ctx);
        const char* es = JS_ToCString(eng->ctx, exc);
        URN_WARN("jscript", "Deferred eval error: %s", es ? es : "");
        if (es) JS_FreeCString(eng->ctx, es);
        JS_FreeValue(eng->ctx, exc);
      }
      JS_FreeValue(eng->ctx, res);
    }
  }
  return kSOk;
}
uint32_t as_GetScriptState(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = static_cast<JScriptEngine32*>(p32(a[0]))->state;
  return kSOk;
}
uint32_t as_AddNamedItem(const uint32_t* a, cpu::Guest32Regs*) {
  auto* eng = static_cast<JScriptEngine32*>(p32(a[0]));
  if (!a[1] || !eng->site32) return kEInvalidArg;
  std::string name = utf::utf16_to_utf8(static_cast<const char16_t*>(p32(a[1])));
  URN_INFO("jscript", "AddNamedItem(%s, flags=0x%x, state=%u)", name.c_str(), a[2], eng->state);
  if (eng->state == 1u || eng->state == 2u) {
    return resolve_named_item(eng, name, a[2]);
  }
  eng->pending_items.emplace_back(name, a[2]);
  return kSOk;
}
uint32_t as_AddTypeLib(const uint32_t*, cpu::Guest32Regs*) { return kSOk; }
uint32_t as_GetScriptDispatch(const uint32_t* a, cpu::Guest32Regs*) {
  auto* eng = static_cast<JScriptEngine32*>(p32(a[0]));
  if (!a[2]) return kEPointer;
  auto* sd = new (low32_calloc(1, sizeof(ScriptDispatch32))) ScriptDispatch32();
  sd->vtbl32 = get_vtbl_script_disp32();
  sd->engine = eng;
  sd->js_obj = JS_GetGlobalObject(eng->ctx);
  {
    std::lock_guard<std::mutex> lock(eng->mtx);
    eng->live_disps.insert(sd);
  }
  *static_cast<uint32_t*>(p32(a[2])) = to32(sd);
  return kSOk;
}
uint32_t as_GetCurrentScriptThreadID(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 1;
  return kSOk;
}
uint32_t as_GetScriptThreadID(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 1;
  return kSOk;
}
uint32_t as_GetScriptThreadState(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0;
  return kSOk;
}
uint32_t as_InterruptScriptThread(const uint32_t*, cpu::Guest32Regs*) { return kSOk; }
uint32_t as_Clone(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  return kENotImpl;
}

uint32_t asp_QI(const uint32_t* a, cpu::Guest32Regs*) {
  return js_qi_common(static_cast<JScriptParse32*>(p32(a[0]))->engine, a[1], a[2]);
}
uint32_t asp_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<JScriptParse32*>(p32(a[0]))->engine->refs.fetch_add(1) + 1;
}
uint32_t asp_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<JScriptParse32*>(p32(a[0]));
  uint32_t ra[1] = {to32(p->engine)};
  return as_Release(ra, nullptr);
}
uint32_t asp_InitNew(const uint32_t*, cpu::Guest32Regs*) { return kSOk; }
uint32_t asp_AddScriptlet(const uint32_t*, cpu::Guest32Regs*) { return kENotImpl; }
uint32_t asp_ParseScriptText(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<JScriptParse32*>(p32(a[0]));
  JScriptEngine32* eng = p->engine;
  if (!a[1]) return kEInvalidArg;
  std::string code = utf::utf16_to_utf8(static_cast<const char16_t*>(p32(a[1])));
  if (eng->state != 1u && eng->state != 2u) {
    eng->pending_scripts.push_back(std::move(code));
    return kSOk;
  }
  JSValue res = JS_Eval(eng->ctx, code.data(), code.size(), "<script>", JS_EVAL_TYPE_GLOBAL);
  if (JS_IsException(res)) {
    JSValue exc = JS_GetException(eng->ctx);
    const char* es = JS_ToCString(eng->ctx, exc);
    URN_WARN("jscript", "ParseScriptText error: %s", es ? es : "(unknown)");
    if (es) JS_FreeCString(eng->ctx, es);
    JS_FreeValue(eng->ctx, exc);
    JS_FreeValue(eng->ctx, res);
    return kDispEException;
  }
  if (a[8]) js_to_variant32(eng, res, static_cast<Variant32*>(p32(a[8])));
  JS_FreeValue(eng->ctx, res);
  return kSOk;
}

uint32_t get_vtbl_activescript32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = d2d32::build_com_vtbl32("jscript.dll", "activescript", 16, {
      {0,  {3, as_QI}},
      {1,  {1, as_AddRef}},
      {2,  {1, as_Release}},
      {3,  {2, as_SetScriptSite}},
      {4,  {3, as_GetScriptSite}},
      {5,  {2, as_SetScriptState}},
      {6,  {2, as_GetScriptState}},
      {7,  {1, as_Close}},
      {8,  {3, as_AddNamedItem}},
      {9,  {5, as_AddTypeLib}},
      {10, {3, as_GetScriptDispatch}},
      {11, {2, as_GetCurrentScriptThreadID}},
      {12, {3, as_GetScriptThreadID}},
      {13, {3, as_GetScriptThreadState}},
      {14, {4, as_InterruptScriptThread}},
      {15, {2, as_Clone}},
    });
  }
  return s_v;
}

uint32_t get_vtbl_activescript_parse32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = d2d32::build_com_vtbl32("jscript.dll", "activescript_parse", 6, {
      {0, {3, asp_QI}},
      {1, {1, asp_AddRef}},
      {2, {1, asp_Release}},
      {3, {1, asp_InitNew}},
      {4, {12, asp_AddScriptlet}},
      {5, {10, asp_ParseScriptText}},
    });
  }
  return s_v;
}

} // namespace

uint32_t create_jscript_instance32(uint32_t riid32, uint32_t ppv32) {
  if (!ppv32) return kEPointer;
  auto* eng = new (low32_calloc(1, sizeof(JScriptEngine32))) JScriptEngine32();
  eng->vtbl32 = get_vtbl_activescript32();
  eng->parse = new (low32_calloc(1, sizeof(JScriptParse32))) JScriptParse32();
  eng->parse->vtbl32 = get_vtbl_activescript_parse32();
  eng->parse->engine = eng;
  eng->rt = JS_NewRuntime();
  eng->ctx = JS_NewContext(eng->rt);
  JSValue cg = JS_Eval(eng->ctx, "function CollectGarbage(){}", 27, "<init>", JS_EVAL_TYPE_GLOBAL);
  JS_FreeValue(eng->ctx, cg);

  uint32_t hr = js_qi_common(eng, riid32, ppv32);
  uint32_t ra[1] = {to32(eng)};
  as_Release(ra, nullptr);
  URN_INFO("jscript", "CoCreateInstance(CLSID_JScript) -> hr=0x%08x eng=0x%08x", hr, to32(eng));
  return hr;
}

} // namespace urn::win32

#endif // URN_WITH_QUICKJS
