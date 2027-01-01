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
uint32_t w32_adv_GetSecurityInfo(const uint32_t* a, cpu::Guest32Regs*) {
  void* dacl = nullptr;
  void* sacl = nullptr;
  void* sd = nullptr;
  adv_GetSecurityInfo(p32(a[0]), a[1], a[2], nullptr, nullptr, &dacl, &sacl, &sd);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0;
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = 0;
  if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = to32(dacl);
  if (a[6]) *static_cast<uint32_t*>(p32(a[6])) = to32(sacl);
  if (a[7]) *static_cast<uint32_t*>(p32(a[7])) = to32(sd);
  return 0;
}
uint32_t w32_adv_GetAce(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0;
  cpu::set_last_error(87);
  return 0;
}
uint32_t w32_adv_GetSecurityDescriptorSacl(const uint32_t* a, cpu::Guest32Regs*) {
  BOOL pres = 1, def = 0;
  void* acl = nullptr;
  adv_GetSecurityDescriptorSacl(p32(a[0]), &pres, &acl, &def);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = static_cast<uint32_t>(pres);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = to32(acl);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = static_cast<uint32_t>(def);
  return 1;
}
uint32_t w32_adv_GetSecurityDescriptorDacl(const uint32_t* a, cpu::Guest32Regs*) {
  BOOL pres = 1, def = 0;
  void* acl = nullptr;
  adv_GetSecurityDescriptorDacl(p32(a[0]), &pres, &acl, &def);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = static_cast<uint32_t>(pres);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = to32(acl);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = static_cast<uint32_t>(def);
  return 1;
}
uint32_t w32_adv_SetEntriesInAclW(const uint32_t* a, cpu::Guest32Regs*) {
  void* acl = nullptr;
  adv_SetEntriesInAclW(a[0], p32(a[1]), p32(a[2]), &acl);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = to32(acl);
  return 0;
}
uint32_t w32_adv_ConvertSddlW(const uint32_t* a, cpu::Guest32Regs*) {
  void* sd = nullptr;
  DWORD sz = 0;
  BOOL ok = adv_ConvertStringSecurityDescriptorToSecurityDescriptorW(
      static_cast<LPCWSTR>(p32(a[0])), a[1], &sd, &sz);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = to32(sd);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = sz;
  return static_cast<uint32_t>(ok);
}
uint32_t w32_adv_ConvertStringSidW(const uint32_t* a, cpu::Guest32Regs*) {
  void* sid = nullptr;
  BOOL ok = adv_ConvertStringSidToSidW(static_cast<LPCWSTR>(p32(a[0])), &sid);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = to32(sid);
  return static_cast<uint32_t>(ok);
}
uint32_t w32_adv_OutToken(const uint32_t* a, uint32_t out_idx) {
  if (!a[out_idx]) return 0;
  *static_cast<uint32_t*>(p32(a[out_idx])) = static_cast<uint32_t>(g_next_tok.fetch_add(4));
  return 1;
}
uint32_t w32_adv_DuplicateToken(const uint32_t* a, cpu::Guest32Regs*)       { return w32_adv_OutToken(a, 2); }
uint32_t w32_adv_DuplicateTokenEx(const uint32_t* a, cpu::Guest32Regs*)     { return w32_adv_OutToken(a, 5); }
uint32_t w32_adv_CreateRestrictedToken(const uint32_t* a, cpu::Guest32Regs*){ return w32_adv_OutToken(a, 8); }
uint32_t w32_adv_CryptGetUserKey(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0;
  cpu::set_last_error(0x8009000Du);
  return 0;
}
uint32_t w32_adv_EventRegister(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[3]) { uint64_t h = 0xE7E00001ULL; std::memcpy(p32(a[3]), &h, 8); }
  return 0;
}
uint32_t w32_adv_EventUnregister(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t w32_adv_EventWrite(const uint32_t*, cpu::Guest32Regs*)      { return 0; }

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

  // 64-bit native + thin 32-bit wrappers (T** out-params / 64-bit REGHANDLE)
  rt.register_api("advapi32.dll", "GetSecurityInfo",                &adv_GetSecurityInfo);
  rt.register_api("advapi32.dll", "GetNamedSecurityInfoW",          &adv_GetNamedSecurityInfoW);
  rt.register_api("advapi32.dll", "GetAce",                         &adv_GetAce);
  rt.register_api("advapi32.dll", "GetSecurityDescriptorSacl",      &adv_GetSecurityDescriptorSacl);
  rt.register_api("advapi32.dll", "GetSecurityDescriptorDacl",      &adv_GetSecurityDescriptorDacl);
  rt.register_api("advapi32.dll", "SetEntriesInAclW",               &adv_SetEntriesInAclW);
  rt.register_api("advapi32.dll", "ConvertStringSecurityDescriptorToSecurityDescriptorW", &adv_ConvertStringSecurityDescriptorToSecurityDescriptorW);
  rt.register_api("advapi32.dll", "ConvertStringSidToSidW",         &adv_ConvertStringSidToSidW);
  rt.register_api("advapi32.dll", "DuplicateToken",                 &adv_DuplicateToken);
  rt.register_api("advapi32.dll", "DuplicateTokenEx",               &adv_DuplicateTokenEx);
  rt.register_api("advapi32.dll", "CreateRestrictedToken",          &adv_CreateRestrictedToken);
  rt.register_api("advapi32.dll", "CryptGetUserKey",                &adv_CryptGetUserKey);
  rt.register_api("advapi32.dll", "EventRegister",                  &adv_EventRegister);
  rt.register_api("advapi32.dll", "EventUnregister",                &adv_EventUnregister);
  rt.register_api("advapi32.dll", "EventWrite",                     &adv_EventWrite);

  reg32_custom("advapi32.dll", "GetSecurityInfo",                   8, w32_adv_GetSecurityInfo);
  reg32_custom("advapi32.dll", "GetNamedSecurityInfoW",             8, w32_adv_GetSecurityInfo);
  reg32_custom("advapi32.dll", "GetAce",                            3, w32_adv_GetAce);
  reg32_custom("advapi32.dll", "GetSecurityDescriptorSacl",         4, w32_adv_GetSecurityDescriptorSacl);
  reg32_custom("advapi32.dll", "GetSecurityDescriptorDacl",         4, w32_adv_GetSecurityDescriptorDacl);
  reg32_custom("advapi32.dll", "SetEntriesInAclW",                  4, w32_adv_SetEntriesInAclW);
  reg32_custom("advapi32.dll", "ConvertStringSecurityDescriptorToSecurityDescriptorW", 4, w32_adv_ConvertSddlW);
  reg32_custom("advapi32.dll", "ConvertStringSidToSidW",            2, w32_adv_ConvertStringSidW);
  reg32_custom("advapi32.dll", "DuplicateToken",                    3, w32_adv_DuplicateToken);
  reg32_custom("advapi32.dll", "DuplicateTokenEx",                  6, w32_adv_DuplicateTokenEx);
  reg32_custom("advapi32.dll", "CreateRestrictedToken",             9, w32_adv_CreateRestrictedToken);
  reg32_custom("advapi32.dll", "CryptGetUserKey",                   3, w32_adv_CryptGetUserKey);
  reg32_custom("advapi32.dll", "EventRegister",                     4, w32_adv_EventRegister);
  reg32_custom("advapi32.dll", "EventUnregister",                   2, w32_adv_EventUnregister);
  reg32_custom("advapi32.dll", "EventWrite",                        5, w32_adv_EventWrite);
}

} // namespace urn::win32
