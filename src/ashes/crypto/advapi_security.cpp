#include "runtime/win32_types.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "runtime/wow32_bridge.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <atomic>
#include <cstring>

namespace urn::win32 {

namespace {

// Self-relative Win32 SECURITY_DESCRIPTOR header (20 bytes) + minimal 8-byte empty ACL
// Total synthetic descriptor = 28 bytes (valid Revision=1, Control=SE_SELF_RELATIVE|SE_DACL_PRESENT).
constexpr uint32_t kMinSdBytes = 28u;

void write_default_sd(void* dst) {
  auto* b = static_cast<uint8_t*>(dst);
  std::memset(b, 0, kMinSdBytes);
  b[0] = 1;                // Revision = SECURITY_DESCRIPTOR_REVISION
  uint16_t ctrl = 0x8014u; // SE_SELF_RELATIVE | SE_DACL_PRESENT | SE_SACL_PRESENT
  std::memcpy(b + 2, &ctrl, 2);
  uint32_t acl_off = 20u;
  std::memcpy(b + 12, &acl_off, 4); // Sacl offset
  std::memcpy(b + 16, &acl_off, 4); // Dacl offset
  // Valid empty ACL at +20 (8 bytes): Revision=2, Sbz1=0, AclSize=8, AceCount=0, Sbz2=0
  b[20] = 2;
  uint16_t acl_sz = 8;
  std::memcpy(b + 22, &acl_sz, 2);
}

void* default_empty_acl() {
  static void* s_acl = nullptr;
  if (!s_acl) {
    s_acl = low32_calloc(1, 16);
    if (s_acl) {
      auto* b = static_cast<uint8_t*>(s_acl);
      b[0] = 2; // ACL_REVISION
      uint16_t sz = 8;
      std::memcpy(b + 2, &sz, 2);
    }
  }
  return s_acl;
}

void* alloc_local_for_guest(size_t bytes) {
  if (Runtime::instance().is_32bit_process()) return low32_calloc(1, bytes);
  using AllocFn = void* (URN_MS_ABI *)(DWORD, SIZE_T);
  auto fn = reinterpret_cast<AllocFn>(Runtime::instance().get_host_proc_address("kernel32.dll", "LocalAlloc"));
  return fn ? fn(0x0040u /*LPTR*/, bytes) : std::calloc(1, bytes);
}

// ---------------------------------------------------------------------------
// 1. Security Descriptors, ACLs & SIDs
// ---------------------------------------------------------------------------
URN_MS_ABI BOOL adv_GetKernelObjectSecurity(HANDLE /*hObj*/, DWORD /*sec_info*/,
                                            void* sd, DWORD len, DWORD* needed) {
  if (needed) *needed = kMinSdBytes;
  if (!sd || len < kMinSdBytes) {
    cpu::set_last_error(122 /*ERROR_INSUFFICIENT_BUFFER*/);
    return 0;
  }
  write_default_sd(sd);
  return 1;
}

URN_MS_ABI DWORD adv_GetSecurityInfo(HANDLE /*h*/, DWORD /*obj_type*/, DWORD /*sec_info*/,
                                     void** pp_owner, void** pp_group, void** pp_dacl,
                                     void** pp_sacl, void** pp_sd) {
  void* buf = alloc_local_for_guest(kMinSdBytes);
  if (buf) write_default_sd(buf);
  void* acl_ptr = buf ? (static_cast<uint8_t*>(buf) + 20) : default_empty_acl();
  if (pp_owner) *pp_owner = nullptr;
  if (pp_group) *pp_group = nullptr;
  if (pp_dacl)  *pp_dacl  = acl_ptr;
  if (pp_sacl)  *pp_sacl  = acl_ptr;
  if (pp_sd)    *pp_sd    = buf;
  return 0; // ERROR_SUCCESS
}

URN_MS_ABI DWORD adv_GetNamedSecurityInfoW(LPCWSTR /*name*/, DWORD obj_type, DWORD sec_info,
                                           void** pp_owner, void** pp_group, void** pp_dacl,
                                           void** pp_sacl, void** pp_sd) {
  return adv_GetSecurityInfo(nullptr, obj_type, sec_info, pp_owner, pp_group, pp_dacl, pp_sacl, pp_sd);
}

URN_MS_ABI DWORD adv_SetSecurityInfo(HANDLE, DWORD, DWORD, void*, void*, void*, void*) { return 0; }

URN_MS_ABI BOOL adv_AccessCheck(void* /*sd*/, HANDLE /*tok*/, DWORD desired, const void* /*map*/,
                                void* /*priv*/, DWORD* priv_len, DWORD* granted, BOOL* status) {
  if (priv_len) *priv_len = 0;
  if (granted) *granted = desired;
  if (status) *status = 1;
  return 1;
}

URN_MS_ABI BOOL adv_GetAce(void* /*acl*/, DWORD /*idx*/, void** out_ace) {
  if (out_ace) *out_ace = nullptr;
  cpu::set_last_error(87 /*ERROR_INVALID_PARAMETER*/);
  return 0;
}

URN_MS_ABI BOOL adv_GetSecurityDescriptorSacl(void* sd, BOOL* present, void** pp_sacl, BOOL* defaulted) {
  uint16_t ctrl = 0;
  if (sd) std::memcpy(&ctrl, static_cast<const uint8_t*>(sd) + 2, 2);
  void* acl = default_empty_acl();
  if (sd && (ctrl & 0x8000u /*SE_SELF_RELATIVE*/)) {
    uint32_t off = 0;
    std::memcpy(&off, static_cast<const uint8_t*>(sd) + 12, 4);
    if (off >= 20 && off < 4096) acl = static_cast<uint8_t*>(sd) + off;
  }
  if (present) *present = 1;
  if (pp_sacl) *pp_sacl = acl;
  if (defaulted) *defaulted = 0;
  return 1;
}

URN_MS_ABI BOOL adv_GetSecurityDescriptorDacl(void* sd, BOOL* present, void** pp_dacl, BOOL* defaulted) {
  uint16_t ctrl = 0;
  if (sd) std::memcpy(&ctrl, static_cast<const uint8_t*>(sd) + 2, 2);
  void* acl = default_empty_acl();
  if (sd && (ctrl & 0x8000u /*SE_SELF_RELATIVE*/)) {
    uint32_t off = 0;
    std::memcpy(&off, static_cast<const uint8_t*>(sd) + 16, 4);
    if (off >= 20 && off < 4096) acl = static_cast<uint8_t*>(sd) + off;
  }
  if (present) *present = 1;
  if (pp_dacl) *pp_dacl = acl;
  if (defaulted) *defaulted = 0;
  return 1;
}

URN_MS_ABI DWORD adv_SetEntriesInAclW(DWORD /*cnt*/, void* /*entries*/, void* /*old_acl*/, void** new_acl) {
  if (new_acl) {
    void* buf = alloc_local_for_guest(8);
    if (buf) {
      auto* b = static_cast<uint8_t*>(buf);
      b[0] = 2; // ACL_REVISION
      uint16_t sz = 8;
      std::memcpy(b + 2, &sz, 2);
    }
    *new_acl = buf;
  }
  return 0;
}

URN_MS_ABI BOOL adv_ConvertStringSecurityDescriptorToSecurityDescriptorW(
    LPCWSTR /*sddl*/, DWORD /*rev*/, void** out_sd, DWORD* out_sz) {
  void* buf = alloc_local_for_guest(kMinSdBytes);
  if (!buf) return 0;
  write_default_sd(buf);
  if (out_sd) *out_sd = buf;
  if (out_sz) *out_sz = kMinSdBytes;
  return 1;
}

// Win32 SID binary format: [0]=Revision(1), [1]=SubAuthorityCount, [2..7]=IdentifierAuthority(6B), [8..]=DWORD SubAuth[N]
URN_MS_ABI DWORD adv_GetLengthSid(const void* sid) {
  if (!sid) return 0;
  uint8_t cnt = static_cast<const uint8_t*>(sid)[1];
  return 8u + static_cast<DWORD>(cnt) * 4u;
}

URN_MS_ABI BOOL adv_IsValidSid(const void* sid) {
  if (!sid) return 0;
  const auto* b = static_cast<const uint8_t*>(sid);
  return (b[0] == 1 && b[1] <= 15) ? 1 : 0;
}

URN_MS_ABI BOOL adv_InitializeSid(void* sid, const void* auth, DWORD sub_count) {
  if (!sid || !auth || sub_count > 15) return 0;
  auto* b = static_cast<uint8_t*>(sid);
  b[0] = 1;
  b[1] = static_cast<uint8_t>(sub_count);
  std::memcpy(b + 2, auth, 6);
  if (sub_count > 0) std::memset(b + 8, 0, sub_count * 4);
  return 1;
}

URN_MS_ABI DWORD* adv_GetSidSubAuthority(void* sid, DWORD idx) {
  if (!sid) return nullptr;
  return reinterpret_cast<DWORD*>(static_cast<uint8_t*>(sid) + 8 + idx * 4);
}

URN_MS_ABI BOOL adv_CopySid(DWORD dst_len, void* dst, const void* src) {
  if (!dst || !src) return 0;
  DWORD need = adv_GetLengthSid(src);
  if (dst_len < need) { cpu::set_last_error(122); return 0; }
  std::memcpy(dst, src, need);
  return 1;
}

URN_MS_ABI BOOL adv_EqualSid(const void* s1, const void* s2) {
  if (!s1 || !s2) return 0;
  DWORD l1 = adv_GetLengthSid(s1), l2 = adv_GetLengthSid(s2);
  return (l1 == l2 && std::memcmp(s1, s2, l1) == 0) ? 1 : 0;
}

URN_MS_ABI void* adv_FreeSid(void* /*sid*/) { return nullptr; }

URN_MS_ABI BOOL adv_CreateWellKnownSid(DWORD well_known_type, void* /*domain*/, void* out_sid, DWORD* cb_sid) {
  if (!cb_sid) return 0;
  constexpr DWORD kLen = 12; // 1 subauthority
  if (!out_sid || *cb_sid < kLen) {
    *cb_sid = kLen;
    cpu::set_last_error(122);
    return 0;
  }
  auto* b = static_cast<uint8_t*>(out_sid);
  std::memset(b, 0, kLen);
  b[0] = 1; // Revision
  b[1] = 1; // 1 subauthority
  b[7] = 5; // SECURITY_NT_AUTHORITY
  std::memcpy(b + 8, &well_known_type, 4);
  *cb_sid = kLen;
  return 1;
}

URN_MS_ABI BOOL adv_ConvertStringSidToSidW(LPCWSTR /*str*/, void** out_sid) {
  if (!out_sid) return 0;
  void* buf = alloc_local_for_guest(12);
  if (!buf) return 0;
  DWORD sz = 12;
  adv_CreateWellKnownSid(1, nullptr, buf, &sz);
  *out_sid = buf;
  return 1;
}

// ---------------------------------------------------------------------------
// 2. Tokens, Privileges, Impersonation & ProcessAsUser
// ---------------------------------------------------------------------------
std::atomic<uintptr_t> g_next_tok{0x0000A100u};

URN_MS_ABI BOOL adv_SetTokenInformation(HANDLE, DWORD, void*, DWORD) { return 1; }

URN_MS_ABI BOOL adv_DuplicateToken(HANDLE /*existing*/, DWORD /*lvl*/, HANDLE* out_tok) {
  if (!out_tok) return 0;
  *out_tok = reinterpret_cast<HANDLE>(g_next_tok.fetch_add(4));
  return 1;
}

URN_MS_ABI BOOL adv_DuplicateTokenEx(HANDLE /*existing*/, DWORD /*access*/, void* /*sa*/,
                                     DWORD /*imp_lvl*/, DWORD /*tok_type*/, HANDLE* out_tok) {
  if (!out_tok) return 0;
  *out_tok = reinterpret_cast<HANDLE>(g_next_tok.fetch_add(4));
  return 1;
}

URN_MS_ABI BOOL adv_CreateRestrictedToken(HANDLE /*existing*/, DWORD /*flags*/, DWORD /*dis_cnt*/, void* /*dis_sids*/,
                                          DWORD /*del_cnt*/, void* /*del_privs*/, DWORD /*res_cnt*/, void* /*res_sids*/,
                                          HANDLE* out_tok) {
  if (!out_tok) return 0;
  *out_tok = reinterpret_cast<HANDLE>(g_next_tok.fetch_add(4));
  return 1;
}

URN_MS_ABI BOOL adv_LookupPrivilegeValueW(LPCWSTR /*sys*/, LPCWSTR /*name*/, uint64_t* luid) {
  if (luid) *luid = 1;
  return 1;
}

URN_MS_ABI void adv_MapGenericMask(DWORD* /*mask*/, const void* /*mapping*/) {}
URN_MS_ABI BOOL adv_ImpersonateLoggedOnUser(HANDLE) { return 1; }
URN_MS_ABI BOOL adv_ImpersonateNamedPipeClient(HANDLE) { return 1; }
URN_MS_ABI BOOL adv_RevertToSelf() { return 1; }
URN_MS_ABI BOOL adv_SetThreadToken(void*, HANDLE) { return 1; }

URN_MS_ABI BOOL adv_CreateProcessAsUserW(HANDLE /*tok*/, LPCWSTR, LPWSTR, void*, void*, BOOL,
                                         DWORD, void*, LPCWSTR, void*, void* pi) {
  if (pi) std::memset(pi, 0, 16);
  cpu::set_last_error(5 /*ERROR_ACCESS_DENIED*/);
  return 0;
}

// ---------------------------------------------------------------------------
// 3. EventLog, ETW & Legacy CryptoAPI helpers
// ---------------------------------------------------------------------------
URN_MS_ABI HANDLE adv_RegisterEventSourceW(LPCWSTR, LPCWSTR) { return reinterpret_cast<HANDLE>(0x0000E701u); }
URN_MS_ABI BOOL   adv_DeregisterEventSource(HANDLE) { return 1; }
URN_MS_ABI BOOL   adv_ReportEventW(HANDLE, DWORD, DWORD, DWORD, void*, DWORD, DWORD, void*, void*) { return 1; }
URN_MS_ABI DWORD  adv_EventRegister(const void*, void*, void*, uint64_t* reg_h) {
  if (reg_h) *reg_h = 0xE7E00001ULL;
  return 0;
}
URN_MS_ABI DWORD  adv_EventUnregister(uint64_t) { return 0; }
URN_MS_ABI DWORD  adv_EventWrite(uint64_t, const void*, DWORD, const void*) { return 0; }
URN_MS_ABI LONG   adv_RegDisablePredefinedCache() { return 0; }

URN_MS_ABI BOOL adv_CryptEnumProvidersW(DWORD idx, DWORD*, DWORD, DWORD* prov_type, LPWSTR name, DWORD* cb_name) {
  if (idx > 0) { cpu::set_last_error(259 /*ERROR_NO_MORE_ITEMS*/); return 0; }
  const char16_t kProv[] = u"Microsoft Enhanced RSA and AES Cryptographic Provider";
  constexpr DWORD kBytes = static_cast<DWORD>(sizeof(kProv));
  if (prov_type) *prov_type = 24; // PROV_RSA_AES
  if (!cb_name) return 0;
  if (!name || *cb_name < kBytes) { *cb_name = kBytes; return name ? 0 : 1; }
  std::memcpy(name, kProv, kBytes);
  *cb_name = kBytes;
  return 1;
}
URN_MS_ABI BOOL adv_CryptGetProvParam(HANDLE, DWORD, void*, DWORD* cb, DWORD) { if (cb) *cb = 0; return 0; }
URN_MS_ABI BOOL adv_CryptGetUserKey(HANDLE, DWORD, HANDLE* out) { if (out) *out = nullptr; cpu::set_last_error(0x8009000Du); return 0; }
URN_MS_ABI BOOL adv_CryptExportKey(HANDLE, HANDLE, DWORD, DWORD, void*, DWORD* cb) { if (cb) *cb = 0; return 0; }
URN_MS_ABI BOOL adv_CryptSetHashParam(HANDLE, DWORD, const void*, DWORD) { return 1; }
URN_MS_ABI BOOL adv_CryptSignHashW(HANDLE, DWORD, LPCWSTR, DWORD, void*, DWORD* cb) { if (cb) *cb = 0; return 0; }

// powrprof.dll
URN_MS_ABI LONG powr_CallNtPowerInformation(DWORD /*level*/, void* /*in*/, DWORD /*in_len*/, void* out, DWORD out_len) {
  if (out && out_len > 0) std::memset(out, 0, out_len);
  return 0; // STATUS_SUCCESS
}

// Thin 32-bit wrappers for T** out-params & 64-bit REGHANDLE params
uint32_t w32_adv_EventUnregister(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t w32_adv_EventWrite(const uint32_t*, cpu::Guest32Regs*)      { return 0; }

// Promoted dual-ABI advapi32 Security / Account / SCM APIs
URN_MS_ABI BOOL adv_ConvertSidToStringSidA(void*, LPSTR* out_str) {
  if (!out_str) return 0;
  static constexpr char kSid[] = "S-1-5-21-1000-1000-1000-1000";
  auto* mem = static_cast<char*>(low32_calloc(1, sizeof(kSid)));
  if (mem) std::memcpy(mem, kSid, sizeof(kSid));
  *out_str = mem;
  return mem ? 1 : 0;
}
URN_MS_ABI BOOL adv_ConvertSidToStringSidW(void*, LPWSTR* out_str) {
  if (!out_str) return 0;
  static constexpr char16_t kSid[] = u"S-1-5-21-1000-1000-1000-1000";
  auto* mem = static_cast<char16_t*>(low32_calloc(1, sizeof(kSid)));
  if (mem) std::memcpy(mem, kSid, sizeof(kSid));
  *out_str = mem;
  return mem ? 1 : 0;
}
URN_MS_ABI BOOL adv_GetSecurityDescriptorOwner(void*, void** pOwner, BOOL* defaulted) {
  if (pOwner) *pOwner = nullptr;
  if (defaulted) *defaulted = 0;
  return 1;
}
URN_MS_ABI BOOL adv_LookupAccountNameA(LPCSTR, LPCSTR, void* sid, DWORD* cbSid,
                                       LPSTR dom, DWORD* cchDom, DWORD* use) {
  if (cbSid && *cbSid < 12) { *cbSid = 12; if (cchDom) *cchDom = 8; cpu::set_last_error(122); return 0; }
  if (sid && cbSid && *cbSid >= 12) {
    auto* b = static_cast<uint8_t*>(sid);
    std::memset(b, 0, 12);
    b[0] = 1; b[1] = 1; b[7] = 5; b[8] = 32;
    *cbSid = 12;
  }
  if (dom && cchDom && *cchDom >= 4) { std::memcpy(dom, "URN", 4); *cchDom = 3; }
  if (use) *use = 1;
  return 1;
}
URN_MS_ABI BOOL adv_LookupAccountNameW(LPCWSTR, LPCWSTR, void* sid, DWORD* cbSid,
                                       LPWSTR dom, DWORD* cchDom, DWORD* use) {
  if (cbSid && *cbSid < 12) { *cbSid = 12; if (cchDom) *cchDom = 8; cpu::set_last_error(122); return 0; }
  if (sid && cbSid && *cbSid >= 12) {
    auto* b = static_cast<uint8_t*>(sid);
    std::memset(b, 0, 12);
    b[0] = 1; b[1] = 1; b[7] = 5; b[8] = 32;
    *cbSid = 12;
  }
  if (dom && cchDom && *cchDom >= 4) { std::memcpy(dom, u"URN", 8); *cchDom = 3; }
  if (use) *use = 1;
  return 1;
}
URN_MS_ABI BOOL adv_LookupAccountSidA(LPCSTR, void*, LPSTR name, DWORD* cchName,
                                      LPSTR dom, DWORD* cchDom, DWORD* use) {
  if (name && cchName && *cchName >= 5) { std::memcpy(name, "user", 5); *cchName = 4; }
  if (dom && cchDom && *cchDom >= 4) { std::memcpy(dom, "URN", 4); *cchDom = 3; }
  if (use) *use = 1;
  return 1;
}
URN_MS_ABI BOOL adv_LookupAccountSidW(LPCWSTR, void*, LPWSTR name, DWORD* cchName,
                                      LPWSTR dom, DWORD* cchDom, DWORD* use) {
  if (name && cchName && *cchName >= 5) { std::memcpy(name, u"user", 10); *cchName = 4; }
  if (dom && cchDom && *cchDom >= 4) { std::memcpy(dom, u"URN", 8); *cchDom = 3; }
  if (use) *use = 1;
  return 1;
}
URN_MS_ABI BOOL adv_GetFileSecurityA(LPCSTR, DWORD, void*, DWORD, DWORD* needed) {
  if (needed) *needed = 0;
  return 0;
}
URN_MS_ABI BOOL adv_GetFileSecurityW(LPCWSTR, DWORD, void*, DWORD, DWORD* needed) {
  if (needed) *needed = 0;
  return 0;
}
URN_MS_ABI BOOL adv_SetFileSecurityA(LPCSTR, DWORD, void*) { return 1; }
URN_MS_ABI BOOL adv_SetFileSecurityW(LPCWSTR, DWORD, void*) { return 1; }
URN_MS_ABI DWORD adv_SetEntriesInAclA(ULONG n, void* ea, void* old_acl, void** new_acl) {
  return adv_SetEntriesInAclW(n, ea, old_acl, new_acl);
}
URN_MS_ABI HANDLE adv_OpenSCManagerA(LPCSTR, LPCSTR, DWORD) { return nullptr; }
URN_MS_ABI BOOL adv_EnumServicesStatusW(HANDLE, DWORD, DWORD, void*, DWORD, DWORD* needed, DWORD* ret, DWORD*) {
  if (needed) *needed = 0;
  if (ret) *ret = 0;
  return 0;
}
URN_MS_ABI BOOL adv_CloseServiceHandle(HANDLE) { return 1; }

// ETW Trace GUIDs (real provider registration state; no active ETW consumer attached)
struct TraceRegEntry {
  void* control_cb = nullptr;
  void* req_ctx = nullptr;
  ULONG enable_flags = 0;
  uint8_t enable_level = 0;
};
std::mutex g_trace_reg_mtx;
std::unordered_map<uint64_t, TraceRegEntry> g_trace_regs;
std::atomic<uint64_t> g_next_trace_reg{0x77001000ULL};

URN_MS_ABI ULONG adv_RegisterTraceGuidsW(void* RequestAddress, void* RequestContext, const void* ControlGuid,
                                         ULONG GuidCount, void* TraceGuidReg, LPCWSTR, LPCWSTR, uint64_t* RegistrationHandle) {
  if (!RequestAddress || !ControlGuid || !RegistrationHandle) return 87u; // ERROR_INVALID_PARAMETER
  if (GuidCount > 0 && !TraceGuidReg) return 87u;
  uint64_t h = g_next_trace_reg.fetch_add(1);
  {
    std::lock_guard<std::mutex> lk(g_trace_reg_mtx);
    g_trace_regs[h] = TraceRegEntry{RequestAddress, RequestContext, 0, 0};
  }
  *RegistrationHandle = h;
  return 0u; // ERROR_SUCCESS
}
URN_MS_ABI ULONG adv_UnregisterTraceGuids(uint64_t RegistrationHandle) {
  std::lock_guard<std::mutex> lk(g_trace_reg_mtx);
  auto it = g_trace_regs.find(RegistrationHandle);
  if (it == g_trace_regs.end()) return 6u; // ERROR_INVALID_HANDLE
  g_trace_regs.erase(it);
  return 0u;
}
URN_MS_ABI ULONG adv_TraceEvent(uint64_t TraceHandle, const void* EventTrace) {
  if (!EventTrace) return 87u;
  if (TraceHandle == 0 || TraceHandle == ~0ULL) return 6u;
  return 0u;
}
URN_MS_ABI ULONG adv_GetTraceEnableFlags(uint64_t TraceHandle) {
  std::lock_guard<std::mutex> lk(g_trace_reg_mtx);
  auto it = g_trace_regs.find(TraceHandle);
  return (it != g_trace_regs.end()) ? it->second.enable_flags : 0u;
}
URN_MS_ABI uint8_t adv_GetTraceEnableLevel(uint64_t TraceHandle) {
  std::lock_guard<std::mutex> lk(g_trace_reg_mtx);
  auto it = g_trace_regs.find(TraceHandle);
  return (it != g_trace_regs.end()) ? it->second.enable_level : 0u;
}
URN_MS_ABI uint64_t adv_GetTraceLoggerHandle(void* Buffer) {
  if (!Buffer) return ~0ULL; // INVALID_PROCESSTRACE_HANDLE
  uint64_t h = 0;
  std::memcpy(&h, static_cast<const uint8_t*>(Buffer) + 8, sizeof(h)); // WNODE_HEADER::HistoricalContext
  return h;
}
URN_MS_ABI BOOL adv_AllocateLocallyUniqueId(uint64_t* luid) {
  static std::atomic<uint64_t> s_luid{0x1000ULL};
  if (!luid) { cpu::set_last_error(87u); return 0; }
  *luid = s_luid.fetch_add(1);
  return 1;
}
URN_MS_ABI BOOL adv_InitializeAcl(void* acl, DWORD len, DWORD rev) {
  if (!acl || (rev != 2u /*ACL_REVISION*/ && rev != 4u /*ACL_REVISION_DS*/)) {
    cpu::set_last_error(87u);
    return 0;
  }
  if (len < 8u) { cpu::set_last_error(122u /*ERROR_INSUFFICIENT_BUFFER*/); return 0; }
  if (len > 0xFFFFu) { cpu::set_last_error(87u); return 0; }
  uint16_t aligned = static_cast<uint16_t>(len & ~3u);
  std::memset(acl, 0, aligned);
  auto* p = static_cast<uint8_t*>(acl);
  p[0] = static_cast<uint8_t>(rev);
  std::memcpy(p + 2, &aligned, 2);
  return 1;
}
URN_MS_ABI ULONG adv_LsaNtStatusToWinError(LONG status) {
  switch (static_cast<uint32_t>(status)) {
    case 0x00000000u: return 0u;    // STATUS_SUCCESS
    case 0xC0000002u: return 120u;  // STATUS_NOT_IMPLEMENTED -> ERROR_CALL_NOT_IMPLEMENTED
    case 0xC0000005u: return 998u;  // STATUS_ACCESS_VIOLATION -> ERROR_NOACCESS
    case 0xC0000008u: return 6u;    // STATUS_INVALID_HANDLE
    case 0xC000000Du: return 87u;   // STATUS_INVALID_PARAMETER
    case 0xC000000Fu: return 2u;    // STATUS_NO_SUCH_FILE
    case 0xC0000017u: return 8u;    // STATUS_NO_MEMORY -> ERROR_NOT_ENOUGH_MEMORY
    case 0xC0000022u: return 5u;    // STATUS_ACCESS_DENIED
    case 0xC0000023u: return 122u;  // STATUS_BUFFER_TOO_SMALL
    case 0x80000005u: return 234u;  // STATUS_BUFFER_OVERFLOW -> ERROR_MORE_DATA
    case 0xC0000034u: return 2u;    // STATUS_OBJECT_NAME_NOT_FOUND
    case 0xC000003Au: return 3u;    // STATUS_OBJECT_PATH_NOT_FOUND
    case 0xC0000061u: return 1314u; // STATUS_PRIVILEGE_NOT_HELD
    case 0xC0000064u: return 1317u; // STATUS_NO_SUCH_USER
    case 0xC000006Au: return 86u;   // STATUS_WRONG_PASSWORD
    case 0xC000006Du: return 1326u; // STATUS_LOGON_FAILURE
    case 0xC0000072u: return 1331u; // STATUS_ACCOUNT_DISABLED
    case 0xC0000073u: return 1332u; // STATUS_NONE_MAPPED
    case 0x00000107u: return 1301u; // STATUS_SOME_NOT_MAPPED
    default:          return 317u;  // ERROR_MR_MID_NOT_FOUND
  }
}

} // namespace

void register_advapi_security_apis(Runtime& rt) {
  // Dual-ABI direct exports
  rt.register_api_both("advapi32.dll", "GetKernelObjectSecurity",   &adv_GetKernelObjectSecurity);
  reg32_fwd("advapi32.dll",            "SetKernelObjectSecurity",   3);
  reg32_fwd("advapi32.dll",            "RegGetValueW",              7);
  rt.register_api_both("advapi32.dll", "RegDisablePredefinedCache", &adv_RegDisablePredefinedCache);
  rt.register_api_both("advapi32.dll", "SetSecurityInfo",           &adv_SetSecurityInfo);
  rt.register_api_both("advapi32.dll", "AccessCheck",               &adv_AccessCheck);
  rt.register_api_both("advapi32.dll", "GetLengthSid",              &adv_GetLengthSid);
  rt.register_api_both("advapi32.dll", "IsValidSid",                &adv_IsValidSid);
  rt.register_api_both("advapi32.dll", "InitializeSid",             &adv_InitializeSid);
  rt.register_api_both("advapi32.dll", "GetSidSubAuthority",        &adv_GetSidSubAuthority);
  rt.register_api_both("advapi32.dll", "CopySid",                   &adv_CopySid);
  rt.register_api_both("advapi32.dll", "EqualSid",                  &adv_EqualSid);
  rt.register_api_both("advapi32.dll", "FreeSid",                   &adv_FreeSid);
  rt.register_api_both("advapi32.dll", "CreateWellKnownSid",        &adv_CreateWellKnownSid);
  rt.register_api_both("advapi32.dll", "SetTokenInformation",       &adv_SetTokenInformation);
  rt.register_api_both("advapi32.dll", "LookupPrivilegeValueW",     &adv_LookupPrivilegeValueW);
  rt.register_api_both("advapi32.dll", "MapGenericMask",            &adv_MapGenericMask);
  rt.register_api_both("advapi32.dll", "ImpersonateLoggedOnUser",   &adv_ImpersonateLoggedOnUser);
  rt.register_api_both("advapi32.dll", "ImpersonateNamedPipeClient",&adv_ImpersonateNamedPipeClient);
  rt.register_api_both("advapi32.dll", "RevertToSelf",              &adv_RevertToSelf);
  rt.register_api_both("advapi32.dll", "SetThreadToken",            &adv_SetThreadToken);
  rt.register_api_both("advapi32.dll", "CreateProcessAsUserW",      &adv_CreateProcessAsUserW);
  rt.register_api_both("advapi32.dll", "RegisterEventSourceW",      &adv_RegisterEventSourceW);
  rt.register_api_both("advapi32.dll", "DeregisterEventSource",     &adv_DeregisterEventSource);
  rt.register_api_both("advapi32.dll", "ReportEventW",              &adv_ReportEventW);
  rt.register_api_both("advapi32.dll", "CryptEnumProvidersW",       &adv_CryptEnumProvidersW);
  rt.register_api_both("advapi32.dll", "CryptGetProvParam",         &adv_CryptGetProvParam);
  rt.register_api_both("advapi32.dll", "CryptExportKey",            &adv_CryptExportKey);
  rt.register_api_both("advapi32.dll", "CryptSetHashParam",         &adv_CryptSetHashParam);
  rt.register_api_both("advapi32.dll", "CryptSignHashW",            &adv_CryptSignHashW);
  rt.register_api_both("powrprof.dll", "CallNtPowerInformation",    &powr_CallNtPowerInformation);

  // Auto-marshaled T** out-param APIs (zero manual 32-bit adapters!)
  rt.register_api_both<&adv_GetSecurityInfo>("advapi32.dll",           "GetSecurityInfo");
  rt.register_api_both<&adv_GetNamedSecurityInfoW>("advapi32.dll",     "GetNamedSecurityInfoW");
  rt.register_api_both<&adv_GetAce>("advapi32.dll",                    "GetAce");
  rt.register_api_both<&adv_GetSecurityDescriptorSacl>("advapi32.dll", "GetSecurityDescriptorSacl");
  rt.register_api_both<&adv_GetSecurityDescriptorDacl>("advapi32.dll", "GetSecurityDescriptorDacl");
  rt.register_api_both<&adv_SetEntriesInAclW>("advapi32.dll",          "SetEntriesInAclW");
  rt.register_api_both<&adv_SetEntriesInAclA>("advapi32.dll",          "SetEntriesInAclA");
  rt.register_api_both<&adv_ConvertStringSecurityDescriptorToSecurityDescriptorW>(
      "advapi32.dll", "ConvertStringSecurityDescriptorToSecurityDescriptorW");
  rt.register_api_both<&adv_ConvertStringSidToSidW>("advapi32.dll",    "ConvertStringSidToSidW");
  rt.register_api_both<&adv_ConvertSidToStringSidA>("advapi32.dll",    "ConvertSidToStringSidA");
  rt.register_api_both<&adv_ConvertSidToStringSidW>("advapi32.dll",    "ConvertSidToStringSidW");
  rt.register_api_both<&adv_GetSecurityDescriptorOwner>("advapi32.dll","GetSecurityDescriptorOwner");
  rt.register_api_both<&adv_DuplicateToken>("advapi32.dll",            "DuplicateToken");
  rt.register_api_both<&adv_DuplicateTokenEx>("advapi32.dll",          "DuplicateTokenEx");
  rt.register_api_both<&adv_CreateRestrictedToken>("advapi32.dll",     "CreateRestrictedToken");
  rt.register_api_both<&adv_CryptGetUserKey>("advapi32.dll",           "CryptGetUserKey");
  rt.register_api_both<&adv_EventRegister>("advapi32.dll",             "EventRegister");
  rt.register_api_with_32("advapi32.dll", "EventUnregister",           &adv_EventUnregister, 2, w32_adv_EventUnregister);
  rt.register_api_with_32("advapi32.dll", "EventWrite",                &adv_EventWrite,      5, w32_adv_EventWrite);
  rt.register_api_both("advapi32.dll",    "LookupAccountNameA",        &adv_LookupAccountNameA);
  rt.register_api_both("advapi32.dll",    "LookupAccountNameW",        &adv_LookupAccountNameW);
  rt.register_api_both("advapi32.dll",    "LookupAccountSidA",         &adv_LookupAccountSidA);
  rt.register_api_both("advapi32.dll",    "LookupAccountSidW",         &adv_LookupAccountSidW);
  rt.register_api_both("advapi32.dll",    "GetFileSecurityA",          &adv_GetFileSecurityA);
  rt.register_api_both("advapi32.dll",    "GetFileSecurityW",          &adv_GetFileSecurityW);
  rt.register_api_both("advapi32.dll",    "SetFileSecurityA",          &adv_SetFileSecurityA);
  rt.register_api_both("advapi32.dll",    "SetFileSecurityW",          &adv_SetFileSecurityW);
  rt.register_api_both("advapi32.dll",    "OpenSCManagerA",            &adv_OpenSCManagerA);
  rt.register_api_both("advapi32.dll",    "EnumServicesStatusW",       &adv_EnumServicesStatusW);
  rt.register_api_both("advapi32.dll",    "CloseServiceHandle",        &adv_CloseServiceHandle);
  rt.register_api_both<&adv_RegisterTraceGuidsW>("advapi32.dll",       "RegisterTraceGuidsW");
  rt.register_api_with_32("advapi32.dll", "UnregisterTraceGuids",      &adv_UnregisterTraceGuids, 2,
      [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
        uint64_t h = static_cast<uint64_t>(a[0]) | (static_cast<uint64_t>(a[1]) << 32);
        return adv_UnregisterTraceGuids(h);
      });
  rt.register_api_with_32("advapi32.dll", "TraceEvent",                &adv_TraceEvent, 3,
      [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
        uint64_t h = static_cast<uint64_t>(a[0]) | (static_cast<uint64_t>(a[1]) << 32);
        return adv_TraceEvent(h, p32(a[2]));
      });
  rt.register_api_with_32("advapi32.dll", "GetTraceEnableFlags",       &adv_GetTraceEnableFlags, 2,
      [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
        uint64_t h = static_cast<uint64_t>(a[0]) | (static_cast<uint64_t>(a[1]) << 32);
        return adv_GetTraceEnableFlags(h);
      });
  rt.register_api_with_32("advapi32.dll", "GetTraceEnableLevel",       &adv_GetTraceEnableLevel, 2,
      [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
        uint64_t h = static_cast<uint64_t>(a[0]) | (static_cast<uint64_t>(a[1]) << 32);
        return adv_GetTraceEnableLevel(h);
      });
  rt.register_api_both<&adv_GetTraceLoggerHandle>("advapi32.dll",      "GetTraceLoggerHandle");
  rt.register_api_both<&adv_AllocateLocallyUniqueId>("advapi32.dll",   "AllocateLocallyUniqueId");
  rt.register_api_both<&adv_InitializeAcl>("advapi32.dll",             "InitializeAcl");
  rt.register_api_both<&adv_LsaNtStatusToWinError>("advapi32.dll",     "LsaNtStatusToWinError");
}

} // namespace urn::win32
