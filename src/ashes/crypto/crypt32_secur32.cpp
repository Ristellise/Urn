#include "runtime/win32_types.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "runtime/wow32_bridge.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <atomic>
#include <cstring>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <openssl/x509.h>
#include <unistd.h>
#include <vector>

namespace urn::win32 {

int get_fd_for_file_handle(HANDLE h);

namespace {

void* alloc_local_guest(size_t n) {
  if (Runtime::instance().is_32bit_process()) return low32_calloc(1, std::max<size_t>(1, n));
  using AllocFn = void* (URN_MS_ABI *)(DWORD, SIZE_T);
  auto fn = reinterpret_cast<AllocFn>(Runtime::instance().get_host_proc_address("kernel32.dll", "LocalAlloc"));
  return fn ? fn(0x0040u, std::max<size_t>(1, n)) : std::calloc(1, std::max<size_t>(1, n));
}

// ---------------------------------------------------------------------------
// 1. DPAPI: CryptProtectData & CryptUnprotectData (OpenSSL SHA-256 stream cipher)
// ---------------------------------------------------------------------------
constexpr uint32_t kDpapiMagic = 0x50415044u; // 'DPAP'

void dpapi_xor_stream(uint8_t* data, size_t len, const uint8_t* entropy, size_t ent_len) {
  uint8_t seed[32]{};
  EVP_MD_CTX* ctx = EVP_MD_CTX_new();
  EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr);
  const char kSalt[] = "Urn-DPAPI-LocalUserKey-v1";
  EVP_DigestUpdate(ctx, kSalt, sizeof(kSalt) - 1);
  if (entropy && ent_len > 0) EVP_DigestUpdate(ctx, entropy, ent_len);
  EVP_DigestFinal_ex(ctx, seed, nullptr);

  uint8_t block[32]{};
  for (size_t off = 0, ctr = 0; off < len; off += 32, ++ctr) {
    EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr);
    EVP_DigestUpdate(ctx, seed, 32);
    EVP_DigestUpdate(ctx, &ctr, sizeof(ctr));
    EVP_DigestFinal_ex(ctx, block, nullptr);
    size_t chunk = std::min<size_t>(32, len - off);
    for (size_t i = 0; i < chunk; ++i) data[off + i] ^= block[i];
  }
  EVP_MD_CTX_free(ctx);
}

struct DataBlob64 { DWORD cbData; BYTE* pbData; };
struct DataBlob32 { uint32_t cbData; uint32_t pbData; };

URN_MS_ABI BOOL crypt32_CryptProtectData(const DataBlob64* in, LPCWSTR /*descr*/,
                                         const DataBlob64* ent, void*, void*, DWORD, DataBlob64* out) {
  if (!in || !out) return 0;
  uint32_t total = 8u + in->cbData;
  auto* buf = static_cast<uint8_t*>(alloc_local_guest(total));
  if (!buf) return 0;
  uint32_t magic = kDpapiMagic, orig = in->cbData;
  std::memcpy(buf + 0, &magic, 4);
  std::memcpy(buf + 4, &orig,  4);
  if (in->pbData && in->cbData > 0) std::memcpy(buf + 8, in->pbData, in->cbData);
  dpapi_xor_stream(buf + 8, in->cbData, ent ? ent->pbData : nullptr, ent ? ent->cbData : 0);
  out->cbData = total;
  out->pbData = buf;
  return 1;
}

URN_MS_ABI BOOL crypt32_CryptUnprotectData(const DataBlob64* in, LPWSTR* descr_out,
                                           const DataBlob64* ent, void*, void*, DWORD, DataBlob64* out) {
  if (descr_out) *descr_out = nullptr;
  if (!in || !out || !in->pbData || in->cbData < 8) return 0;
  uint32_t magic = 0, orig = 0;
  std::memcpy(&magic, in->pbData + 0, 4);
  std::memcpy(&orig,  in->pbData + 4, 4);
  if (magic != kDpapiMagic || 8u + orig > in->cbData) return 0;
  auto* buf = static_cast<uint8_t*>(alloc_local_guest(std::max<uint32_t>(1, orig)));
  if (!buf) return 0;
  if (orig > 0) {
    std::memcpy(buf, in->pbData + 8, orig);
    dpapi_xor_stream(buf, orig, ent ? ent->pbData : nullptr, ent ? ent->cbData : 0);
  }
  out->cbData = orig;
  out->pbData = buf;
  return 1;
}

uint32_t w32_CryptProtectData(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[6]) return 0;
  const auto* in32  = static_cast<const DataBlob32*>(p32(a[0]));
  const auto* ent32 = a[2] ? static_cast<const DataBlob32*>(p32(a[2])) : nullptr;
  DataBlob64 in64{in32->cbData, in32->pbData ? static_cast<BYTE*>(p32(in32->pbData)) : nullptr};
  DataBlob64 ent64{ent32 ? ent32->cbData : 0, (ent32 && ent32->pbData) ? static_cast<BYTE*>(p32(ent32->pbData)) : nullptr};
  DataBlob64 out64{};
  if (!crypt32_CryptProtectData(&in64, nullptr, ent32 ? &ent64 : nullptr, nullptr, nullptr, a[5], &out64)) return 0;
  auto* out32 = static_cast<DataBlob32*>(p32(a[6]));
  out32->cbData = out64.cbData;
  out32->pbData = to32(out64.pbData);
  return 1;
}

uint32_t w32_CryptUnprotectData(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  if (!a[0] || !a[6]) return 0;
  const auto* in32  = static_cast<const DataBlob32*>(p32(a[0]));
  const auto* ent32 = a[2] ? static_cast<const DataBlob32*>(p32(a[2])) : nullptr;
  DataBlob64 in64{in32->cbData, in32->pbData ? static_cast<BYTE*>(p32(in32->pbData)) : nullptr};
  DataBlob64 ent64{ent32 ? ent32->cbData : 0, (ent32 && ent32->pbData) ? static_cast<BYTE*>(p32(ent32->pbData)) : nullptr};
  DataBlob64 out64{};
  if (!crypt32_CryptUnprotectData(&in64, nullptr, ent32 ? &ent64 : nullptr, nullptr, nullptr, a[5], &out64)) return 0;
  auto* out32 = static_cast<DataBlob32*>(p32(a[6]));
  out32->cbData = out64.cbData;
  out32->pbData = to32(out64.pbData);
  return 1;
}

// ---------------------------------------------------------------------------
// 2. Extended crypt32.dll X.509 & PKCS#7 helpers (PE64 + PE32)
// ---------------------------------------------------------------------------
struct CertContext32 {
  uint32_t dwCertEncodingType;
  uint32_t pbCertEncoded32;
  uint32_t cbCertEncoded;
  uint32_t pCertInfo32;
  uint32_t hCertStore32;
  std::atomic<uint32_t> refs{1};
  X509*    x509 = nullptr;
};

struct CertChain32 {
  uint32_t cbSize;
  uint32_t dwErrorStatus;
  uint32_t dwInfoStatus;
  uint32_t cChain;
  uint32_t rgpChain32;
  uint32_t pad[5];
};

uint32_t w32_CertAddEncodedCertificateToStore(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2] || a[3] == 0) return 0;
  const unsigned char* p = static_cast<const unsigned char*>(p32(a[2]));
  X509* x = d2i_X509(nullptr, &p, static_cast<long>(a[3]));
  if (!x) return 0;
  if (a[5]) {
    auto* c = new (low32_calloc(1, sizeof(CertContext32))) CertContext32();
    c->dwCertEncodingType = a[1];
    c->cbCertEncoded = a[3];
    void* der = low32_malloc(a[3]);
    if (der) std::memcpy(der, p32(a[2]), a[3]);
    c->pbCertEncoded32 = to32(der);
    c->hCertStore32 = a[0];
    c->x509 = x;
    *static_cast<uint32_t*>(p32(a[5])) = to32(c);
  } else {
    X509_free(x);
  }
  return 1;
}

uint32_t w32_CertDuplicateCertificateContext(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  static_cast<CertContext32*>(p32(a[0]))->refs.fetch_add(1);
  return a[0];
}

uint32_t w32_CertAddCertificateContextToStore(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  if (a[3]) {
    static_cast<CertContext32*>(p32(a[1]))->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[3])) = a[1];
  }
  return 1;
}

uint32_t w32_CertFreeCertificateContext(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 1;
  auto* c = static_cast<CertContext32*>(p32(a[0]));
  if (c->refs.fetch_sub(1) == 1) {
    if (c->x509) X509_free(c->x509);
    if (c->pbCertEncoded32) low32_free(p32(c->pbCertEncoded32));
    c->~CertContext32();
    low32_free(c);
  }
  return 1;
}

uint32_t w32_CertGetCertificateChain(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || !a[7]) return 0;
  auto* ch = static_cast<CertChain32*>(low32_calloc(1, sizeof(CertChain32)));
  if (!ch) return 0;
  ch->cbSize = 40;
  ch->dwErrorStatus = 0;
  *static_cast<uint32_t*>(p32(a[7])) = to32(ch);
  return 1;
}

uint32_t w32_CertFreeCertificateChain(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) low32_free(p32(a[0]));
  return 0;
}

uint32_t w32_CertVerifyCertificateChainPolicy(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || !a[3]) return 0;
  const auto* ch = static_cast<const CertChain32*>(p32(a[1]));
  auto* st = static_cast<uint32_t*>(p32(a[3]));
  st[1] = ch->dwErrorStatus; // dwError
  st[2] = (st[1] == 0) ? 0xFFFFFFFFu : 0u;
  st[3] = (st[1] == 0) ? 0xFFFFFFFFu : 0u;
  return 1;
}

URN_MS_ABI void* crypt32_CertDuplicateCertificateContext(void* ctx) { return ctx; }
URN_MS_ABI BOOL  crypt32_CertAddCertificateContextToStore(HANDLE, void* ctx, DWORD, void** out) {
  if (out) *out = ctx;
  return 1;
}
URN_MS_ABI BOOL  crypt32_CertCompareCertificateName(DWORD, const DataBlob64* n1, const DataBlob64* n2) {
  if (!n1 || !n2 || n1->cbData != n2->cbData) return 0;
  return (n1->cbData == 0 || std::memcmp(n1->pbData, n2->pbData, n1->cbData) == 0) ? 1 : 0;
}
uint32_t w32_CertCompareCertificateName(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || !a[2]) return 0;
  const auto* n1 = static_cast<const DataBlob32*>(p32(a[1]));
  const auto* n2 = static_cast<const DataBlob32*>(p32(a[2]));
  if (n1->cbData != n2->cbData) return 0;
  return (n1->cbData == 0 || std::memcmp(p32(n1->pbData), p32(n2->pbData), n1->cbData) == 0) ? 1u : 0u;
}

URN_MS_ABI BOOL  crypt32_CertCreateCertificateChainEngine(void*, HANDLE* out) {
  if (out) *out = reinterpret_cast<HANDLE>(0x0CE00001ULL);
  return 1;
}
uint32_t w32_CertCreateCertificateChainEngine(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0x0CE00001u;
  return 1;
}
URN_MS_ABI void  crypt32_CertFreeCertificateChainEngine(HANDLE) {}
URN_MS_ABI void* crypt32_CertFindChainInStore(HANDLE, DWORD, DWORD, DWORD, const void*, void*) {
  cpu::set_last_error(0x80092004u);
  return nullptr;
}
URN_MS_ABI void* crypt32_CertFindExtension(LPCSTR, DWORD, void*) { return nullptr; }
URN_MS_ABI BOOL  crypt32_CertGetCertificateContextProperty(const void*, DWORD, void*, DWORD* cb) {
  if (cb) *cb = 0;
  cpu::set_last_error(0x80092004u);
  return 0;
}
URN_MS_ABI BOOL  crypt32_CertSetCertificateContextProperty(const void*, DWORD, DWORD, const void*) { return 1; }
URN_MS_ABI BOOL  crypt32_CertGetIntendedKeyUsage(DWORD, void*, BYTE* usage, DWORD cb) {
  if (usage && cb > 0) std::memset(usage, 0, cb);
  return 0;
}
URN_MS_ABI void* crypt32_CertGetIssuerCertificateFromStore(HANDLE, const void*, void*, DWORD*) {
  cpu::set_last_error(0x80092004u);
  return nullptr;
}
URN_MS_ABI DWORD crypt32_CertGetNameStringW(const void*, DWORD, DWORD, void*, LPWSTR psz, DWORD cch) {
  if (!psz || cch == 0) return 1;
  psz[0] = 0;
  return 1;
}
URN_MS_ABI LONG  crypt32_CertVerifyTimeValidity(void*, void*) { return 0; }
URN_MS_ABI BOOL  crypt32_CryptAcquireCertificatePrivateKey(const void*, DWORD, void*, HANDLE* ph, DWORD*, BOOL*) {
  if (ph) *ph = nullptr;
  return 0;
}
uint32_t w32_CryptAcquireCertificatePrivateKey(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0;
  return 0;
}
URN_MS_ABI BOOL  crypt32_CryptDecodeObjectEx(DWORD, LPCSTR, const BYTE*, DWORD, DWORD, void*, void*, DWORD* cb) {
  if (cb) *cb = 0;
  return 0;
}
URN_MS_ABI BOOL  crypt32_CryptInstallOIDFunctionAddress(HANDLE, DWORD, LPCSTR, DWORD, const void*, DWORD) { return 1; }
URN_MS_ABI BOOL  crypt32_CryptMsgClose(HANDLE) { return 1; }
URN_MS_ABI BOOL  crypt32_CryptMsgGetParam(HANDLE, DWORD, DWORD, void*, DWORD* cb) {
  if (cb) *cb = 0;
  return 0;
}
URN_MS_ABI BOOL  crypt32_CryptQueryObject(DWORD, const void*, DWORD, DWORD, DWORD, DWORD*, DWORD*, DWORD*, HANDLE*, HANDLE*, const void**) {
  cpu::set_last_error(0x80092009u);
  return 0;
}
uint32_t w32_CryptQueryObject(const uint32_t* a, cpu::Guest32Regs*) {
  for (int i = 5; i <= 10; ++i) {
    if (a[i]) *static_cast<uint32_t*>(p32(a[i])) = 0;
  }
  cpu::set_last_error(0x80092009u);
  return 0;
}
URN_MS_ABI BOOL  crypt32_CryptVerifyCertificateSignatureEx(HANDLE, DWORD, DWORD, void*, DWORD, void*, DWORD, void*) {
  return 1;
}

// ---------------------------------------------------------------------------
// 3. wintrust.dll Catalog Admin APIs (OpenSSL SHA-1 file hashing)
// ---------------------------------------------------------------------------
URN_MS_ABI BOOL wt_CryptCATAdminAcquireContext(HANDLE* ph, const void*, DWORD) {
  if (ph) *ph = reinterpret_cast<HANDLE>(0x0CA70001ULL);
  return 1;
}
uint32_t w32_wt_AcquireContext(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) *static_cast<uint32_t*>(p32(a[0])) = 0x0CA70001u;
  return 1;
}
URN_MS_ABI BOOL wt_CryptCATAdminReleaseContext(HANDLE, DWORD) { return 1; }
URN_MS_ABI BOOL wt_CryptCATAdminCalcHashFromFileHandle(HANDLE hFile, DWORD* pcbHash, BYTE* pbHash, DWORD) {
  if (!pcbHash) return 0;
  if (!pbHash || *pcbHash < 20) { *pcbHash = 20; return pbHash ? 0 : 1; }
  int fd = get_fd_for_file_handle(hFile);
  EVP_MD_CTX* ctx = EVP_MD_CTX_new();
  EVP_DigestInit_ex(ctx, EVP_sha1(), nullptr);
  if (fd >= 0) {
    uint8_t buf[4096];
    off_t off = 0;
    for (;;) {
      ssize_t r = ::pread(fd, buf, sizeof(buf), off);
      if (r <= 0) break;
      EVP_DigestUpdate(ctx, buf, static_cast<size_t>(r));
      off += r;
    }
  }
  unsigned int out_len = 20;
  EVP_DigestFinal_ex(ctx, pbHash, &out_len);
  EVP_MD_CTX_free(ctx);
  *pcbHash = out_len;
  return 1;
}
uint32_t w32_wt_CalcHash(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(wt_CryptCATAdminCalcHashFromFileHandle(
      unwrap_h32(a[0]), static_cast<DWORD*>(p32(a[1])), static_cast<BYTE*>(p32(a[2])), a[3]));
}
URN_MS_ABI HANDLE wt_CryptCATAdminEnumCatalogFromHash(HANDLE, BYTE*, DWORD, DWORD, HANDLE*) {
  cpu::set_last_error(1168 /*ERROR_NOT_FOUND*/);
  return nullptr;
}
uint32_t w32_wt_EnumCatalog(const uint32_t*, cpu::Guest32Regs*) {
  cpu::set_last_error(1168);
  return 0;
}
URN_MS_ABI BOOL wt_CryptCATAdminReleaseCatalogContext(HANDLE, HANDLE, DWORD) { return 1; }
URN_MS_ABI BOOL wt_CryptCATCatalogInfoFromContext(HANDLE, void*, DWORD) { return 0; }

// ---------------------------------------------------------------------------
// 4. secur32.dll (GetUserNameExW, SSPI & LSA)
// ---------------------------------------------------------------------------
URN_MS_ABI BYTE sec_GetUserNameExW(int32_t /*fmt*/, LPWSTR buf, ULONG* size) {
  if (!size) return 0;
  const char16_t kUser[] = u"URN-DEVICE\\urn";
  constexpr ULONG kLen = 14;
  if (!buf || *size <= kLen) {
    *size = kLen + 1;
    cpu::set_last_error(234 /*ERROR_MORE_DATA*/);
    return 0;
  }
  std::memcpy(buf, kUser, (kLen + 1) * sizeof(char16_t));
  *size = kLen;
  return 1;
}
URN_MS_ABI LONG sec_AcquireCredentialsHandleW(LPCWSTR, LPCWSTR, ULONG, void*, void*, void*, void*, uint64_t* cred, uint64_t* exp) {
  if (cred) { cred[0] = 1; cred[1] = 1; }
  if (exp) *exp = 0x7FFFFFFFFFFFFFFFULL;
  return 0; // SEC_E_OK
}
URN_MS_ABI LONG sec_AcquireCredentialsHandleA(LPCSTR, LPCSTR, ULONG, void*, void*, void*, void*, uint64_t* cred, uint64_t* exp) {
  return sec_AcquireCredentialsHandleW(nullptr, nullptr, 0, nullptr, nullptr, nullptr, nullptr, cred, exp);
}
URN_MS_ABI LONG sec_InitializeSecurityContextW(void*, void*, LPCWSTR, ULONG, ULONG, ULONG, void*, ULONG, void* out_ctx, void*, ULONG* attr, void*) {
  if (out_ctx) std::memset(out_ctx, 0, 8);
  if (attr) *attr = 0;
  return static_cast<LONG>(0x8009030EL); // SEC_E_NO_CREDENTIALS
}
URN_MS_ABI LONG sec_InitializeSecurityContextA(void*, void*, LPCSTR, ULONG, ULONG, ULONG, void*, ULONG, void* out_ctx, void*, ULONG* attr, void*) {
  return sec_InitializeSecurityContextW(nullptr, nullptr, nullptr, 0, 0, 0, nullptr, 0, out_ctx, nullptr, attr, nullptr);
}
URN_MS_ABI LONG sec_CompleteAuthToken(void*, void*)     { return 0; }
URN_MS_ABI LONG sec_DeleteSecurityContext(void*)        { return 0; }
URN_MS_ABI LONG sec_FreeCredentialsHandle(void*)        { return 0; }
URN_MS_ABI LONG sec_FreeContextBuffer(void* pv) {
  if (pv && is_low32_ptr(pv)) low32_free(pv);
  return 0;
}
URN_MS_ABI LONG sec_QueryContextAttributesW(void*, ULONG, void*) { return static_cast<LONG>(0x80090302L); /*SEC_E_UNSUPPORTED_FUNCTION*/ }
URN_MS_ABI LONG sec_QuerySecurityPackageInfoW(LPCWSTR, void** pp_info) {
  if (pp_info) *pp_info = nullptr;
  return static_cast<LONG>(0x80090305L); // SEC_E_SECPKG_NOT_FOUND
}
uint32_t w32_sec_QuerySecurityPackageInfoW(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  return 0x80090305u;
}
URN_MS_ABI LONG sec_LsaConnectUntrusted(HANDLE* out_h) {
  if (out_h) *out_h = reinterpret_cast<HANDLE>(0x005A0001ULL);
  return 0;
}
uint32_t w32_sec_LsaConnectUntrusted(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) *static_cast<uint32_t*>(p32(a[0])) = 0x005A0001u;
  return 0;
}
URN_MS_ABI LONG sec_LsaDeregisterLogonProcess(HANDLE) { return 0; }
URN_MS_ABI LONG sec_LsaFreeReturnBuffer(void*)        { return 0; }
URN_MS_ABI LONG sec_LsaLogonUser(HANDLE, void*, DWORD, ULONG, void*, ULONG, void*, void*, void** prof, ULONG* prof_len, void*, HANDLE* tok, void*, LONG* sub) {
  if (prof) *prof = nullptr;
  if (prof_len) *prof_len = 0;
  if (tok) *tok = nullptr;
  if (sub) *sub = 0;
  return static_cast<LONG>(0xC0000022u); // STATUS_ACCESS_DENIED
}
uint32_t w32_sec_LsaLogonUser(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[8])  *static_cast<uint32_t*>(p32(a[8]))  = 0;
  if (a[9])  *static_cast<uint32_t*>(p32(a[9]))  = 0;
  if (a[11]) *static_cast<uint32_t*>(p32(a[11])) = 0;
  if (a[13]) *static_cast<uint32_t*>(p32(a[13])) = 0;
  return 0xC0000022u;
}

} // namespace

void register_crypt32_secur32_apis(Runtime& rt) {
  // crypt32.dll
  rt.register_api("crypt32.dll",      "CryptProtectData",                  &crypt32_CryptProtectData);
  rt.register_api("crypt32.dll",      "CryptUnprotectData",                &crypt32_CryptUnprotectData);
  reg32_custom("crypt32.dll",         "CryptProtectData",                  7, w32_CryptProtectData);
  reg32_custom("crypt32.dll",         "CryptUnprotectData",                7, w32_CryptUnprotectData);
  reg32_custom("crypt32.dll",         "CertAddEncodedCertificateToStore",  6, w32_CertAddEncodedCertificateToStore);
  rt.register_api("crypt32.dll",      "CertDuplicateCertificateContext",   &crypt32_CertDuplicateCertificateContext);
  reg32_custom("crypt32.dll",         "CertDuplicateCertificateContext",   1, w32_CertDuplicateCertificateContext);
  rt.register_api("crypt32.dll",      "CertAddCertificateContextToStore",  &crypt32_CertAddCertificateContextToStore);
  reg32_custom("crypt32.dll",         "CertAddCertificateContextToStore",  4, w32_CertAddCertificateContextToStore);
  reg32_custom("crypt32.dll",         "CertFreeCertificateContext",        1, w32_CertFreeCertificateContext);
  reg32_custom("crypt32.dll",         "CertGetCertificateChain",           8, w32_CertGetCertificateChain);
  reg32_custom("crypt32.dll",         "CertFreeCertificateChain",          1, w32_CertFreeCertificateChain);
  reg32_custom("crypt32.dll",         "CertVerifyCertificateChainPolicy",  4, w32_CertVerifyCertificateChainPolicy);
  rt.register_api("crypt32.dll",      "CertCompareCertificateName",        &crypt32_CertCompareCertificateName);
  reg32_custom("crypt32.dll",         "CertCompareCertificateName",        3, w32_CertCompareCertificateName);
  rt.register_api("crypt32.dll",      "CertCreateCertificateChainEngine",  &crypt32_CertCreateCertificateChainEngine);
  reg32_custom("crypt32.dll",         "CertCreateCertificateChainEngine",  2, w32_CertCreateCertificateChainEngine);
  rt.register_api_both("crypt32.dll", "CertFreeCertificateChainEngine",    &crypt32_CertFreeCertificateChainEngine);
  rt.register_api_both("crypt32.dll", "CertFindChainInStore",              &crypt32_CertFindChainInStore);
  rt.register_api_both("crypt32.dll", "CertFindExtension",                 &crypt32_CertFindExtension);
  rt.register_api_both("crypt32.dll", "CertGetCertificateContextProperty", &crypt32_CertGetCertificateContextProperty);
  rt.register_api_both("crypt32.dll", "CertSetCertificateContextProperty", &crypt32_CertSetCertificateContextProperty);
  rt.register_api_both("crypt32.dll", "CertGetIntendedKeyUsage",           &crypt32_CertGetIntendedKeyUsage);
  rt.register_api_both("crypt32.dll", "CertGetIssuerCertificateFromStore", &crypt32_CertGetIssuerCertificateFromStore);
  rt.register_api_both("crypt32.dll", "CertGetNameStringW",                &crypt32_CertGetNameStringW);
  rt.register_api_both("crypt32.dll", "CertVerifyTimeValidity",            &crypt32_CertVerifyTimeValidity);
  rt.register_api("crypt32.dll",      "CryptAcquireCertificatePrivateKey", &crypt32_CryptAcquireCertificatePrivateKey);
  reg32_custom("crypt32.dll",         "CryptAcquireCertificatePrivateKey", 6, w32_CryptAcquireCertificatePrivateKey);
  rt.register_api_both("crypt32.dll", "CryptDecodeObjectEx",               &crypt32_CryptDecodeObjectEx);
  rt.register_api_both("crypt32.dll", "CryptInstallOIDFunctionAddress",    &crypt32_CryptInstallOIDFunctionAddress);
  rt.register_api_both("crypt32.dll", "CryptMsgClose",                     &crypt32_CryptMsgClose);
  rt.register_api_both("crypt32.dll", "CryptMsgGetParam",                  &crypt32_CryptMsgGetParam);
  rt.register_api("crypt32.dll",      "CryptQueryObject",                  &crypt32_CryptQueryObject);
  reg32_custom("crypt32.dll",         "CryptQueryObject",                  11, w32_CryptQueryObject);
  rt.register_api_both("crypt32.dll", "CryptVerifyCertificateSignatureEx", &crypt32_CryptVerifyCertificateSignatureEx);

  // wintrust.dll
  rt.register_api("wintrust.dll",      "CryptCATAdminAcquireContext",         &wt_CryptCATAdminAcquireContext);
  reg32_custom("wintrust.dll",         "CryptCATAdminAcquireContext",         3, w32_wt_AcquireContext);
  rt.register_api_both("wintrust.dll", "CryptCATAdminReleaseContext",         &wt_CryptCATAdminReleaseContext);
  rt.register_api("wintrust.dll",      "CryptCATAdminCalcHashFromFileHandle", &wt_CryptCATAdminCalcHashFromFileHandle);
  reg32_custom("wintrust.dll",         "CryptCATAdminCalcHashFromFileHandle", 4, w32_wt_CalcHash);
  rt.register_api("wintrust.dll",      "CryptCATAdminEnumCatalogFromHash",    &wt_CryptCATAdminEnumCatalogFromHash);
  reg32_custom("wintrust.dll",         "CryptCATAdminEnumCatalogFromHash",    5, w32_wt_EnumCatalog);
  rt.register_api_both("wintrust.dll", "CryptCATAdminReleaseCatalogContext",  &wt_CryptCATAdminReleaseCatalogContext);
  rt.register_api_both("wintrust.dll", "CryptCATCatalogInfoFromContext",      &wt_CryptCATCatalogInfoFromContext);

  // secur32.dll
  rt.register_api_both("secur32.dll", "GetUserNameExW",              &sec_GetUserNameExW);
  rt.register_api_both("secur32.dll", "AcquireCredentialsHandleW",   &sec_AcquireCredentialsHandleW);
  rt.register_api_both("secur32.dll", "AcquireCredentialsHandleA",   &sec_AcquireCredentialsHandleA);
  rt.register_api_both("secur32.dll", "InitializeSecurityContextW",  &sec_InitializeSecurityContextW);
  rt.register_api_both("secur32.dll", "InitializeSecurityContextA",  &sec_InitializeSecurityContextA);
  rt.register_api_both("secur32.dll", "CompleteAuthToken",           &sec_CompleteAuthToken);
  rt.register_api_both("secur32.dll", "DeleteSecurityContext",       &sec_DeleteSecurityContext);
  rt.register_api_both("secur32.dll", "FreeCredentialsHandle",       &sec_FreeCredentialsHandle);
  rt.register_api_both("secur32.dll", "FreeContextBuffer",           &sec_FreeContextBuffer);
  rt.register_api_both("secur32.dll", "QueryContextAttributesW",     &sec_QueryContextAttributesW);
  rt.register_api("secur32.dll",      "QuerySecurityPackageInfoW",   &sec_QuerySecurityPackageInfoW);
  reg32_custom("secur32.dll",         "QuerySecurityPackageInfoW",   2, w32_sec_QuerySecurityPackageInfoW);
  rt.register_api("secur32.dll",      "LsaConnectUntrusted",         &sec_LsaConnectUntrusted);
  reg32_custom("secur32.dll",         "LsaConnectUntrusted",         1, w32_sec_LsaConnectUntrusted);
  rt.register_api_both("secur32.dll", "LsaDeregisterLogonProcess",   &sec_LsaDeregisterLogonProcess);
  rt.register_api_both("secur32.dll", "LsaFreeReturnBuffer",         &sec_LsaFreeReturnBuffer);
  rt.register_api("secur32.dll",      "LsaLogonUser",                &sec_LsaLogonUser);
  reg32_custom("secur32.dll",         "LsaLogonUser",                14, w32_sec_LsaLogonUser);
}

} // namespace urn::win32
