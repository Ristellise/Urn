#include "runtime/win32_types.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/win32_thunk.hpp"
#include "common/log.hpp"

#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

namespace urn::win32 {

namespace {

constexpr uint32_t kMaxTlsSlots = 1024;
constexpr uint32_t kMaxFlsSlots = 256;
constexpr uint64_t kPointerCookie = 0x5A3C96E1B472D80FULL;

using Win64FlsCbFn = void (URN_MS_ABI *)(LPVOID lpFlsData);

std::mutex g_tls_mtx;
bool g_tls_used[kMaxTlsSlots]{};
bool g_fls_used[kMaxFlsSlots]{};
Win64FlsCbFn g_fls_cb[kMaxFlsSlots]{};

thread_local void* t_tls_ext[kMaxTlsSlots]{};
thread_local void* t_fls_vals[kMaxFlsSlots]{};

URN_MS_ABI DWORD k32_TlsAlloc() {
  std::lock_guard<std::mutex> lock(g_tls_mtx);
  for (uint32_t i = 0; i < kMaxTlsSlots; ++i) {
    if (!g_tls_used[i]) {
      g_tls_used[i] = true;
      return i;
    }
  }
  cpu::set_last_error(kErrorNotEnoughMemory);
  return 0xFFFFFFFFu;
}

URN_MS_ABI LPVOID k32_TlsGetValue(DWORD idx) {
  cpu::set_last_error(kErrorSuccess);
  if (idx < 64) {
    return cpu::current_teb()->TlsSlots[idx];
  }
  if (idx < kMaxTlsSlots) {
    return t_tls_ext[idx];
  }
  cpu::set_last_error(kErrorInvalidParameter);
  return nullptr;
}

URN_MS_ABI BOOL k32_TlsSetValue(DWORD idx, LPVOID val) {
  if (idx < 64) {
    cpu::current_teb()->TlsSlots[idx] = val;
    return 1;
  }
  if (idx < kMaxTlsSlots) {
    t_tls_ext[idx] = val;
    return 1;
  }
  cpu::set_last_error(kErrorInvalidParameter);
  return 0;
}

URN_MS_ABI BOOL k32_TlsFree(DWORD idx) {
  std::lock_guard<std::mutex> lock(g_tls_mtx);
  if (idx >= kMaxTlsSlots || !g_tls_used[idx]) return 0;
  g_tls_used[idx] = false;
  return 1;
}

URN_MS_ABI DWORD k32_FlsAlloc(void* lpCallback) {
  std::lock_guard<std::mutex> lock(g_tls_mtx);
  for (uint32_t i = 0; i < kMaxFlsSlots; ++i) {
    if (!g_fls_used[i]) {
      g_fls_used[i] = true;
      g_fls_cb[i] = reinterpret_cast<Win64FlsCbFn>(lpCallback);
      return i;
    }
  }
  cpu::set_last_error(kErrorNotEnoughMemory);
  return 0xFFFFFFFFu;
}

URN_MS_ABI LPVOID k32_FlsGetValue(DWORD idx) {
  cpu::set_last_error(kErrorSuccess);
  if (idx < kMaxFlsSlots) {
    if (auto* t32 = cpu::current_teb32()) {
      return reinterpret_cast<LPVOID>(static_cast<uintptr_t>(t32->UrnFlsSlots[idx]));
    }
    return t_fls_vals[idx];
  }
  cpu::set_last_error(kErrorInvalidParameter);
  return nullptr;
}

// Win11 FlsGetValue2: identical to FlsGetValue without modifying LastError
URN_MS_ABI LPVOID k32_FlsGetValue2(DWORD idx) {
  if (idx >= kMaxFlsSlots) return nullptr;
  if (auto* t32 = cpu::current_teb32()) {
    return reinterpret_cast<LPVOID>(static_cast<uintptr_t>(t32->UrnFlsSlots[idx]));
  }
  return t_fls_vals[idx];
}

URN_MS_ABI BOOL k32_FlsSetValue(DWORD idx, LPVOID val) {
  if (idx < kMaxFlsSlots) {
    t_fls_vals[idx] = val;
    if (auto* t32 = cpu::current_teb32()) {
      t32->UrnFlsSlots[idx] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(val));
    }
    return 1;
  }
  cpu::set_last_error(kErrorInvalidParameter);
  return 0;
}

URN_MS_ABI BOOL k32_FlsFree(DWORD idx) {
  std::lock_guard<std::mutex> lock(g_tls_mtx);
  if (idx >= kMaxFlsSlots || !g_fls_used[idx]) return 0;
  g_fls_used[idx] = false;
  g_fls_cb[idx] = nullptr;
  return 1;
}

URN_MS_ABI LPVOID k32_EncodePointer(LPVOID ptr) {
  return reinterpret_cast<LPVOID>(reinterpret_cast<uintptr_t>(ptr) ^ kPointerCookie);
}

URN_MS_ABI LPVOID k32_DecodePointer(LPVOID ptr) {
  return reinterpret_cast<LPVOID>(reinterpret_cast<uintptr_t>(ptr) ^ kPointerCookie);
}

struct SLIST_ENTRY {
  SLIST_ENTRY* Next;
};

struct SLIST_HEADER_SIMPLE {
  SLIST_ENTRY* First;
  uint64_t     Count;
};

std::mutex g_slist_mtx;

URN_MS_ABI void k32_InitializeSListHead(void* list_head) {
  if (list_head) {
    std::memset(list_head, 0, 16);
  }
}

URN_MS_ABI SLIST_ENTRY* k32_InterlockedPushEntrySList(void* list_head, SLIST_ENTRY* entry) {
  if (!list_head || !entry) return nullptr;
  std::lock_guard<std::mutex> lock(g_slist_mtx);
  auto* hdr = static_cast<SLIST_HEADER_SIMPLE*>(list_head);
  SLIST_ENTRY* prev = hdr->First;
  entry->Next = prev;
  hdr->First = entry;
  ++hdr->Count;
  return prev;
}

URN_MS_ABI SLIST_ENTRY* k32_InterlockedPopEntrySList(void* list_head) {
  if (!list_head) return nullptr;
  std::lock_guard<std::mutex> lock(g_slist_mtx);
  auto* hdr = static_cast<SLIST_HEADER_SIMPLE*>(list_head);
  SLIST_ENTRY* first = hdr->First;
  if (!first) return nullptr;
  hdr->First = first->Next;
  if (hdr->Count > 0) --hdr->Count;
  return first;
}

URN_MS_ABI SLIST_ENTRY* k32_InterlockedFlushSList(void* list_head) {
  if (!list_head) return nullptr;
  std::lock_guard<std::mutex> lock(g_slist_mtx);
  auto* hdr = static_cast<SLIST_HEADER_SIMPLE*>(list_head);
  SLIST_ENTRY* first = hdr->First;
  hdr->First = nullptr;
  hdr->Count = 0;
  return first;
}

URN_MS_ABI WORD k32_QueryDepthSList(void* list_head) {
  if (!list_head) return 0;
  std::lock_guard<std::mutex> lock(g_slist_mtx);
  auto* hdr = static_cast<SLIST_HEADER_SIMPLE*>(list_head);
  return static_cast<WORD>(hdr->Count & 0xFFFFu);
}

} // namespace

void run_thread_fls_destructors() {
  bool is32 = Runtime::instance().is_32bit_process();
  auto* teb32 = is32 ? cpu::current_teb32() : nullptr;
  for (uint32_t i = 0; i < kMaxFlsSlots; ++i) {
    void* val = t_fls_vals[i];
    if (teb32 && i < 128u && teb32->UrnFlsSlots[i] != 0u) {
      val = reinterpret_cast<void*>(static_cast<uintptr_t>(teb32->UrnFlsSlots[i]));
    }
    if (!val) continue;
    Win64FlsCbFn cb = nullptr;
    {
      std::lock_guard<std::mutex> lock(g_tls_mtx);
      if (g_fls_used[i]) cb = g_fls_cb[i];
    }
    t_fls_vals[i] = nullptr;
    if (teb32 && i < 128u) teb32->UrnFlsSlots[i] = 0u;
    if (cb) {
      if (is32) {
        uint32_t arg = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(val));
        cpu::call_guest32(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cb)), &arg, 1);
      } else {
        cpu::backend().call_guest64(
            reinterpret_cast<uint64_t>(cb),
            reinterpret_cast<uint64_t>(val));
      }
    }
  }
}

void reset_thread_tls_fls_slots() {
  std::memset(t_tls_ext, 0, sizeof(t_tls_ext));
  std::memset(t_fls_vals, 0, sizeof(t_fls_vals));
  if (auto* teb64 = cpu::current_teb()) {
    std::memset(teb64->TlsSlots, 0, sizeof(teb64->TlsSlots));
    teb64->LastErrorValue = 0;
  }
  if (auto* teb32 = cpu::current_teb32()) {
    std::memset(teb32->TlsSlots, 0, sizeof(teb32->TlsSlots));
    std::memset(teb32->UrnFlsSlots, 0, sizeof(teb32->UrnFlsSlots));
    teb32->ExceptionList = 0xFFFFFFFFu;
    teb32->LastErrorValue = 0;
  }
}

void register_k32_tls(Runtime& rt) {
  URN_REG_K32(rt, "TlsAlloc",            k32_TlsAlloc);
  URN_REG_K32(rt, "TlsGetValue",         k32_TlsGetValue);
  URN_REG_K32(rt, "TlsSetValue",         k32_TlsSetValue);
  URN_REG_K32(rt, "TlsFree",             k32_TlsFree);
  URN_REG_K32(rt, "FlsAlloc",            k32_FlsAlloc);
  URN_REG_K32(rt, "FlsGetValue",         k32_FlsGetValue);
  URN_REG_K32(rt, "FlsGetValue2",        k32_FlsGetValue2);
  URN_REG_K32(rt, "FlsSetValue",         k32_FlsSetValue);
  URN_REG_K32(rt, "FlsFree",             k32_FlsFree);
  URN_REG_K32(rt, "EncodePointer",       k32_EncodePointer);
  URN_REG_K32(rt, "DecodePointer",       k32_DecodePointer);
  URN_REG_K32(rt, "InitializeSListHead",       k32_InitializeSListHead);
  URN_REG_K32(rt, "InterlockedPushEntrySList", k32_InterlockedPushEntrySList);
  URN_REG_K32(rt, "InterlockedPopEntrySList",  k32_InterlockedPopEntrySList);
  URN_REG_K32(rt, "InterlockedFlushSList",     k32_InterlockedFlushSList);
  URN_REG_K32(rt, "QueryDepthSList",           k32_QueryDepthSList);
  rt.register_api("ntdll.dll", "RtlEncodePointer",            &k32_EncodePointer);
  rt.register_api("ntdll.dll", "RtlDecodePointer",            &k32_DecodePointer);
  rt.register_api("ntdll.dll", "RtlInitializeSListHead",      &k32_InitializeSListHead);
  rt.register_api("ntdll.dll", "RtlInterlockedPushEntrySList",&k32_InterlockedPushEntrySList);
  rt.register_api("ntdll.dll", "RtlInterlockedPopEntrySList", &k32_InterlockedPopEntrySList);
  rt.register_api("ntdll.dll", "RtlInterlockedFlushSList",    &k32_InterlockedFlushSList);
  rt.register_api("ntdll.dll", "RtlQueryDepthSList",          &k32_QueryDepthSList);
}

} // namespace urn::win32
