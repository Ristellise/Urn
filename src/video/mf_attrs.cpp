#include "cpu/exec_backend.hpp"
#include "video/mf_internal.hpp"
#include "common/log.hpp"

#include <algorithm>
#include <cstring>

namespace urn::video {

namespace {

constexpr LONG kMF_E_ATTRIBUTENOTFOUND = static_cast<LONG>(0xC00D36E6u);
constexpr LONG kE_INVALIDARG           = static_cast<LONG>(0x80070057u);
constexpr LONG kE_POINTER              = static_cast<LONG>(0x80004003u);

// Generic IUnknown for MfAttributes / MfMediaBuffer / MfSample
template <typename T>
URN_MS_ABI LONG mf_qi_self(T* self, const MfGuid*, void** ppv) {
  if (!ppv) return kE_POINTER;
  self->refs.fetch_add(1);
  *ppv = self;
  return 0;
}
template <typename T> URN_MS_ABI ULONG mf_addref(T* self) { return self->refs.fetch_add(1) + 1; }
template <typename T> URN_MS_ABI ULONG mf_release(T* self) {
  ULONG r = self->refs.fetch_sub(1) - 1;
  if (r == 0) delete self;
  return r;
}

// --- IMFAttributes (indices 3..32) + IMFMediaType (33..37) ---
URN_MS_ABI LONG attr_GetItem(MfAttributes* self, const MfGuid* k, void* pv) {
  if (!k) return kE_INVALIDARG;
  auto it = self->map.find(*k);
  if (it == self->map.end()) return kMF_E_ATTRIBUTENOTFOUND;
  if (pv) {
    std::memset(pv, 0, 24);
    auto* p = static_cast<uint8_t*>(pv);
    WORD vt = static_cast<WORD>(it->second.type);
    std::memcpy(p, &vt, 2);
    if (vt == 19 || vt == 21) std::memcpy(p + 8, &it->second.u64, 8);
  }
  return 0;
}
URN_MS_ABI LONG attr_GetItemType(MfAttributes* self, const MfGuid* k, DWORD* out) {
  if (!k || !out) return kE_INVALIDARG;
  auto it = self->map.find(*k);
  if (it == self->map.end()) return kMF_E_ATTRIBUTENOTFOUND;
  *out = it->second.type;
  return 0;
}
URN_MS_ABI LONG attr_CompareItem(MfAttributes*, const MfGuid*, const void*, BOOL* res) { if (res) *res = 0; return 0; }
URN_MS_ABI LONG attr_Compare(MfAttributes*, void*, DWORD, BOOL* res) { if (res) *res = 0; return 0; }
URN_MS_ABI LONG attr_GetUINT32(MfAttributes* self, const MfGuid* k, DWORD* out) {
  if (!k || !out) return kE_INVALIDARG;
  auto it = self->map.find(*k);
  if (it == self->map.end()) return kMF_E_ATTRIBUTENOTFOUND;
  *out = static_cast<DWORD>(it->second.u64);
  return 0;
}
URN_MS_ABI LONG attr_GetUINT64(MfAttributes* self, const MfGuid* k, uint64_t* out) {
  if (!k || !out) return kE_INVALIDARG;
  auto it = self->map.find(*k);
  if (it == self->map.end()) return kMF_E_ATTRIBUTENOTFOUND;
  *out = it->second.u64;
  return 0;
}
URN_MS_ABI LONG attr_GetDouble(MfAttributes* self, const MfGuid* k, double* out) {
  if (!k || !out) return kE_INVALIDARG;
  auto it = self->map.find(*k);
  if (it == self->map.end()) return kMF_E_ATTRIBUTENOTFOUND;
  *out = it->second.dbl;
  return 0;
}
URN_MS_ABI LONG attr_GetGUID(MfAttributes* self, const MfGuid* k, MfGuid* out) {
  if (!k || !out) return kE_INVALIDARG;
  auto it = self->map.find(*k);
  if (it == self->map.end()) return kMF_E_ATTRIBUTENOTFOUND;
  *out = it->second.guid;
  return 0;
}
URN_MS_ABI LONG attr_GetStringLength(MfAttributes* self, const MfGuid* k, DWORD* out) {
  if (!k || !out) return kE_INVALIDARG;
  auto it = self->map.find(*k);
  if (it == self->map.end()) return kMF_E_ATTRIBUTENOTFOUND;
  *out = static_cast<DWORD>(it->second.str.size());
  return 0;
}
URN_MS_ABI LONG attr_GetString(MfAttributes* self, const MfGuid* k, LPWSTR buf, DWORD buf_sz, DWORD* out_len) {
  if (!k || !buf) return kE_INVALIDARG;
  auto it = self->map.find(*k);
  if (it == self->map.end()) return kMF_E_ATTRIBUTENOTFOUND;
  DWORD copy = static_cast<DWORD>(std::min<size_t>(it->second.str.size(), buf_sz ? buf_sz - 1 : 0));
  if (copy > 0) std::memcpy(buf, it->second.str.data(), copy * sizeof(char16_t));
  if (buf_sz > 0) buf[copy] = 0;
  if (out_len) *out_len = copy;
  return 0;
}
URN_MS_ABI LONG attr_GetAllocatedString(MfAttributes*, const MfGuid*, LPWSTR*, DWORD*) { return kMF_E_ATTRIBUTENOTFOUND; }
URN_MS_ABI LONG attr_GetBlobSize(MfAttributes* self, const MfGuid* k, DWORD* out) {
  if (!k || !out) return kE_INVALIDARG;
  auto it = self->map.find(*k);
  if (it == self->map.end()) return kMF_E_ATTRIBUTENOTFOUND;
  *out = static_cast<DWORD>(it->second.blob.size());
  return 0;
}
URN_MS_ABI LONG attr_GetBlob(MfAttributes* self, const MfGuid* k, BYTE* buf, DWORD sz, DWORD* out) {
  if (!k || !buf) return kE_INVALIDARG;
  auto it = self->map.find(*k);
  if (it == self->map.end()) return kMF_E_ATTRIBUTENOTFOUND;
  DWORD n = std::min<DWORD>(sz, static_cast<DWORD>(it->second.blob.size()));
  if (n > 0) std::memcpy(buf, it->second.blob.data(), n);
  if (out) *out = n;
  return 0;
}
URN_MS_ABI LONG attr_GetAllocatedBlob(MfAttributes*, const MfGuid*, BYTE**, DWORD*) { return kMF_E_ATTRIBUTENOTFOUND; }
URN_MS_ABI LONG attr_GetUnknown(MfAttributes* self, const MfGuid* k, const MfGuid*, void** ppv) {
  if (!k || !ppv) return kE_INVALIDARG;
  auto it = self->map.find(*k);
  if (it == self->map.end() || !it->second.unk) return kMF_E_ATTRIBUTENOTFOUND;
  *ppv = it->second.unk;
  return 0;
}
URN_MS_ABI LONG attr_SetItem(MfAttributes*, const MfGuid*, const void*) { return 0; }
URN_MS_ABI LONG attr_DeleteItem(MfAttributes* self, const MfGuid* k) { if (k) self->map.erase(*k); return 0; }
URN_MS_ABI LONG attr_DeleteAllItems(MfAttributes* self) { self->map.clear(); return 0; }
URN_MS_ABI LONG attr_SetUINT32(MfAttributes* self, const MfGuid* k, DWORD v) {
  if (!k) return kE_INVALIDARG;
  mf_attr_set_u32(self, *k, v);
  return 0;
}
URN_MS_ABI LONG attr_SetUINT64(MfAttributes* self, const MfGuid* k, uint64_t v) {
  if (!k) return kE_INVALIDARG;
  mf_attr_set_u64(self, *k, v);
  return 0;
}
URN_MS_ABI LONG attr_SetDouble(MfAttributes* self, const MfGuid* k, double v) {
  if (!k) return kE_INVALIDARG;
  AttrVal av; av.type = 5; av.dbl = v;
  self->map[*k] = std::move(av);
  return 0;
}
URN_MS_ABI LONG attr_SetGUID(MfAttributes* self, const MfGuid* k, const MfGuid* g) {
  if (!k || !g) return kE_INVALIDARG;
  mf_attr_set_guid(self, *k, *g);
  return 0;
}
URN_MS_ABI LONG attr_SetString(MfAttributes* self, const MfGuid* k, LPCWSTR s) {
  if (!k) return kE_INVALIDARG;
  AttrVal av; av.type = 31;
  if (s) av.str.assign(s, w16len(s));
  self->map[*k] = std::move(av);
  return 0;
}
URN_MS_ABI LONG attr_SetBlob(MfAttributes* self, const MfGuid* k, const BYTE* b, DWORD sz) {
  if (!k) return kE_INVALIDARG;
  AttrVal av; av.type = 65;
  if (b && sz > 0) av.blob.assign(b, b + sz);
  self->map[*k] = std::move(av);
  return 0;
}
URN_MS_ABI LONG attr_SetUnknown(MfAttributes* self, const MfGuid* k, void* u) {
  if (!k) return kE_INVALIDARG;
  AttrVal av; av.type = 13; av.unk = u;
  self->map[*k] = std::move(av);
  return 0;
}
URN_MS_ABI LONG attr_LockStore(MfAttributes*)   { return 0; }
URN_MS_ABI LONG attr_UnlockStore(MfAttributes*) { return 0; }
URN_MS_ABI LONG attr_GetCount(MfAttributes* self, DWORD* out) { if (out) *out = static_cast<DWORD>(self->map.size()); return 0; }
URN_MS_ABI LONG attr_GetItemByIndex(MfAttributes*, DWORD, MfGuid*, void*) { return kMF_E_ATTRIBUTENOTFOUND; }
URN_MS_ABI LONG attr_CopyAllItems(MfAttributes* self, MfAttributes* dest) {
  if (dest) dest->map = self->map;
  return 0;
}

// IMFMediaType extra methods (33..37)
URN_MS_ABI LONG mt_GetMajorType(MfAttributes* self, MfGuid* out) { return attr_GetGUID(self, &kMF_MT_MAJOR_TYPE, out); }
URN_MS_ABI LONG mt_IsCompressedFormat(MfAttributes*, BOOL* out) { if (out) *out = 0; return 0; }
URN_MS_ABI LONG mt_IsEqual(MfAttributes*, void*, DWORD* flags) { if (flags) *flags = 0; return 1; }
URN_MS_ABI LONG mt_GetRepresentation(MfAttributes*, MfGuid, void**) { return static_cast<LONG>(0x80004001u); }
URN_MS_ABI LONG mt_FreeRepresentation(MfAttributes*, MfGuid, void*) { return 0; }

static const void* const* get_kVtblMediaType() {
#if defined(URN_HOST_X86_64)
  static const void* const k[] = {
  reinterpret_cast<const void*>(&mf_qi_self<MfAttributes>),
  reinterpret_cast<const void*>(&mf_addref<MfAttributes>),
  reinterpret_cast<const void*>(&mf_release<MfAttributes>),
  reinterpret_cast<const void*>(&attr_GetItem),
  reinterpret_cast<const void*>(&attr_GetItemType),
  reinterpret_cast<const void*>(&attr_CompareItem),
  reinterpret_cast<const void*>(&attr_Compare),
  reinterpret_cast<const void*>(&attr_GetUINT32),
  reinterpret_cast<const void*>(&attr_GetUINT64),
  reinterpret_cast<const void*>(&attr_GetDouble),
  reinterpret_cast<const void*>(&attr_GetGUID),
  reinterpret_cast<const void*>(&attr_GetStringLength),
  reinterpret_cast<const void*>(&attr_GetString),
  reinterpret_cast<const void*>(&attr_GetAllocatedString),
  reinterpret_cast<const void*>(&attr_GetBlobSize),
  reinterpret_cast<const void*>(&attr_GetBlob),
  reinterpret_cast<const void*>(&attr_GetAllocatedBlob),
  reinterpret_cast<const void*>(&attr_GetUnknown),
  reinterpret_cast<const void*>(&attr_SetItem),
  reinterpret_cast<const void*>(&attr_DeleteItem),
  reinterpret_cast<const void*>(&attr_DeleteAllItems),
  reinterpret_cast<const void*>(&attr_SetUINT32),
  reinterpret_cast<const void*>(&attr_SetUINT64),
  reinterpret_cast<const void*>(&attr_SetDouble),
  reinterpret_cast<const void*>(&attr_SetGUID),
  reinterpret_cast<const void*>(&attr_SetString),
  reinterpret_cast<const void*>(&attr_SetBlob),
  reinterpret_cast<const void*>(&attr_SetUnknown),
  reinterpret_cast<const void*>(&attr_LockStore),
  reinterpret_cast<const void*>(&attr_UnlockStore),
  reinterpret_cast<const void*>(&attr_GetCount),
  reinterpret_cast<const void*>(&attr_GetItemByIndex),
  reinterpret_cast<const void*>(&attr_CopyAllItems),
  reinterpret_cast<const void*>(&mt_GetMajorType),
  reinterpret_cast<const void*>(&mt_IsCompressedFormat),
  reinterpret_cast<const void*>(&mt_IsEqual),
  reinterpret_cast<const void*>(&mt_GetRepresentation),
  reinterpret_cast<const void*>(&mt_FreeRepresentation),
};
  return k;
#else
  static void* const k[] = {
    reinterpret_cast<const void*>(&mf_qi_self<MfAttributes>),
    reinterpret_cast<const void*>(&mf_addref<MfAttributes>),
    reinterpret_cast<const void*>(&mf_release<MfAttributes>),
    ::urn::cpu::wrap_com64_slot(&attr_GetItem),
    ::urn::cpu::wrap_com64_slot(&attr_GetItemType),
    ::urn::cpu::wrap_com64_slot(&attr_CompareItem),
    ::urn::cpu::wrap_com64_slot(&attr_Compare),
    ::urn::cpu::wrap_com64_slot(&attr_GetUINT32),
    ::urn::cpu::wrap_com64_slot(&attr_GetUINT64),
    ::urn::cpu::wrap_com64_slot(&attr_GetDouble),
    ::urn::cpu::wrap_com64_slot(&attr_GetGUID),
    ::urn::cpu::wrap_com64_slot(&attr_GetStringLength),
    ::urn::cpu::wrap_com64_slot(&attr_GetString),
    ::urn::cpu::wrap_com64_slot(&attr_GetAllocatedString),
    ::urn::cpu::wrap_com64_slot(&attr_GetBlobSize),
    ::urn::cpu::wrap_com64_slot(&attr_GetBlob),
    ::urn::cpu::wrap_com64_slot(&attr_GetAllocatedBlob),
    ::urn::cpu::wrap_com64_slot(&attr_GetUnknown),
    ::urn::cpu::wrap_com64_slot(&attr_SetItem),
    ::urn::cpu::wrap_com64_slot(&attr_DeleteItem),
    ::urn::cpu::wrap_com64_slot(&attr_DeleteAllItems),
    ::urn::cpu::wrap_com64_slot(&attr_SetUINT32),
    ::urn::cpu::wrap_com64_slot(&attr_SetUINT64),
    ::urn::cpu::wrap_com64_slot(&attr_SetDouble),
    ::urn::cpu::wrap_com64_slot(&attr_SetGUID),
    ::urn::cpu::wrap_com64_slot(&attr_SetString),
    ::urn::cpu::wrap_com64_slot(&attr_SetBlob),
    ::urn::cpu::wrap_com64_slot(&attr_SetUnknown),
    ::urn::cpu::wrap_com64_slot(&attr_LockStore),
    ::urn::cpu::wrap_com64_slot(&attr_UnlockStore),
    ::urn::cpu::wrap_com64_slot(&attr_GetCount),
    ::urn::cpu::wrap_com64_slot(&attr_GetItemByIndex),
    ::urn::cpu::wrap_com64_slot(&attr_CopyAllItems),
    ::urn::cpu::wrap_com64_slot(&mt_GetMajorType),
    ::urn::cpu::wrap_com64_slot(&mt_IsCompressedFormat),
    ::urn::cpu::wrap_com64_slot(&mt_IsEqual),
    ::urn::cpu::wrap_com64_slot(&mt_GetRepresentation),
    ::urn::cpu::wrap_com64_slot(&mt_FreeRepresentation),
  };
  return k;
#endif
}

// --- IMFMediaBuffer (indices 3..7) ---
URN_MS_ABI LONG buf_Lock(MfMediaBuffer* self, BYTE** ppb, DWORD* max_len, DWORD* cur_len) {
  if (ppb) *ppb = self->data.data();
  if (max_len) *max_len = static_cast<DWORD>(self->data.size());
  if (cur_len) *cur_len = self->cur_len;
  return 0;
}
URN_MS_ABI LONG buf_Unlock(MfMediaBuffer*) { return 0; }
URN_MS_ABI LONG buf_GetCurrentLength(MfMediaBuffer* self, DWORD* out) { if (out) *out = self->cur_len; return 0; }
URN_MS_ABI LONG buf_SetCurrentLength(MfMediaBuffer* self, DWORD len)  { self->cur_len = len; return 0; }
URN_MS_ABI LONG buf_GetMaxLength(MfMediaBuffer* self, DWORD* out)     { if (out) *out = static_cast<DWORD>(self->data.size()); return 0; }

static const void* const* get_kVtblMediaBuffer() {
#if defined(URN_HOST_X86_64)
  static const void* const k[] = {
  reinterpret_cast<const void*>(&mf_qi_self<MfMediaBuffer>),
  reinterpret_cast<const void*>(&mf_addref<MfMediaBuffer>),
  reinterpret_cast<const void*>(&mf_release<MfMediaBuffer>),
  reinterpret_cast<const void*>(&buf_Lock),
  reinterpret_cast<const void*>(&buf_Unlock),
  reinterpret_cast<const void*>(&buf_GetCurrentLength),
  reinterpret_cast<const void*>(&buf_SetCurrentLength),
  reinterpret_cast<const void*>(&buf_GetMaxLength),
};
  return k;
#else
  static void* const k[] = {
    reinterpret_cast<const void*>(&mf_qi_self<MfMediaBuffer>),
    reinterpret_cast<const void*>(&mf_addref<MfMediaBuffer>),
    reinterpret_cast<const void*>(&mf_release<MfMediaBuffer>),
    ::urn::cpu::wrap_com64_slot(&buf_Lock),
    ::urn::cpu::wrap_com64_slot(&buf_Unlock),
    ::urn::cpu::wrap_com64_slot(&buf_GetCurrentLength),
    ::urn::cpu::wrap_com64_slot(&buf_SetCurrentLength),
    ::urn::cpu::wrap_com64_slot(&buf_GetMaxLength),
  };
  return k;
#endif
}

// --- IMFSample (inherits IMFAttributes 3..32, sample methods 33..45) ---
URN_MS_ABI ULONG smp_Release(MfSample* self) {
  ULONG r = self->refs.fetch_sub(1) - 1;
  if (r == 0) {
    for (auto* b : self->buffers) mf_release(b);
    delete self;
  }
  return r;
}
URN_MS_ABI LONG smp_GetSampleFlags(MfSample* s, DWORD* f)    { if (f) *f = s->sample_flags; return 0; }
URN_MS_ABI LONG smp_SetSampleFlags(MfSample* s, DWORD f)     { s->sample_flags = f; return 0; }
URN_MS_ABI LONG smp_GetSampleTime(MfSample* s, int64_t* t)   { if (t) *t = s->sample_time; return 0; }
URN_MS_ABI LONG smp_SetSampleTime(MfSample* s, int64_t t)    { s->sample_time = t; return 0; }
URN_MS_ABI LONG smp_GetSampleDuration(MfSample* s, int64_t* d) { if (d) *d = s->sample_duration; return 0; }
URN_MS_ABI LONG smp_SetSampleDuration(MfSample* s, int64_t d)  { s->sample_duration = d; return 0; }
URN_MS_ABI LONG smp_GetBufferCount(MfSample* s, DWORD* c)    { if (c) *c = static_cast<DWORD>(s->buffers.size()); return 0; }
URN_MS_ABI LONG smp_GetBufferByIndex(MfSample* s, DWORD idx, MfMediaBuffer** out) {
  if (!out || idx >= s->buffers.size()) return kE_INVALIDARG;
  s->buffers[idx]->refs.fetch_add(1);
  *out = s->buffers[idx];
  return 0;
}
URN_MS_ABI LONG smp_ConvertToContiguousBuffer(MfSample* s, MfMediaBuffer** out) {
  return smp_GetBufferByIndex(s, 0, out);
}
URN_MS_ABI LONG smp_AddBuffer(MfSample* s, MfMediaBuffer* b) {
  if (!b) return kE_INVALIDARG;
  b->refs.fetch_add(1);
  s->buffers.push_back(b);
  return 0;
}
URN_MS_ABI LONG smp_RemoveBufferByIndex(MfSample* s, DWORD idx) {
  if (idx < s->buffers.size()) { mf_release(s->buffers[idx]); s->buffers.erase(s->buffers.begin() + idx); }
  return 0;
}
URN_MS_ABI LONG smp_RemoveAllBuffers(MfSample* s) {
  for (auto* b : s->buffers) mf_release(b);
  s->buffers.clear();
  return 0;
}
URN_MS_ABI LONG smp_GetTotalLength(MfSample* s, DWORD* out) {
  DWORD tot = 0;
  for (auto* b : s->buffers) tot += b->cur_len;
  if (out) *out = tot;
  return 0;
}
URN_MS_ABI LONG smp_CopyToBuffer(MfSample* s, MfMediaBuffer* dst) {
  if (!dst || s->buffers.empty()) return 0;
  auto* src = s->buffers[0];
  size_t n = std::min<size_t>(src->cur_len, dst->data.size());
  if (n > 0) std::memcpy(dst->data.data(), src->data.data(), n);
  dst->cur_len = static_cast<DWORD>(n);
  return 0;
}

// Note: MfSample has identical layout prefix (vtbl, refs, map) as MfAttributes!
static const void* const* get_kVtblSample() {
#if defined(URN_HOST_X86_64)
  static const void* const k[] = {
  reinterpret_cast<const void*>(&mf_qi_self<MfSample>),
  reinterpret_cast<const void*>(&mf_addref<MfSample>),
  reinterpret_cast<const void*>(&smp_Release),
  reinterpret_cast<const void*>(&attr_GetItem),
  reinterpret_cast<const void*>(&attr_GetItemType),
  reinterpret_cast<const void*>(&attr_CompareItem),
  reinterpret_cast<const void*>(&attr_Compare),
  reinterpret_cast<const void*>(&attr_GetUINT32),
  reinterpret_cast<const void*>(&attr_GetUINT64),
  reinterpret_cast<const void*>(&attr_GetDouble),
  reinterpret_cast<const void*>(&attr_GetGUID),
  reinterpret_cast<const void*>(&attr_GetStringLength),
  reinterpret_cast<const void*>(&attr_GetString),
  reinterpret_cast<const void*>(&attr_GetAllocatedString),
  reinterpret_cast<const void*>(&attr_GetBlobSize),
  reinterpret_cast<const void*>(&attr_GetBlob),
  reinterpret_cast<const void*>(&attr_GetAllocatedBlob),
  reinterpret_cast<const void*>(&attr_GetUnknown),
  reinterpret_cast<const void*>(&attr_SetItem),
  reinterpret_cast<const void*>(&attr_DeleteItem),
  reinterpret_cast<const void*>(&attr_DeleteAllItems),
  reinterpret_cast<const void*>(&attr_SetUINT32),
  reinterpret_cast<const void*>(&attr_SetUINT64),
  reinterpret_cast<const void*>(&attr_SetDouble),
  reinterpret_cast<const void*>(&attr_SetGUID),
  reinterpret_cast<const void*>(&attr_SetString),
  reinterpret_cast<const void*>(&attr_SetBlob),
  reinterpret_cast<const void*>(&attr_SetUnknown),
  reinterpret_cast<const void*>(&attr_LockStore),
  reinterpret_cast<const void*>(&attr_UnlockStore),
  reinterpret_cast<const void*>(&attr_GetCount),
  reinterpret_cast<const void*>(&attr_GetItemByIndex),
  reinterpret_cast<const void*>(&attr_CopyAllItems),
  reinterpret_cast<const void*>(&smp_GetSampleFlags),
  reinterpret_cast<const void*>(&smp_SetSampleFlags),
  reinterpret_cast<const void*>(&smp_GetSampleTime),
  reinterpret_cast<const void*>(&smp_SetSampleTime),
  reinterpret_cast<const void*>(&smp_GetSampleDuration),
  reinterpret_cast<const void*>(&smp_SetSampleDuration),
  reinterpret_cast<const void*>(&smp_GetBufferCount),
  reinterpret_cast<const void*>(&smp_GetBufferByIndex),
  reinterpret_cast<const void*>(&smp_ConvertToContiguousBuffer),
  reinterpret_cast<const void*>(&smp_AddBuffer),
  reinterpret_cast<const void*>(&smp_RemoveBufferByIndex),
  reinterpret_cast<const void*>(&smp_RemoveAllBuffers),
  reinterpret_cast<const void*>(&smp_GetTotalLength),
  reinterpret_cast<const void*>(&smp_CopyToBuffer),
};
  return k;
#else
  static void* const k[] = {
    reinterpret_cast<const void*>(&mf_qi_self<MfSample>),
    reinterpret_cast<const void*>(&mf_addref<MfSample>),
    ::urn::cpu::wrap_com64_slot(&smp_Release),
    ::urn::cpu::wrap_com64_slot(&attr_GetItem),
    ::urn::cpu::wrap_com64_slot(&attr_GetItemType),
    ::urn::cpu::wrap_com64_slot(&attr_CompareItem),
    ::urn::cpu::wrap_com64_slot(&attr_Compare),
    ::urn::cpu::wrap_com64_slot(&attr_GetUINT32),
    ::urn::cpu::wrap_com64_slot(&attr_GetUINT64),
    ::urn::cpu::wrap_com64_slot(&attr_GetDouble),
    ::urn::cpu::wrap_com64_slot(&attr_GetGUID),
    ::urn::cpu::wrap_com64_slot(&attr_GetStringLength),
    ::urn::cpu::wrap_com64_slot(&attr_GetString),
    ::urn::cpu::wrap_com64_slot(&attr_GetAllocatedString),
    ::urn::cpu::wrap_com64_slot(&attr_GetBlobSize),
    ::urn::cpu::wrap_com64_slot(&attr_GetBlob),
    ::urn::cpu::wrap_com64_slot(&attr_GetAllocatedBlob),
    ::urn::cpu::wrap_com64_slot(&attr_GetUnknown),
    ::urn::cpu::wrap_com64_slot(&attr_SetItem),
    ::urn::cpu::wrap_com64_slot(&attr_DeleteItem),
    ::urn::cpu::wrap_com64_slot(&attr_DeleteAllItems),
    ::urn::cpu::wrap_com64_slot(&attr_SetUINT32),
    ::urn::cpu::wrap_com64_slot(&attr_SetUINT64),
    ::urn::cpu::wrap_com64_slot(&attr_SetDouble),
    ::urn::cpu::wrap_com64_slot(&attr_SetGUID),
    ::urn::cpu::wrap_com64_slot(&attr_SetString),
    ::urn::cpu::wrap_com64_slot(&attr_SetBlob),
    ::urn::cpu::wrap_com64_slot(&attr_SetUnknown),
    ::urn::cpu::wrap_com64_slot(&attr_LockStore),
    ::urn::cpu::wrap_com64_slot(&attr_UnlockStore),
    ::urn::cpu::wrap_com64_slot(&attr_GetCount),
    ::urn::cpu::wrap_com64_slot(&attr_GetItemByIndex),
    ::urn::cpu::wrap_com64_slot(&attr_CopyAllItems),
    ::urn::cpu::wrap_com64_slot(&smp_GetSampleFlags),
    ::urn::cpu::wrap_com64_slot(&smp_SetSampleFlags),
    ::urn::cpu::wrap_com64_slot(&smp_GetSampleTime),
    ::urn::cpu::wrap_com64_slot(&smp_SetSampleTime),
    ::urn::cpu::wrap_com64_slot(&smp_GetSampleDuration),
    ::urn::cpu::wrap_com64_slot(&smp_SetSampleDuration),
    ::urn::cpu::wrap_com64_slot(&smp_GetBufferCount),
    ::urn::cpu::wrap_com64_slot(&smp_GetBufferByIndex),
    ::urn::cpu::wrap_com64_slot(&smp_ConvertToContiguousBuffer),
    ::urn::cpu::wrap_com64_slot(&smp_AddBuffer),
    ::urn::cpu::wrap_com64_slot(&smp_RemoveBufferByIndex),
    ::urn::cpu::wrap_com64_slot(&smp_RemoveAllBuffers),
    ::urn::cpu::wrap_com64_slot(&smp_GetTotalLength),
    ::urn::cpu::wrap_com64_slot(&smp_CopyToBuffer),
  };
  return k;
#endif
}

} // namespace

MfAttributes* create_mf_attributes(bool /*is_media_type*/) {
  auto* a = new MfAttributes{};
  a->vtbl = get_kVtblMediaType();
  return a;
}

MfMediaBuffer* create_mf_buffer(size_t capacity) {
  auto* b = new MfMediaBuffer{};
  b->vtbl = get_kVtblMediaBuffer();
  b->data.resize(capacity, 0);
  return b;
}

MfSample* create_mf_sample() {
  auto* s = new MfSample{};
  s->vtbl = get_kVtblSample();
  return s;
}

void mf_attr_set_u32(MfAttributes* a, const MfGuid& k, uint32_t v) {
  AttrVal av; av.type = 19; av.u64 = v;
  a->map[k] = std::move(av);
}

void mf_attr_set_u64(MfAttributes* a, const MfGuid& k, uint64_t v) {
  AttrVal av; av.type = 21; av.u64 = v;
  a->map[k] = std::move(av);
}

void mf_attr_set_guid(MfAttributes* a, const MfGuid& k, const MfGuid& g) {
  AttrVal av; av.type = 72; av.guid = g;
  a->map[k] = std::move(av);
}

bool mf_attr_get_guid(const MfAttributes* a, const MfGuid& k, MfGuid* out) {
  if (!a || !out) return false;
  auto it = a->map.find(k);
  if (it == a->map.end() || it->second.type != 72) return false;
  *out = it->second.guid;
  return true;
}

} // namespace urn::video
