// Direct3D DXBC Shader Reflection (`d3dcompiler_43.dll`, `d3dcompiler_46.dll`, `d3dcompiler_47.dll`)
// Parses real DXBC container chunks (`RDEF`, `ISGN`/`ISG1`, `OSGN`/`OSG1`, `PCSG`, `STAT`) and exposes
// `ID3D11ShaderReflection`, `ID3D11ShaderReflectionConstantBuffer`, `ID3D11ShaderReflectionVariable`,
// and `ID3D11ShaderReflectionType` COM objects with exact Win64 ABI vtables (note: sub-interfaces
// do NOT inherit IUnknown — slot 0 is `GetDesc`!).
#include "runtime/win32_types.hpp"
#include "common/log.hpp"
#include "cpu/exec_backend.hpp"
#include "runtime/runtime.hpp"
#include "runtime/wow32_bridge.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {

constexpr LONG kHrOk        = 0;
constexpr LONG kHrEInvalid  = static_cast<LONG>(0x80070057u);
constexpr LONG kHrEFail     = static_cast<LONG>(0x80004005u);

struct D3D11_SHADER_DESC_64 {
  uint32_t Version;
  const char* Creator;
  uint32_t Flags;
  uint32_t ConstantBuffers;
  uint32_t BoundResources;
  uint32_t InputParameters;
  uint32_t OutputParameters;
  uint32_t InstructionCount;
  uint32_t TempRegisterCount;
  uint32_t TempArrayCount;
  uint32_t DefCount;
  uint32_t DclCount;
  uint32_t TextureNormalInstructions;
  uint32_t TextureLoadInstructions;
  uint32_t TextureCompInstructions;
  uint32_t TextureBiasInstructions;
  uint32_t TextureGradientInstructions;
  uint32_t FloatInstructionCount;
  uint32_t IntInstructionCount;
  uint32_t UintInstructionCount;
  uint32_t StaticFlowControlCount;
  uint32_t DynamicFlowControlCount;
  uint32_t MacroInstructionCount;
  uint32_t ArrayInstructionCount;
  uint32_t CutInstructionCount;
  uint32_t EmitInstructionCount;
  uint32_t GSOutputTopology;
  uint32_t GSMaxOutputVertexCount;
  uint32_t InputPrimitive;
  uint32_t PatchConstantParameters;
  uint32_t cGSInstanceCount;
  uint32_t cControlPoints;
  uint32_t HSOutputPrimitive;
  uint32_t HSPartitioning;
  uint32_t TessellatorDomain;
  uint32_t cBarrierInstructions;
  uint32_t cInterlockedInstructions;
  uint32_t cTextureStoreInstructions;
};

struct D3D11_SHADER_BUFFER_DESC_64 {
  const char* Name;
  uint32_t Type;
  uint32_t Variables;
  uint32_t Size;
  uint32_t uFlags;
};

struct D3D11_SHADER_VARIABLE_DESC_64 {
  const char* Name;
  uint32_t StartOffset;
  uint32_t Size;
  uint32_t uFlags;
  void* DefaultValue;
  uint32_t StartTexture;
  uint32_t TextureSize;
  uint32_t StartSampler;
  uint32_t SamplerSize;
};

struct D3D11_SHADER_TYPE_DESC_64 {
  uint32_t Class;
  uint32_t Type;
  uint32_t Rows;
  uint32_t Columns;
  uint32_t Elements;
  uint32_t Members;
  uint32_t Offset;
  const char* Name;
};

struct D3D11_SHADER_INPUT_BIND_DESC_64 {
  const char* Name;
  uint32_t Type;
  uint32_t BindPoint;
  uint32_t BindCount;
  uint32_t uFlags;
  uint32_t ReturnType;
  uint32_t Dimension;
  uint32_t NumSamples;
};

struct D3D11_SIGNATURE_PARAMETER_DESC_V43 {
  const char* SemanticName;
  uint32_t SemanticIndex;
  uint32_t Register;
  uint32_t SystemValueType;
  uint32_t ComponentType;
  uint8_t Mask;
  uint8_t ReadWriteMask;
  uint32_t Stream;
};

struct ReflType;
struct ReflVar;
struct ReflCBuffer;
struct ReflShader;

struct ReflTypeMember {
  std::string name;
  uint32_t offset = 0;
  ReflType* type = nullptr;
};

struct ReflType {
  void** vtbl = nullptr;
  D3D11_SHADER_TYPE_DESC_64 desc{};
  std::string name_store;
  std::vector<ReflTypeMember> members;
  bool valid = true;
};

struct ReflVar {
  void** vtbl = nullptr;
  D3D11_SHADER_VARIABLE_DESC_64 desc{};
  std::string name_store;
  std::vector<uint8_t> default_val;
  ReflType* type = nullptr;
  ReflCBuffer* cbuf = nullptr;
  bool valid = true;
};

struct ReflCBuffer {
  void** vtbl = nullptr;
  D3D11_SHADER_BUFFER_DESC_64 desc{};
  std::string name_store;
  std::vector<std::unique_ptr<ReflVar>> vars;
  ReflShader* parent = nullptr;
  bool valid = true;
};

struct SigParamData {
  std::string semantic;
  uint32_t semantic_index = 0;
  uint32_t reg = 0;
  uint32_t sys_value = 0;
  uint32_t comp_type = 0;
  uint8_t mask = 0;
  uint8_t rw_mask = 0;
  uint32_t stream = 0;
  uint32_t min_prec = 0;
};

struct BindDescData {
  std::string name;
  uint32_t type = 0;
  uint32_t bind_point = 0;
  uint32_t bind_count = 0;
  uint32_t flags = 0;
  uint32_t ret_type = 0;
  uint32_t dimension = 0;
  uint32_t num_samples = 0;
};

struct ReflShader {
  void** vtbl = nullptr;
  std::atomic<uint32_t> refs{1};
  bool write_min_precision = false;
  D3D11_SHADER_DESC_64 desc{};
  std::string creator_store;
  std::vector<std::unique_ptr<ReflCBuffer>> cbuffers;
  std::vector<BindDescData> bindings;
  std::vector<SigParamData> inputs;
  std::vector<SigParamData> outputs;
  std::vector<SigParamData> patch_consts;
  std::vector<std::unique_ptr<ReflType>> owned_types;
  // Invalid sentinel objects (D3D11 reflection returns non-null invalid sentinels on miss!)
  ReflCBuffer invalid_cb{};
  ReflVar     invalid_var{};
  ReflType    invalid_type{};
  uint32_t mov_cnt = 0, movc_cnt = 0, conv_cnt = 0, bit_cnt = 0;
};

// --- Vtables ---
void* g_vt_refl_type[11]{};
void* g_vt_refl_var[4]{};
void* g_vt_refl_cb[3]{};
void* g_vt_refl_shader[22]{};

// --- ID3D11ShaderReflectionType ---
URN_MS_ABI LONG rtype_GetDesc(ReflType* self, D3D11_SHADER_TYPE_DESC_64* out) {
  if (!self || !self->valid || !out) return kHrEInvalid;
  *out = self->desc;
  return kHrOk;
}
URN_MS_ABI ReflType* rtype_GetMemberTypeByIndex(ReflType* self, uint32_t idx) {
  if (!self || !self->valid || idx >= self->members.size()) return nullptr;
  return self->members[idx].type;
}
URN_MS_ABI ReflType* rtype_GetMemberTypeByName(ReflType* self, const char* name) {
  if (!self || !self->valid || !name) return nullptr;
  for (auto& m : self->members) {
    if (m.name == name) return m.type;
  }
  return nullptr;
}
URN_MS_ABI const char* rtype_GetMemberTypeName(ReflType* self, uint32_t idx) {
  if (!self || !self->valid || idx >= self->members.size()) return nullptr;
  return self->members[idx].name.c_str();
}
URN_MS_ABI LONG rtype_IsEqual(ReflType* self, ReflType* other) {
  if (!self || !other || !self->valid || !other->valid) return 1;
  bool eq = (self->desc.Class == other->desc.Class && self->desc.Type == other->desc.Type &&
             self->desc.Rows == other->desc.Rows && self->desc.Columns == other->desc.Columns &&
             self->desc.Elements == other->desc.Elements && self->desc.Members == other->desc.Members);
  return eq ? kHrOk : 1;
}
URN_MS_ABI ReflType* rtype_GetSubType(ReflType*)      { return nullptr; }
URN_MS_ABI ReflType* rtype_GetBaseClass(ReflType*)    { return nullptr; }
URN_MS_ABI uint32_t  rtype_GetNumInterfaces(ReflType*){ return 0; }
URN_MS_ABI ReflType* rtype_GetInterfaceByIndex(ReflType*, uint32_t) { return nullptr; }
URN_MS_ABI LONG      rtype_IsOfType(ReflType*, ReflType*) { return 1; }
URN_MS_ABI LONG      rtype_ImplementsInterface(ReflType*, ReflType*) { return 1; }

// --- ID3D11ShaderReflectionVariable ---
URN_MS_ABI LONG rvar_GetDesc(ReflVar* self, D3D11_SHADER_VARIABLE_DESC_64* out) {
  if (!self || !self->valid || !out) return kHrEInvalid;
  *out = self->desc;
  return kHrOk;
}
URN_MS_ABI ReflType* rvar_GetType(ReflVar* self) {
  return (self && self->type) ? self->type : nullptr;
}
URN_MS_ABI ReflCBuffer* rvar_GetBuffer(ReflVar* self) {
  return (self && self->cbuf) ? self->cbuf : nullptr;
}
URN_MS_ABI uint32_t rvar_GetInterfaceSlot(ReflVar*, uint32_t) { return 0xFFFFFFFFu; }

// --- ID3D11ShaderReflectionConstantBuffer ---
URN_MS_ABI LONG rcb_GetDesc(ReflCBuffer* self, D3D11_SHADER_BUFFER_DESC_64* out) {
  if (!self || !self->valid || !out) return kHrEInvalid;
  *out = self->desc;
  return kHrOk;
}
URN_MS_ABI ReflVar* rcb_GetVariableByIndex(ReflCBuffer* self, uint32_t idx) {
  if (!self || !self->valid || idx >= self->vars.size()) {
    return (self && self->parent) ? &self->parent->invalid_var : nullptr;
  }
  return self->vars[idx].get();
}
URN_MS_ABI ReflVar* rcb_GetVariableByName(ReflCBuffer* self, const char* name) {
  if (self && self->valid && name) {
    for (auto& v : self->vars) {
      if (v->name_store == name) return v.get();
    }
  }
  return (self && self->parent) ? &self->parent->invalid_var : nullptr;
}

// --- ID3D11ShaderReflection ---
URN_MS_ABI LONG rsh_QueryInterface(ReflShader* self, const void*, void** ppv) {
  if (!ppv) return kHrEInvalid;
  self->refs.fetch_add(1, std::memory_order_relaxed);
  *ppv = self;
  return kHrOk;
}
URN_MS_ABI uint32_t rsh_AddRef(ReflShader* self) {
  return self->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}
URN_MS_ABI uint32_t rsh_Release(ReflShader* self) {
  uint32_t r = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (r == 0) delete self;
  return r;
}
URN_MS_ABI LONG rsh_GetDesc(ReflShader* self, D3D11_SHADER_DESC_64* out) {
  if (!self || !out) return kHrEInvalid;
  *out = self->desc;
  return kHrOk;
}
URN_MS_ABI ReflCBuffer* rsh_GetConstantBufferByIndex(ReflShader* self, uint32_t idx) {
  if (!self || idx >= self->cbuffers.size()) return self ? &self->invalid_cb : nullptr;
  return self->cbuffers[idx].get();
}
URN_MS_ABI ReflCBuffer* rsh_GetConstantBufferByName(ReflShader* self, const char* name) {
  if (self && name) {
    for (auto& cb : self->cbuffers) {
      if (cb->name_store == name) return cb.get();
    }
  }
  return self ? &self->invalid_cb : nullptr;
}
URN_MS_ABI LONG rsh_GetResourceBindingDesc(ReflShader* self, uint32_t idx, D3D11_SHADER_INPUT_BIND_DESC_64* out) {
  if (!self || !out || idx >= self->bindings.size()) return kHrEInvalid;
  const auto& b = self->bindings[idx];
  out->Name = b.name.c_str();
  out->Type = b.type;
  out->BindPoint = b.bind_point;
  out->BindCount = b.bind_count;
  out->uFlags = b.flags;
  out->ReturnType = b.ret_type;
  out->Dimension = b.dimension;
  out->NumSamples = b.num_samples;
  return kHrOk;
}
static LONG fill_sig_param(const std::vector<SigParamData>& list, uint32_t idx, bool with_minprec, void* out_raw) {
  if (!out_raw || idx >= list.size()) return kHrEInvalid;
  const auto& s = list[idx];
  auto* out = static_cast<D3D11_SIGNATURE_PARAMETER_DESC_V43*>(out_raw);
  out->SemanticName = s.semantic.c_str();
  out->SemanticIndex = s.semantic_index;
  out->Register = s.reg;
  out->SystemValueType = s.sys_value;
  out->ComponentType = s.comp_type;
  out->Mask = s.mask;
  out->ReadWriteMask = s.rw_mask;
  out->Stream = s.stream;
  if (with_minprec) {
    std::memcpy(static_cast<uint8_t*>(out_raw) + sizeof(D3D11_SIGNATURE_PARAMETER_DESC_V43), &s.min_prec, 4);
  }
  return kHrOk;
}
URN_MS_ABI LONG rsh_GetInputParameterDesc(ReflShader* self, uint32_t idx, void* out) {
  return self ? fill_sig_param(self->inputs, idx, self->write_min_precision, out) : kHrEInvalid;
}
URN_MS_ABI LONG rsh_GetOutputParameterDesc(ReflShader* self, uint32_t idx, void* out) {
  return self ? fill_sig_param(self->outputs, idx, self->write_min_precision, out) : kHrEInvalid;
}
URN_MS_ABI LONG rsh_GetPatchConstantParameterDesc(ReflShader* self, uint32_t idx, void* out) {
  return self ? fill_sig_param(self->patch_consts, idx, self->write_min_precision, out) : kHrEInvalid;
}
URN_MS_ABI ReflVar* rsh_GetVariableByName(ReflShader* self, const char* name) {
  if (self && name) {
    for (auto& cb : self->cbuffers) {
      for (auto& v : cb->vars) {
        if (v->name_store == name) return v.get();
      }
    }
  }
  return self ? &self->invalid_var : nullptr;
}
URN_MS_ABI LONG rsh_GetResourceBindingDescByName(ReflShader* self, const char* name,
                                                 D3D11_SHADER_INPUT_BIND_DESC_64* out) {
  if (!self || !name || !out) return kHrEInvalid;
  for (uint32_t i = 0; i < self->bindings.size(); ++i) {
    if (self->bindings[i].name == name) return rsh_GetResourceBindingDesc(self, i, out);
  }
  return kHrEInvalid;
}
URN_MS_ABI uint32_t rsh_GetMovCount(ReflShader* self)  { return self ? self->mov_cnt : 0; }
URN_MS_ABI uint32_t rsh_GetMovcCount(ReflShader* self) { return self ? self->movc_cnt : 0; }
URN_MS_ABI uint32_t rsh_GetConvCount(ReflShader* self) { return self ? self->conv_cnt : 0; }
URN_MS_ABI uint32_t rsh_GetBitCount(ReflShader* self)  { return self ? self->bit_cnt : 0; }
URN_MS_ABI uint32_t rsh_GetGSInputPrimitive(ReflShader* self) { return self ? self->desc.InputPrimitive : 0; }
URN_MS_ABI BOOL     rsh_IsSampleFreq(ReflShader*) { return 0; }
URN_MS_ABI uint32_t rsh_GetNumIfaceSlots(ReflShader*) { return 0; }
URN_MS_ABI LONG     rsh_GetMinFeatureLevel(ReflShader*, uint32_t* lvl) {
  if (lvl) *lvl = 0xb000u; // D3D_FEATURE_LEVEL_11_0
  return kHrOk;
}
URN_MS_ABI uint32_t rsh_GetThreadGroupSize(ReflShader*, uint32_t* x, uint32_t* y, uint32_t* z) {
  if (x) *x = 1;
  if (y) *y = 1;
  if (z) *z = 1;
  return 1;
}
URN_MS_ABI uint64_t rsh_GetRequiresFlags(ReflShader*) { return 0; }

void init_refl_vtables() {
  if (g_vt_refl_shader[0]) return;
  g_vt_refl_type[0]  = cpu::wrap_com64_slot(&rtype_GetDesc);
  g_vt_refl_type[1]  = cpu::wrap_com64_slot(&rtype_GetMemberTypeByIndex);
  g_vt_refl_type[2]  = cpu::wrap_com64_slot(&rtype_GetMemberTypeByName);
  g_vt_refl_type[3]  = cpu::wrap_com64_slot(&rtype_GetMemberTypeName);
  g_vt_refl_type[4]  = cpu::wrap_com64_slot(&rtype_IsEqual);
  g_vt_refl_type[5]  = cpu::wrap_com64_slot(&rtype_GetSubType);
  g_vt_refl_type[6]  = cpu::wrap_com64_slot(&rtype_GetBaseClass);
  g_vt_refl_type[7]  = cpu::wrap_com64_slot(&rtype_GetNumInterfaces);
  g_vt_refl_type[8]  = cpu::wrap_com64_slot(&rtype_GetInterfaceByIndex);
  g_vt_refl_type[9]  = cpu::wrap_com64_slot(&rtype_IsOfType);
  g_vt_refl_type[10] = cpu::wrap_com64_slot(&rtype_ImplementsInterface);

  g_vt_refl_var[0] = cpu::wrap_com64_slot(&rvar_GetDesc);
  g_vt_refl_var[1] = cpu::wrap_com64_slot(&rvar_GetType);
  g_vt_refl_var[2] = cpu::wrap_com64_slot(&rvar_GetBuffer);
  g_vt_refl_var[3] = cpu::wrap_com64_slot(&rvar_GetInterfaceSlot);

  g_vt_refl_cb[0] = cpu::wrap_com64_slot(&rcb_GetDesc);
  g_vt_refl_cb[1] = cpu::wrap_com64_slot(&rcb_GetVariableByIndex);
  g_vt_refl_cb[2] = cpu::wrap_com64_slot(&rcb_GetVariableByName);

  g_vt_refl_shader[0]  = cpu::wrap_com64_slot(&rsh_QueryInterface);
  g_vt_refl_shader[1]  = cpu::wrap_com64_slot(&rsh_AddRef);
  g_vt_refl_shader[2]  = cpu::wrap_com64_slot(&rsh_Release);
  g_vt_refl_shader[3]  = cpu::wrap_com64_slot(&rsh_GetDesc);
  g_vt_refl_shader[4]  = cpu::wrap_com64_slot(&rsh_GetConstantBufferByIndex);
  g_vt_refl_shader[5]  = cpu::wrap_com64_slot(&rsh_GetConstantBufferByName);
  g_vt_refl_shader[6]  = cpu::wrap_com64_slot(&rsh_GetResourceBindingDesc);
  g_vt_refl_shader[7]  = cpu::wrap_com64_slot(&rsh_GetInputParameterDesc);
  g_vt_refl_shader[8]  = cpu::wrap_com64_slot(&rsh_GetOutputParameterDesc);
  g_vt_refl_shader[9]  = cpu::wrap_com64_slot(&rsh_GetPatchConstantParameterDesc);
  g_vt_refl_shader[10] = cpu::wrap_com64_slot(&rsh_GetVariableByName);
  g_vt_refl_shader[11] = cpu::wrap_com64_slot(&rsh_GetResourceBindingDescByName);
  g_vt_refl_shader[12] = cpu::wrap_com64_slot(&rsh_GetMovCount);
  g_vt_refl_shader[13] = cpu::wrap_com64_slot(&rsh_GetMovcCount);
  g_vt_refl_shader[14] = cpu::wrap_com64_slot(&rsh_GetConvCount);
  g_vt_refl_shader[15] = cpu::wrap_com64_slot(&rsh_GetBitCount);
  g_vt_refl_shader[16] = cpu::wrap_com64_slot(&rsh_GetGSInputPrimitive);
  g_vt_refl_shader[17] = cpu::wrap_com64_slot(&rsh_IsSampleFreq);
  g_vt_refl_shader[18] = cpu::wrap_com64_slot(&rsh_GetNumIfaceSlots);
  g_vt_refl_shader[19] = cpu::wrap_com64_slot(&rsh_GetMinFeatureLevel);
  g_vt_refl_shader[20] = cpu::wrap_com64_slot(&rsh_GetThreadGroupSize);
  g_vt_refl_shader[21] = cpu::wrap_com64_slot(&rsh_GetRequiresFlags);
}

// --- DXBC Binary Parsing Helpers ---
uint32_t rd_u32(const uint8_t* p, size_t sz, size_t off) {
  if (off + 4 > sz) return 0;
  uint32_t v = 0;
  std::memcpy(&v, p + off, 4);
  return v;
}
uint16_t rd_u16(const uint8_t* p, size_t sz, size_t off) {
  if (off + 2 > sz) return 0;
  uint16_t v = 0;
  std::memcpy(&v, p + off, 2);
  return v;
}
std::string rd_cstr(const uint8_t* p, size_t sz, size_t off) {
  if (off >= sz) return {};
  size_t end = off;
  while (end < sz && p[end] != 0) ++end;
  return std::string(reinterpret_cast<const char*>(p + off), end - off);
}

ReflType* parse_rdef_type(ReflShader* sh, const uint8_t* p, size_t sz, uint32_t off,
                          bool is_rd11, std::unordered_map<uint32_t, ReflType*>& cache) {
  if (off == 0 || off + 16 > sz) return &sh->invalid_type;
  if (auto it = cache.find(off); it != cache.end()) return it->second;

  auto t = std::make_unique<ReflType>();
  ReflType* ptr = t.get();
  ptr->vtbl = g_vt_refl_type;
  cache[off] = ptr;

  ptr->desc.Class    = rd_u16(p, sz, off + 0);
  ptr->desc.Type     = rd_u16(p, sz, off + 2);
  ptr->desc.Rows     = rd_u16(p, sz, off + 4);
  ptr->desc.Columns  = rd_u16(p, sz, off + 6);
  ptr->desc.Elements = rd_u16(p, sz, off + 8);
  ptr->desc.Members  = rd_u16(p, sz, off + 10);
  uint32_t mem_off   = rd_u32(p, sz, off + 12);
  if (is_rd11 && off + 36 <= sz) {
    uint32_t name_off = rd_u32(p, sz, off + 32);
    if (name_off) ptr->name_store = rd_cstr(p, sz, name_off);
  }
  ptr->desc.Name = ptr->name_store.empty() ? nullptr : ptr->name_store.c_str();
  sh->owned_types.push_back(std::move(t));

  if (mem_off && ptr->desc.Members > 0) {
    for (uint32_t i = 0; i < ptr->desc.Members; ++i) {
      size_t mo = mem_off + i * 12u;
      if (mo + 12 > sz) break;
      ReflTypeMember m;
      m.name = rd_cstr(p, sz, rd_u32(p, sz, mo + 0));
      uint32_t mt_off = rd_u32(p, sz, mo + 4);
      m.offset = rd_u32(p, sz, mo + 8);
      m.type = parse_rdef_type(sh, p, sz, mt_off, is_rd11, cache);
      if (m.type && m.type != &sh->invalid_type) m.type->desc.Offset = m.offset;
      ptr->members.push_back(std::move(m));
    }
  }
  return ptr;
}

void parse_rdef(ReflShader* sh, const uint8_t* p, size_t sz) {
  if (sz < 28) return;
  uint32_t cb_cnt   = rd_u32(p, sz, 0);
  uint32_t cb_off   = rd_u32(p, sz, 4);
  uint32_t rb_cnt   = rd_u32(p, sz, 8);
  uint32_t rb_off   = rd_u32(p, sz, 12);
  uint32_t target   = rd_u32(p, sz, 16);
  uint32_t flags    = rd_u32(p, sz, 20);
  uint32_t cr_off   = rd_u32(p, sz, 24);
  bool is_rd11        = (sz >= 60 && std::memcmp(p + 28, "RD11", 4) == 0);
  uint32_t var_stride = is_rd11 ? 40u : 24u;
  uint32_t rb_stride  = ((target & 0xFFu) >= 0x51u) ? 40u : 32u;

  sh->desc.Version = target;
  sh->desc.Flags   = flags;
  sh->creator_store = rd_cstr(p, sz, cr_off);
  sh->desc.Creator = sh->creator_store.c_str();

  std::unordered_map<uint32_t, ReflType*> type_cache;

  for (uint32_t i = 0; i < cb_cnt; ++i) {
    size_t co = cb_off + i * 24u;
    if (co + 24 > sz) break;
    auto cb = std::make_unique<ReflCBuffer>();
    cb->vtbl = g_vt_refl_cb;
    cb->parent = sh;
    cb->name_store = rd_cstr(p, sz, rd_u32(p, sz, co + 0));
    uint32_t vcnt  = rd_u32(p, sz, co + 4);
    uint32_t voff  = rd_u32(p, sz, co + 8);
    cb->desc.Name      = cb->name_store.c_str();
    cb->desc.Variables = vcnt;
    cb->desc.Size      = rd_u32(p, sz, co + 12);
    cb->desc.uFlags    = rd_u32(p, sz, co + 16);
    cb->desc.Type      = rd_u32(p, sz, co + 20);

    for (uint32_t j = 0; j < vcnt; ++j) {
      size_t vo = voff + j * var_stride;
      if (vo + 24 > sz) break;
      auto v = std::make_unique<ReflVar>();
      v->vtbl = g_vt_refl_var;
      v->cbuf = cb.get();
      v->name_store       = rd_cstr(p, sz, rd_u32(p, sz, vo + 0));
      v->desc.Name        = v->name_store.c_str();
      v->desc.StartOffset = rd_u32(p, sz, vo + 4);
      v->desc.Size        = rd_u32(p, sz, vo + 8);
      v->desc.uFlags      = rd_u32(p, sz, vo + 12);
      uint32_t toff       = rd_u32(p, sz, vo + 16);
      uint32_t def_off    = rd_u32(p, sz, vo + 20);
      if (def_off && def_off + v->desc.Size <= sz) {
        v->default_val.assign(p + def_off, p + def_off + v->desc.Size);
        v->desc.DefaultValue = v->default_val.data();
      }
      if (is_rd11 && vo + 40 <= sz) {
        v->desc.StartTexture = rd_u32(p, sz, vo + 24);
        v->desc.TextureSize  = rd_u32(p, sz, vo + 28);
        v->desc.StartSampler = rd_u32(p, sz, vo + 32);
        v->desc.SamplerSize  = rd_u32(p, sz, vo + 36);
      } else {
        v->desc.StartTexture = 0xFFFFFFFFu;
        v->desc.StartSampler = 0xFFFFFFFFu;
      }
      v->type = parse_rdef_type(sh, p, sz, toff, is_rd11, type_cache);
      cb->vars.push_back(std::move(v));
    }
    sh->cbuffers.push_back(std::move(cb));
  }

  for (uint32_t i = 0; i < rb_cnt; ++i) {
    size_t bo = rb_off + i * rb_stride;
    if (bo + 32 > sz) break;
    BindDescData b;
    b.name        = rd_cstr(p, sz, rd_u32(p, sz, bo + 0));
    b.type        = rd_u32(p, sz, bo + 4);
    b.ret_type    = rd_u32(p, sz, bo + 8);
    b.dimension   = rd_u32(p, sz, bo + 12);
    b.num_samples = rd_u32(p, sz, bo + 16);
    b.bind_point  = rd_u32(p, sz, bo + 20);
    b.bind_count  = rd_u32(p, sz, bo + 24);
    b.flags       = rd_u32(p, sz, bo + 28);
    sh->bindings.push_back(std::move(b));
  }

  sh->desc.ConstantBuffers = static_cast<uint32_t>(sh->cbuffers.size());
  sh->desc.BoundResources  = static_cast<uint32_t>(sh->bindings.size());
}

void parse_sig(std::vector<SigParamData>& dst, const uint8_t* p, size_t sz, bool has_stream, bool has_minprec) {
  if (sz < 8) return;
  uint32_t cnt = rd_u32(p, sz, 0);
  size_t stride = 24u + (has_stream ? 4u : 0u) + (has_minprec ? 4u : 0u);
  for (uint32_t i = 0; i < cnt; ++i) {
    size_t o = 8u + i * stride;
    if (o + stride > sz) break;
    SigParamData s;
    size_t cur = o;
    if (has_stream) { s.stream = rd_u32(p, sz, cur); cur += 4; }
    s.semantic       = rd_cstr(p, sz, rd_u32(p, sz, cur + 0));
    s.semantic_index = rd_u32(p, sz, cur + 4);
    s.sys_value      = rd_u32(p, sz, cur + 8);
    s.comp_type      = rd_u32(p, sz, cur + 12);
    s.reg            = rd_u32(p, sz, cur + 16);
    uint32_t masks   = rd_u32(p, sz, cur + 20);
    s.mask           = static_cast<uint8_t>(masks & 0xFFu);
    s.rw_mask        = static_cast<uint8_t>((masks >> 8) & 0xFFu);
    if (has_minprec) s.min_prec = rd_u32(p, sz, cur + 24);
    dst.push_back(std::move(s));
  }
}

void parse_stat(ReflShader* sh, const uint8_t* p, size_t sz) {
  if (sz < 116) return;
  sh->desc.InstructionCount         = rd_u32(p, sz, 0);
  sh->desc.TempRegisterCount        = rd_u32(p, sz, 4);
  sh->desc.DefCount                 = rd_u32(p, sz, 8);
  sh->desc.DclCount                 = rd_u32(p, sz, 12);
  sh->desc.FloatInstructionCount    = rd_u32(p, sz, 16);
  sh->desc.IntInstructionCount      = rd_u32(p, sz, 20);
  sh->desc.UintInstructionCount     = rd_u32(p, sz, 24);
  sh->desc.StaticFlowControlCount   = rd_u32(p, sz, 28);
  sh->desc.DynamicFlowControlCount  = rd_u32(p, sz, 32);
  sh->desc.MacroInstructionCount    = rd_u32(p, sz, 36);
  sh->desc.TempArrayCount           = rd_u32(p, sz, 40);
  sh->desc.ArrayInstructionCount    = rd_u32(p, sz, 44);
  sh->desc.CutInstructionCount      = rd_u32(p, sz, 48);
  sh->desc.EmitInstructionCount     = rd_u32(p, sz, 52);
  sh->desc.TextureNormalInstructions   = rd_u32(p, sz, 56);
  sh->desc.TextureLoadInstructions     = rd_u32(p, sz, 60);
  sh->desc.TextureCompInstructions     = rd_u32(p, sz, 64);
  sh->desc.TextureBiasInstructions     = rd_u32(p, sz, 68);
  sh->desc.TextureGradientInstructions = rd_u32(p, sz, 72);
  sh->mov_cnt                       = rd_u32(p, sz, 76);
  sh->movc_cnt                      = rd_u32(p, sz, 80);
  sh->conv_cnt                      = rd_u32(p, sz, 84);
  sh->bit_cnt                       = rd_u32(p, sz, 88);
  sh->desc.InputPrimitive           = rd_u32(p, sz, 92);
  sh->desc.GSOutputTopology         = rd_u32(p, sz, 96);
  sh->desc.GSMaxOutputVertexCount   = rd_u32(p, sz, 100);
}

URN_MS_ABI LONG d3dc_Reflect(const void* src_data, SIZE_T src_size, const uint8_t* iid, void** ppReflector) {
  if (!src_data || src_size < 32 || !ppReflector) return kHrEInvalid;
  *ppReflector = nullptr;
  const auto* p = static_cast<const uint8_t*>(src_data);
  if (std::memcmp(p, "DXBC", 4) != 0) return kHrEFail;

  init_refl_vtables();
  auto* sh = new ReflShader();
  sh->vtbl = g_vt_refl_shader;
  sh->invalid_cb.vtbl = g_vt_refl_cb;     sh->invalid_cb.valid = false;   sh->invalid_cb.parent = sh;
  sh->invalid_var.vtbl = g_vt_refl_var;   sh->invalid_var.valid = false;  sh->invalid_var.type = &sh->invalid_type; sh->invalid_var.cbuf = &sh->invalid_cb;
  sh->invalid_type.vtbl = g_vt_refl_type; sh->invalid_type.valid = false;

  // IID_ID3D11ShaderReflection_v43 = {0a233719-...}, v46/v47 = {8d536ca1-...} (includes MinPrecision)
  if (iid && (iid[0] == 0xa1 && iid[1] == 0x6c && iid[2] == 0x53 && iid[3] == 0x8d)) {
    sh->write_min_precision = true;
  }

  uint32_t chunk_cnt = rd_u32(p, src_size, 28);
  for (uint32_t i = 0; i < chunk_cnt; ++i) {
    uint32_t coff = rd_u32(p, src_size, 32 + i * 4u);
    if (coff + 8 > src_size) continue;
    const uint8_t* tag = p + coff;
    uint32_t csz = rd_u32(p, src_size, coff + 4);
    if (coff + 8 + csz > src_size) continue;
    const uint8_t* cp = p + coff + 8;

    if (std::memcmp(tag, "RDEF", 4) == 0)      parse_rdef(sh, cp, csz);
    else if (std::memcmp(tag, "ISGN", 4) == 0) parse_sig(sh->inputs, cp, csz, false, false);
    else if (std::memcmp(tag, "ISG1", 4) == 0) parse_sig(sh->inputs, cp, csz, true, true);
    else if (std::memcmp(tag, "OSGN", 4) == 0) parse_sig(sh->outputs, cp, csz, false, false);
    else if (std::memcmp(tag, "OSG5", 4) == 0) parse_sig(sh->outputs, cp, csz, true, false);
    else if (std::memcmp(tag, "OSG1", 4) == 0) parse_sig(sh->outputs, cp, csz, true, true);
    else if (std::memcmp(tag, "PCSG", 4) == 0) parse_sig(sh->patch_consts, cp, csz, false, false);
    else if (std::memcmp(tag, "STAT", 4) == 0) parse_stat(sh, cp, csz);
  }

  sh->desc.InputParameters         = static_cast<uint32_t>(sh->inputs.size());
  sh->desc.OutputParameters        = static_cast<uint32_t>(sh->outputs.size());
  sh->desc.PatchConstantParameters = static_cast<uint32_t>(sh->patch_consts.size());
  *ppReflector = sh;
  return kHrOk;
}

uint32_t w32_D3DReflect(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0;
  return 0x80004001u; // E_NOTIMPL
}

} // namespace

void register_d3dcompiler_apis(Runtime& rt) {
  for (const char* dll : {"d3dcompiler_43.dll", "d3dcompiler_46.dll", "d3dcompiler_47.dll"}) {
    rt.register_api_with_32(dll, "D3DReflect", &d3dc_Reflect, 4, w32_D3DReflect);
  }
}

} // namespace urn::win32
