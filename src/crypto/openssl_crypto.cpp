#include "runtime/win32_types.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <cstring>
#include <mutex>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <string>
#include <sys/random.h>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {

// ---------------------------------------------------------------------------
// Real OpenSSL-backed CryptoAPI hashing (advapi32.dll Crypt*Hash)
// ---------------------------------------------------------------------------

struct CryptoHashObj {
  EVP_MD_CTX* ctx = nullptr;
  const EVP_MD* md = nullptr;
  bool finalized = false;
  uint8_t digest[EVP_MAX_MD_SIZE]{};
  unsigned int digest_len = 0;
};

std::mutex g_crypto_mtx;
std::unordered_map<HANDLE, CryptoHashObj*> g_hashes;

const EVP_MD* algid_to_evp_md(DWORD alg_id) {
  switch (alg_id) {
    case 0x00008003u: return EVP_md5();    // CALG_MD5
    case 0x00008004u: return EVP_sha1();   // CALG_SHA1
    case 0x0000800Cu: return EVP_sha256(); // CALG_SHA_256
    case 0x0000800Du: return EVP_sha384(); // CALG_SHA_384
    case 0x0000800Eu: return EVP_sha512(); // CALG_SHA_512
    default:          return nullptr;
  }
}

URN_MS_ABI BOOL adv_CryptCreateHash(HANDLE /*hProv*/, DWORD alg_id, HANDLE /*hKey*/,
                                    DWORD /*flags*/, HANDLE* phHash) {
  if (!phHash) return 0;
  const EVP_MD* md = algid_to_evp_md(alg_id);
  if (!md) {
    cpu::set_last_error(kErrorInvalidParameter);
    return 0;
  }
  EVP_MD_CTX* ctx = EVP_MD_CTX_new();
  if (!ctx || EVP_DigestInit_ex(ctx, md, nullptr) != 1) {
    EVP_MD_CTX_free(ctx);
    return 0;
  }
  auto* obj = new CryptoHashObj{ctx, md, false, {}, 0};
  std::lock_guard<std::mutex> lock(g_crypto_mtx);
  g_hashes[obj] = obj;
  *phHash = obj;
  return 1;
}

URN_MS_ABI BOOL adv_CryptHashData(HANDLE hHash, const BYTE* pbData, DWORD dwDataLen, DWORD /*flags*/) {
  std::lock_guard<std::mutex> lock(g_crypto_mtx);
  auto it = g_hashes.find(hHash);
  if (it == g_hashes.end() || it->second->finalized) return 0;
  if (dwDataLen == 0) return 1;
  if (!pbData) return 0;
  return EVP_DigestUpdate(it->second->ctx, pbData, dwDataLen) == 1 ? 1 : 0;
}

URN_MS_ABI BOOL adv_CryptGetHashParam(HANDLE hHash, DWORD dwParam, BYTE* pbData, DWORD* pdwDataLen, DWORD /*flags*/) {
  if (!pdwDataLen) return 0;
  std::lock_guard<std::mutex> lock(g_crypto_mtx);
  auto it = g_hashes.find(hHash);
  if (it == g_hashes.end()) return 0;
  CryptoHashObj* obj = it->second;

  if (dwParam == 0x0004u) { // HP_HASHSIZE
    DWORD sz = static_cast<DWORD>(EVP_MD_size(obj->md));
    if (!pbData) { *pdwDataLen = 4; return 1; }
    if (*pdwDataLen < 4) { *pdwDataLen = 4; cpu::set_last_error(kErrorInsufficientBuffer); return 0; }
    std::memcpy(pbData, &sz, 4);
    *pdwDataLen = 4;
    return 1;
  }
  if (dwParam == 0x0002u) { // HP_HASHVAL
    if (!obj->finalized) {
      if (EVP_DigestFinal_ex(obj->ctx, obj->digest, &obj->digest_len) != 1) return 0;
      obj->finalized = true;
    }
    if (!pbData) { *pdwDataLen = obj->digest_len; return 1; }
    if (*pdwDataLen < obj->digest_len) {
      *pdwDataLen = obj->digest_len;
      cpu::set_last_error(kErrorInsufficientBuffer);
      return 0;
    }
    std::memcpy(pbData, obj->digest, obj->digest_len);
    *pdwDataLen = obj->digest_len;
    return 1;
  }
  return 0;
}

URN_MS_ABI BOOL adv_CryptDestroyHash(HANDLE hHash) {
  std::lock_guard<std::mutex> lock(g_crypto_mtx);
  auto it = g_hashes.find(hHash);
  if (it == g_hashes.end()) return 0;
  EVP_MD_CTX_free(it->second->ctx);
  delete it->second;
  g_hashes.erase(it);
  return 1;
}

// ---------------------------------------------------------------------------
// Real OpenSSL-backed X.509 certificate chain verification (crypt32.dll)
// ---------------------------------------------------------------------------

struct CertStoreObj {
  X509_STORE* store = nullptr;
  STACK_OF(X509)* untrusted = nullptr;
  std::mutex mtx;
};

// Matches Win32 CERT_CONTEXT layout at offsets 0..39, followed by our X509*
struct WinCertContext {
  DWORD dwCertEncodingType;
  BYTE* pbCertEncoded;
  DWORD cbCertEncoded;
  void* pCertInfo;
  HANDLE hCertStore;
  // Urn private tail:
  X509* x509;
};

// Matches Win32 CERT_CHAIN_CONTEXT prefix + Urn verification tail
struct WinCertChainContext {
  DWORD cbSize;
  DWORD dwErrorStatus;
  DWORD dwInfoStatus;
  DWORD cChain;
  void* rgpChain;
  DWORD cLowerQualityChainContext;
  void* rgpLowerQualityChainContext;
  BOOL  fHasRevocationFreshnessTime;
  DWORD dwRevocationFreshnessTime;
  // Urn private tail:
  X509* leaf;
  int   openssl_verify_err;
};

struct CERT_CHAIN_POLICY_PARA {
  DWORD cbSize;
  DWORD dwFlags;
  void* pvExtraPolicyPara;
};

struct SSL_EXTRA_CERT_CHAIN_POLICY_PARA {
  DWORD    cbSize;
  DWORD    dwAuthType;
  DWORD    fdwChecks;
  LPCWSTR  pwszServerName;
};

struct CERT_CHAIN_POLICY_STATUS {
  DWORD cbSize;
  DWORD dwError;
  LONG  lChainIndex;
  LONG  lElementIndex;
  void* pvExtraPolicyStatus;
};

std::mutex g_store_mtx;
std::unordered_map<HANDLE, CertStoreObj*> g_stores;

DWORD map_openssl_err_to_trust_status(int err) {
  switch (err) {
    case X509_V_OK:                                     return 0;
    case X509_V_ERR_CERT_HAS_EXPIRED:
    case X509_V_ERR_CERT_NOT_YET_VALID:                 return 0x00000001u; // CERT_TRUST_IS_NOT_TIME_VALID
    case X509_V_ERR_CERT_REVOKED:                       return 0x00000004u; // CERT_TRUST_IS_REVOKED
    case X509_V_ERR_CERT_SIGNATURE_FAILURE:             return 0x00000008u; // CERT_TRUST_IS_NOT_SIGNATURE_VALID
    case X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT:
    case X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN:
    case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT:
    case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY:  return 0x00000020u; // CERT_TRUST_IS_UNTRUSTED_ROOT
    default:                                            return 0x00010000u; // CERT_TRUST_IS_PARTIAL_CHAIN
  }
}

DWORD map_openssl_err_to_policy_error(int err) {
  switch (err) {
    case X509_V_OK:                                     return 0;
    case X509_V_ERR_CERT_HAS_EXPIRED:
    case X509_V_ERR_CERT_NOT_YET_VALID:                 return 0x800B0101u; // CERT_E_EXPIRED
    case X509_V_ERR_CERT_REVOKED:                       return 0x800B010Cu; // CERT_E_REVOKED
    case X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT:
    case X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN:
    case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT:
    case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY:  return 0x800B0109u; // CERT_E_UNTRUSTEDROOT
    case X509_V_ERR_HOSTNAME_MISMATCH:                  return 0x800B010Fu; // CERT_E_CN_NO_MATCH
    default:                                            return 0x800B010Au; // CERT_E_CHAINING
  }
}

URN_MS_ABI HANDLE crypt32_CertOpenStore(LPCSTR /*prov*/, DWORD /*enc*/, uintptr_t /*hProv*/,
                                        DWORD /*flags*/, const void* /*para*/) {
  auto* obj = new CertStoreObj();
  obj->store = X509_STORE_new();
  if (obj->store) {
    X509_STORE_set_default_paths(obj->store);
  }
  obj->untrusted = sk_X509_new_null();
  std::lock_guard<std::mutex> lock(g_store_mtx);
  g_stores[obj] = obj;
  return obj;
}

URN_MS_ABI BOOL crypt32_CertCloseStore(HANDLE hStore, DWORD /*flags*/) {
  std::lock_guard<std::mutex> lock(g_store_mtx);
  auto it = g_stores.find(hStore);
  if (it == g_stores.end()) return 0;
  CertStoreObj* obj = it->second;
  g_stores.erase(it);
  if (obj->untrusted) sk_X509_pop_free(obj->untrusted, X509_free);
  if (obj->store) X509_STORE_free(obj->store);
  delete obj;
  return 1;
}

URN_MS_ABI BOOL crypt32_CertAddEncodedCertificateToStore(HANDLE hStore, DWORD enc_type,
                                                         const BYTE* pbCertEncoded, DWORD cbCertEncoded,
                                                         DWORD /*add_disp*/, WinCertContext** ppCertCtx) {
  if (!pbCertEncoded || cbCertEncoded == 0) return 0;
  const unsigned char* p = pbCertEncoded;
  X509* x = d2i_X509(nullptr, &p, static_cast<long>(cbCertEncoded));
  if (!x) return 0;

  {
    std::lock_guard<std::mutex> lock(g_store_mtx);
    if (auto it = g_stores.find(hStore); it != g_stores.end() && it->second->untrusted) {
      X509_up_ref(x);
      sk_X509_push(it->second->untrusted, x);
    }
  }

  if (ppCertCtx) {
    auto* ctx = new WinCertContext{};
    ctx->dwCertEncodingType = enc_type;
    ctx->cbCertEncoded = cbCertEncoded;
    ctx->pbCertEncoded = new BYTE[cbCertEncoded];
    std::memcpy(ctx->pbCertEncoded, pbCertEncoded, cbCertEncoded);
    ctx->hCertStore = hStore;
    ctx->x509 = x; // transfers initial ref
    *ppCertCtx = ctx;
  } else {
    X509_free(x);
  }
  return 1;
}

URN_MS_ABI BOOL crypt32_CertFreeCertificateContext(WinCertContext* pCertCtx) {
  if (!pCertCtx) return 1;
  if (pCertCtx->x509) X509_free(pCertCtx->x509);
  delete[] pCertCtx->pbCertEncoded;
  delete pCertCtx;
  return 1;
}

URN_MS_ABI BOOL crypt32_CertGetCertificateChain(HANDLE /*hEngine*/, const WinCertContext* pCertCtx,
                                                const void* /*pTime*/, HANDLE hAdditionalStore,
                                                const void* /*pChainPara*/, DWORD /*flags*/,
                                                void* /*reserved*/, WinCertChainContext** ppChainCtx) {
  if (!pCertCtx || !pCertCtx->x509 || !ppChainCtx) return 0;

  X509_STORE* tmp_store = nullptr;
  X509_STORE* use_store = nullptr;
  STACK_OF(X509)* untrusted = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_store_mtx);
    HANDLE sid = hAdditionalStore ? hAdditionalStore : pCertCtx->hCertStore;
    if (auto it = g_stores.find(sid); it != g_stores.end()) {
      use_store = it->second->store;
      untrusted = it->second->untrusted;
    }
  }
  if (!use_store) {
    tmp_store = X509_STORE_new();
    X509_STORE_set_default_paths(tmp_store);
    use_store = tmp_store;
  }

  X509_STORE_CTX* vctx = X509_STORE_CTX_new();
  int ok = 0;
  int verr = X509_V_ERR_UNSPECIFIED;
  if (vctx && X509_STORE_CTX_init(vctx, use_store, pCertCtx->x509, untrusted) == 1) {
    ok = X509_verify_cert(vctx);
    verr = (ok == 1) ? X509_V_OK : X509_STORE_CTX_get_error(vctx);
  }
  X509_STORE_CTX_free(vctx);
  if (tmp_store) X509_STORE_free(tmp_store);

  auto* chain = new WinCertChainContext{};
  chain->cbSize = 48; // Win32 CERT_CHAIN_CONTEXT size
  chain->dwErrorStatus = map_openssl_err_to_trust_status(verr);
  chain->leaf = pCertCtx->x509;
  X509_up_ref(chain->leaf);
  chain->openssl_verify_err = verr;
  *ppChainCtx = chain;

  if (verr != X509_V_OK) {
    URN_WARN("crypt32", "X509_verify_cert failed: %s (code=%d)",
             X509_verify_cert_error_string(verr), verr);
  }
  return 1;
}

URN_MS_ABI void crypt32_CertFreeCertificateChain(WinCertChainContext* pChainCtx) {
  if (!pChainCtx) return;
  if (pChainCtx->leaf) X509_free(pChainCtx->leaf);
  delete pChainCtx;
}

URN_MS_ABI BOOL crypt32_CertVerifyCertificateChainPolicy(LPCSTR pszPolicyOID,
                                                         const WinCertChainContext* pChainCtx,
                                                         const CERT_CHAIN_POLICY_PARA* pPolicyPara,
                                                         CERT_CHAIN_POLICY_STATUS* pStatus) {
  if (!pChainCtx || !pStatus) return 0;
  int err = pChainCtx->openssl_verify_err;

  // CERT_CHAIN_POLICY_SSL == (LPCSTR)4
  if (err == X509_V_OK && reinterpret_cast<uintptr_t>(pszPolicyOID) == 4 &&
      pPolicyPara && pPolicyPara->pvExtraPolicyPara && pChainCtx->leaf) {
    const auto* ssl_para = static_cast<const SSL_EXTRA_CERT_CHAIN_POLICY_PARA*>(pPolicyPara->pvExtraPolicyPara);
    if (ssl_para->pwszServerName && *ssl_para->pwszServerName) {
      std::string host = utf::utf16_to_utf8(
          std::u16string_view(ssl_para->pwszServerName, w16len(ssl_para->pwszServerName)));
      // Verify hostname or IP literal via non-deprecated X509_STORE_CTX + X509_VERIFY_PARAM
      X509_STORE* store = X509_STORE_new();
      X509_STORE_CTX* vctx = store ? X509_STORE_CTX_new() : nullptr;
      bool matched = false;
      if (vctx && X509_STORE_CTX_init(vctx, store, pChainCtx->leaf, nullptr) == 1) {
        X509_VERIFY_PARAM* vp = X509_STORE_CTX_get0_param(vctx);
        X509_VERIFY_PARAM_set_flags(vp, X509_V_FLAG_PARTIAL_CHAIN);
        X509_STORE_add_cert(store, pChainCtx->leaf);
        if (X509_VERIFY_PARAM_set1_ip_asc(vp, host.c_str()) != 1) {
          X509_VERIFY_PARAM_set1_host(vp, host.c_str(), host.size());
        }
        matched = (X509_verify_cert(vctx) == 1);
      }
      if (vctx) X509_STORE_CTX_free(vctx);
      if (store) X509_STORE_free(store);
      if (!matched) {
        URN_WARN("crypt32", "X509 hostname mismatch for '%s'", host.c_str());
        err = X509_V_ERR_HOSTNAME_MISMATCH;
      }
    }
  }

  pStatus->dwError = map_openssl_err_to_policy_error(err);
  pStatus->lChainIndex = (pStatus->dwError == 0) ? -1 : 0;
  pStatus->lElementIndex = (pStatus->dwError == 0) ? -1 : 0;
  return 1;
}

URN_MS_ABI LONG bcrypt_GenRandom(void*, BYTE* buf, ULONG len, ULONG) {
  if (!buf || len == 0) return 0;
  ssize_t got = getrandom(buf, len, 0);
  if (got < static_cast<ssize_t>(len)) std::memset(buf, 0xA5, len);
  return 0; // STATUS_SUCCESS
}

URN_MS_ABI BOOL adv_CryptAcquireContextW(HANDLE* prov, LPCWSTR, LPCWSTR, DWORD, DWORD) {
  if (prov) *prov = reinterpret_cast<HANDLE>(0xC87001ULL);
  return 1;
}
URN_MS_ABI BOOL adv_CryptAcquireContextA(HANDLE* prov, LPCSTR, LPCSTR, DWORD, DWORD) {
  if (prov) *prov = reinterpret_cast<HANDLE>(0xC87001ULL);
  return 1;
}
URN_MS_ABI BOOL adv_CryptGenRandom(HANDLE, DWORD len, BYTE* buf) {
  if (!buf || len == 0) return 1;
  ssize_t got = getrandom(buf, len, 0);
  if (got < static_cast<ssize_t>(len)) std::memset(buf, 0x5A, len);
  return 1;
}
URN_MS_ABI BOOL adv_CryptReleaseContext(HANDLE, DWORD) { return 1; }

} // namespace

void register_crypt32_apis(Runtime& rt) {
  rt.register_api("bcrypt.dll",   "BCryptGenRandom",                  &bcrypt_GenRandom);
  rt.register_api("advapi32.dll", "CryptAcquireContextW",             &adv_CryptAcquireContextW);
  rt.register_api("advapi32.dll", "CryptAcquireContextA",             &adv_CryptAcquireContextA);
  rt.register_api("advapi32.dll", "CryptGenRandom",                   &adv_CryptGenRandom);
  rt.register_api("advapi32.dll", "CryptReleaseContext",              &adv_CryptReleaseContext);
  rt.register_api("advapi32.dll", "CryptCreateHash",                  &adv_CryptCreateHash);
  rt.register_api("advapi32.dll", "CryptHashData",                    &adv_CryptHashData);
  rt.register_api("advapi32.dll", "CryptGetHashParam",                &adv_CryptGetHashParam);
  rt.register_api("advapi32.dll", "CryptDestroyHash",                 &adv_CryptDestroyHash);
  rt.register_api("crypt32.dll",  "CertOpenStore",                    &crypt32_CertOpenStore);
  rt.register_api("crypt32.dll",  "CertCloseStore",                   &crypt32_CertCloseStore);
  rt.register_api("crypt32.dll",  "CertAddEncodedCertificateToStore", &crypt32_CertAddEncodedCertificateToStore);
  rt.register_api("crypt32.dll",  "CertFreeCertificateContext",       &crypt32_CertFreeCertificateContext);
  rt.register_api("crypt32.dll",  "CertGetCertificateChain",          &crypt32_CertGetCertificateChain);
  rt.register_api("crypt32.dll",  "CertFreeCertificateChain",         &crypt32_CertFreeCertificateChain);
  rt.register_api("crypt32.dll",  "CertVerifyCertificateChainPolicy", &crypt32_CertVerifyCertificateChainPolicy);
}

} // namespace urn::win32
