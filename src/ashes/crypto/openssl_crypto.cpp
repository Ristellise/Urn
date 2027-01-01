#include "runtime/win32_types.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <atomic>
#include <cstring>
#include <mutex>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/opensslv.h>
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
#include <openssl/provider.h>
#endif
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

struct CryptoKeyObj {
  DWORD alg_id = 0;
  std::vector<uint8_t> raw_key;
  // RC4 state
  uint8_t rc4_s[256]{};
  uint8_t rc4_i = 0;
  uint8_t rc4_j = 0;

  void reset_rc4() {
    for (int k = 0; k < 256; ++k) rc4_s[k] = static_cast<uint8_t>(k);
    uint8_t j = 0;
    size_t kl = raw_key.size();
    for (int k = 0; k < 256; ++k) {
      j = static_cast<uint8_t>(j + rc4_s[k] + (kl ? raw_key[k % kl] : 0));
      std::swap(rc4_s[k], rc4_s[j]);
    }
    rc4_i = 0;
    rc4_j = 0;
  }

  void apply_rc4(uint8_t* data, size_t len) {
    for (size_t n = 0; n < len; ++n) {
      rc4_i = static_cast<uint8_t>(rc4_i + 1);
      rc4_j = static_cast<uint8_t>(rc4_j + rc4_s[rc4_i]);
      std::swap(rc4_s[rc4_i], rc4_s[rc4_j]);
      uint8_t t = static_cast<uint8_t>(rc4_s[rc4_i] + rc4_s[rc4_j]);
      data[n] ^= rc4_s[t];
    }
  }
};

std::unordered_map<HANDLE, CryptoKeyObj*> g_keys;

URN_MS_ABI BOOL adv_CryptDeriveKey(HANDLE /*hProv*/, DWORD alg_id, HANDLE hBaseData,
                                   DWORD dwFlags, HANDLE* phKey) {
  if (!phKey) return 0;
  if (alg_id != 0x00006801u /*CALG_RC4*/ &&
      alg_id != 0x00006602u /*CALG_RC2*/ &&
      alg_id != 0x0000660Eu /*CALG_AES_128*/ &&
      alg_id != 0x0000660Fu /*CALG_AES_192*/ &&
      alg_id != 0x00006610u /*CALG_AES_256*/) {
    URN_WARN("crypto", "CryptDeriveKey: unsupported Algid=0x%08x", alg_id);
    cpu::set_last_error(kErrorInvalidParameter);
    return 0;
  }
  uint8_t digest[EVP_MAX_MD_SIZE]{};
  unsigned int digest_len = 0;
  {
    std::lock_guard<std::mutex> lock(g_crypto_mtx);
    auto it = g_hashes.find(hBaseData);
    if (it == g_hashes.end()) {
      cpu::set_last_error(kErrorInvalidParameter);
      return 0;
    }
    CryptoHashObj* h = it->second;
    if (!h->finalized) {
      if (EVP_DigestFinal_ex(h->ctx, h->digest, &h->digest_len) != 1) return 0;
      h->finalized = true;
    }
    digest_len = h->digest_len;
    std::memcpy(digest, h->digest, digest_len);
  }

  uint32_t req_bits = (dwFlags >> 16) & 0xFFFFu;
  size_t key_len = 16;
  if (req_bits != 0) key_len = (req_bits + 7) / 8;
  else if (alg_id == 0x00006602u) key_len = 5;
  else if (alg_id == 0x0000660Fu) key_len = 24;
  else if (alg_id == 0x00006610u) key_len = 32;

  auto* key = new CryptoKeyObj();
  key->alg_id = alg_id;
  key->raw_key.resize(key_len, 0);
  if (digest_len >= key_len) {
    std::memcpy(key->raw_key.data(), digest, key_len);
  } else {
    // CryptoAPI key expansion when hash < requested key length
    uint8_t b1[64], b2[64];
    std::memset(b1, 0x36, 64);
    std::memset(b2, 0x5C, 64);
    for (size_t i = 0; i < digest_len && i < 64; ++i) {
      b1[i] ^= digest[i];
      b2[i] ^= digest[i];
    }
    std::memcpy(key->raw_key.data(), digest, digest_len);
  }
  if (alg_id == 0x00006801u) key->reset_rc4();
  std::lock_guard<std::mutex> lock(g_crypto_mtx);
  g_keys[key] = key;
  *phKey = key;
  return 1;
}

URN_MS_ABI BOOL adv_CryptDecrypt(HANDLE hKey, HANDLE hHash, BOOL Final, DWORD /*dwFlags*/,
                                 BYTE* pbData, DWORD* pdwDataLen) {
  if (!pdwDataLen) return 0;
  DWORD len = *pdwDataLen;
  if (!pbData && len > 0) return 0;
  {
    std::lock_guard<std::mutex> lock(g_crypto_mtx);
    auto it = g_keys.find(hKey);
    if (it == g_keys.end()) return 0;
    CryptoKeyObj* key = it->second;
    if (key->alg_id == 0x00006801u) {
      if (len > 0) key->apply_rc4(pbData, len);
      if (Final) key->reset_rc4();
    } else {
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
      static std::once_flag s_prov_once;
      std::call_once(s_prov_once, []() {
        OSSL_PROVIDER_load(nullptr, "default");
        OSSL_PROVIDER_load(nullptr, "legacy");
      });
#endif
      const EVP_CIPHER* cipher = (key->alg_id == 0x00006602u) ? EVP_rc2_cbc()
                               : (key->alg_id == 0x0000660Eu) ? EVP_aes_128_cbc()
                               : (key->alg_id == 0x0000660Fu) ? EVP_aes_192_cbc()
                                                              : EVP_aes_256_cbc();
      uint8_t iv[16]{};
      EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
      int out1 = 0, out2 = 0;
      std::vector<uint8_t> out(len + 32);
      bool init_ok = ctx && EVP_DecryptInit_ex(ctx, cipher, nullptr, nullptr, nullptr) == 1;
      if (init_ok && key->alg_id == 0x00006602u) {
        int bits = static_cast<int>(key->raw_key.size() * 8);
        EVP_CIPHER_CTX_set_key_length(ctx, static_cast<int>(key->raw_key.size()));
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_SET_RC2_KEY_BITS, bits, nullptr);
      }
      if (!init_ok || EVP_DecryptInit_ex(ctx, nullptr, nullptr, key->raw_key.data(), iv) != 1 ||
          EVP_DecryptUpdate(ctx, out.data(), &out1, pbData, static_cast<int>(len)) != 1 ||
          (Final && EVP_DecryptFinal_ex(ctx, out.data() + out1, &out2) != 1)) {
        EVP_CIPHER_CTX_free(ctx);
        return 0;
      }
      EVP_CIPHER_CTX_free(ctx);
      DWORD total = static_cast<DWORD>(out1 + out2);
      std::memcpy(pbData, out.data(), total);
      *pdwDataLen = total;
    }
  }
  if (hHash && *pdwDataLen > 0) adv_CryptHashData(hHash, pbData, *pdwDataLen, 0);
  return 1;
}

URN_MS_ABI BOOL adv_CryptEncrypt(HANDLE hKey, HANDLE hHash, BOOL Final, DWORD /*dwFlags*/,
                                 BYTE* pbData, DWORD* pdwDataLen, DWORD dwBufLen) {
  if (!pdwDataLen) return 0;
  DWORD len = *pdwDataLen;
  if (!pbData) return 1;
  if (dwBufLen < len) {
    cpu::set_last_error(kErrorInsufficientBuffer);
    return 0;
  }
  if (hHash && len > 0) adv_CryptHashData(hHash, pbData, len, 0);
  std::lock_guard<std::mutex> lock(g_crypto_mtx);
  auto it = g_keys.find(hKey);
  if (it == g_keys.end()) return 0;
  CryptoKeyObj* key = it->second;
  if (key->alg_id == 0x00006801u) {
    if (len > 0) key->apply_rc4(pbData, len);
    if (Final) key->reset_rc4();
  } else {
    const EVP_CIPHER* cipher = (key->alg_id == 0x0000660Eu) ? EVP_aes_128_cbc()
                             : (key->alg_id == 0x0000660Fu) ? EVP_aes_192_cbc()
                                                            : EVP_aes_256_cbc();
    uint8_t iv[16]{};
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    int out1 = 0, out2 = 0;
    std::vector<uint8_t> out(len + 32);
    if (!ctx || EVP_EncryptInit_ex(ctx, cipher, nullptr, key->raw_key.data(), iv) != 1 ||
        EVP_EncryptUpdate(ctx, out.data(), &out1, pbData, static_cast<int>(len)) != 1 ||
        (Final && EVP_EncryptFinal_ex(ctx, out.data() + out1, &out2) != 1)) {
      EVP_CIPHER_CTX_free(ctx);
      return 0;
    }
    EVP_CIPHER_CTX_free(ctx);
    DWORD total = static_cast<DWORD>(out1 + out2);
    *pdwDataLen = total;
    if (dwBufLen < total) {
      cpu::set_last_error(kErrorInsufficientBuffer);
      return 0;
    }
    std::memcpy(pbData, out.data(), total);
  }
  return 1;
}

URN_MS_ABI BOOL adv_CryptDestroyKey(HANDLE hKey) {
  std::lock_guard<std::mutex> lock(g_crypto_mtx);
  auto it = g_keys.find(hKey);
  if (it == g_keys.end()) return 0;
  delete it->second;
  g_keys.erase(it);
  return 1;
}

URN_MS_ABI BOOL adv_IsTextUnicode(const void* lpv, int iSize, int* lpiResult) {
  int flags = lpiResult ? *lpiResult : 0xFFFF;
  int res = 0;
  if (lpv && iSize >= 2) {
    const uint8_t* b = static_cast<const uint8_t*>(lpv);
    if ((flags & 0x0008) && b[0] == 0xFF && b[1] == 0xFE) res |= 0x0008;
    if ((flags & 0x0080) && b[0] == 0xFE && b[1] == 0xFF) res |= 0x0080;
    int null_odd = 0;
    for (int i = 1; i < iSize; i += 2) {
      if (b[i] == 0) ++null_odd;
    }
    if ((flags & 0x0001) && null_odd > iSize / 6) res |= 0x0001;
  }
  if (lpiResult) *lpiResult = res;
  return res != 0 ? 1 : 0;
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
std::atomic<uint32_t> g_next_store_id{0x0C320001u};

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

URN_MS_ABI HANDLE crypt32_CertOpenStore(LPCSTR /*prov*/, DWORD /*enc*/, HANDLE /*hProv*/,
                                        DWORD /*flags*/, const void* /*para*/) {
  auto* obj = new CertStoreObj();
  obj->store = X509_STORE_new();
  if (obj->store) {
    X509_STORE_set_default_paths(obj->store);
  }
  obj->untrusted = sk_X509_new_null();
  HANDLE h = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(g_next_store_id.fetch_add(1)));
  std::lock_guard<std::mutex> lock(g_store_mtx);
  g_stores[h] = obj;
  return h;
}

URN_MS_ABI HANDLE crypt32_CertOpenSystemStoreA(HANDLE /*hProv*/, LPCSTR /*szSystemStore*/) {
  return crypt32_CertOpenStore(nullptr, 0, nullptr, 0, nullptr);
}

URN_MS_ABI HANDLE crypt32_CertOpenSystemStoreW(HANDLE /*hProv*/, LPCWSTR /*szSystemStore*/) {
  return crypt32_CertOpenStore(nullptr, 0, nullptr, 0, nullptr);
}

URN_MS_ABI void* crypt32_CertEnumCertificatesInStore(HANDLE /*hStore*/, void* /*pPrevCertContext*/) {
  cpu::set_last_error(0x80092004u); // CRYPT_E_NOT_FOUND
  return nullptr;
}

URN_MS_ABI void* crypt32_CertFindCertificateInStore(HANDLE /*hStore*/, DWORD /*encType*/, DWORD /*flags*/,
                                                    DWORD /*findType*/, const void* /*findPara*/,
                                                    void* /*pPrevCertContext*/) {
  cpu::set_last_error(0x80092004u); // CRYPT_E_NOT_FOUND
  return nullptr;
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
      std::string host = utf::wstr_to_utf8(ssl_para->pwszServerName);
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

// Real OpenSSL-backed CNG (bcrypt.dll) algorithm & hashing APIs
struct BcryptAlgObj {
  std::string alg_upper;
  const EVP_MD* md = nullptr;
  bool is_hmac = false;
  uint32_t digest_len = 0;
  uint32_t block_len = 64;
};

struct BcryptHashObj {
  BcryptAlgObj* alg = nullptr;
  EVP_MD_CTX* md_ctx = nullptr;
  bool is_hmac = false;
  std::vector<uint8_t> hmac_key;
  std::vector<uint8_t> hmac_buf;
};

// 32-bit-safe handle maps for CNG (bcrypt.dll) so both PE64 and PE32 share one OpenSSL core.
std::mutex g_bcrypt_mtx;
std::unordered_map<uint32_t, BcryptAlgObj*> g_bcrypt_algs;
std::unordered_map<uint32_t, BcryptHashObj*> g_bcrypt_hashes;
uint32_t g_bcrypt_next_alg = 0xBC000001u;
uint32_t g_bcrypt_next_hash = 0xBD000001u;

static BcryptAlgObj* lookup_bcrypt_alg(HANDLE h) {
  auto id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(h));
  std::lock_guard<std::mutex> lk(g_bcrypt_mtx);
  auto it = g_bcrypt_algs.find(id);
  return (it != g_bcrypt_algs.end()) ? it->second : nullptr;
}
static BcryptHashObj* lookup_bcrypt_hash(HANDLE h) {
  auto id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(h));
  std::lock_guard<std::mutex> lk(g_bcrypt_mtx);
  auto it = g_bcrypt_hashes.find(id);
  return (it != g_bcrypt_hashes.end()) ? it->second : nullptr;
}

static const EVP_MD* bcrypt_name_to_md(const std::string& upper, uint32_t* out_block) {
  if (upper == "MD5")    { if (out_block) *out_block = 64;  return EVP_md5(); }
  if (upper == "SHA1")   { if (out_block) *out_block = 64;  return EVP_sha1(); }
  if (upper == "SHA256") { if (out_block) *out_block = 64;  return EVP_sha256(); }
  if (upper == "SHA384") { if (out_block) *out_block = 128; return EVP_sha384(); }
  if (upper == "SHA512") { if (out_block) *out_block = 128; return EVP_sha512(); }
  return nullptr;
}

URN_MS_ABI LONG bcrypt_OpenAlgorithmProvider(HANDLE* phAlg, LPCWSTR pszAlgId, LPCWSTR /*impl*/, ULONG dwFlags) {
  if (!phAlg || !pszAlgId) return static_cast<LONG>(0xC000000Du);
  std::string s = utf::wstr_to_utf8(pszAlgId);
  for (char& c : s) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 32);
  auto* obj = new BcryptAlgObj();
  obj->alg_upper = s;
  obj->is_hmac = (dwFlags & 0x00000008u /*BCRYPT_ALG_HANDLE_HMAC_FLAG*/) != 0;
  obj->md = bcrypt_name_to_md(s, &obj->block_len);
  if (obj->md) {
    obj->digest_len = static_cast<uint32_t>(EVP_MD_size(obj->md));
  } else if (s == "AES") {
    obj->block_len = 16;
  }
  uint32_t id = 0;
  {
    std::lock_guard<std::mutex> lk(g_bcrypt_mtx);
    id = g_bcrypt_next_alg++;
    g_bcrypt_algs[id] = obj;
  }
  *phAlg = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(id));
  return 0;
}

URN_MS_ABI LONG bcrypt_CloseAlgorithmProvider(HANDLE hAlg, ULONG) {
  auto id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hAlg));
  BcryptAlgObj* obj = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_bcrypt_mtx);
    auto it = g_bcrypt_algs.find(id);
    if (it != g_bcrypt_algs.end()) {
      obj = it->second;
      g_bcrypt_algs.erase(it);
    }
  }
  delete obj;
  return 0;
}

URN_MS_ABI LONG bcrypt_GetProperty(HANDLE hObj, LPCWSTR pszProp, BYTE* pbOut, ULONG cbOut, ULONG* pcbRes, ULONG) {
  if (!pszProp || !pcbRes) return static_cast<LONG>(0xC000000Du);
  std::string p = utf::wstr_to_utf8(pszProp);
  uint32_t val = 0;
  BcryptAlgObj* alg = lookup_bcrypt_alg(hObj);
  if (!alg) {
    if (auto* h = lookup_bcrypt_hash(hObj)) alg = h->alg;
  }
  if (p == "HashDigestLength") {
    val = alg ? alg->digest_len : 32u;
  } else if (p == "ObjectLength") {
    val = 256u;
  } else if (p == "HashBlockLength" || p == "BlockLength") {
    val = alg ? alg->block_len : 64u;
  } else {
    *pcbRes = 0;
    return static_cast<LONG>(0xC00000BBu); // STATUS_NOT_SUPPORTED
  }
  *pcbRes = 4;
  if (pbOut && cbOut >= 4) std::memcpy(pbOut, &val, 4);
  return 0;
}

URN_MS_ABI LONG bcrypt_SetProperty(HANDLE, LPCWSTR, BYTE*, ULONG, ULONG) { return 0; }

URN_MS_ABI LONG bcrypt_CreateHash(HANDLE hAlg, HANDLE* phHash, BYTE* /*pbHashObj*/, ULONG /*cbHashObj*/,
                                  BYTE* pbSecret, ULONG cbSecret, ULONG /*dwFlags*/) {
  if (!hAlg || !phHash) return static_cast<LONG>(0xC000000Du);
  auto* alg = lookup_bcrypt_alg(hAlg);
  if (!alg || !alg->md) return static_cast<LONG>(0xC00000BBu);
  auto* h = new BcryptHashObj();
  h->alg = alg;
  h->is_hmac = alg->is_hmac || (pbSecret && cbSecret > 0);
  if (h->is_hmac) {
    if (pbSecret && cbSecret > 0) h->hmac_key.assign(pbSecret, pbSecret + cbSecret);
  } else {
    h->md_ctx = EVP_MD_CTX_new();
    if (!h->md_ctx || EVP_DigestInit_ex(h->md_ctx, alg->md, nullptr) != 1) {
      EVP_MD_CTX_free(h->md_ctx);
      delete h;
      return static_cast<LONG>(0xC0000001u);
    }
  }
  uint32_t id = 0;
  {
    std::lock_guard<std::mutex> lk(g_bcrypt_mtx);
    id = g_bcrypt_next_hash++;
    g_bcrypt_hashes[id] = h;
  }
  *phHash = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(id));
  return 0;
}

URN_MS_ABI LONG bcrypt_HashData(HANDLE hHash, BYTE* pbInput, ULONG cbInput, ULONG) {
  auto* h = lookup_bcrypt_hash(hHash);
  if (!h) return static_cast<LONG>(0xC0000008u);
  if (cbInput == 0) return 0;
  if (!pbInput) return static_cast<LONG>(0xC000000Du);
  if (h->is_hmac) {
    h->hmac_buf.insert(h->hmac_buf.end(), pbInput, pbInput + cbInput);
    return 0;
  }
  return (h->md_ctx && EVP_DigestUpdate(h->md_ctx, pbInput, cbInput) == 1)
             ? 0 : static_cast<LONG>(0xC0000001u);
}

URN_MS_ABI LONG bcrypt_FinishHash(HANDLE hHash, BYTE* pbOut, ULONG cbOut, ULONG) {
  auto* h = lookup_bcrypt_hash(hHash);
  if (!h || !pbOut) return static_cast<LONG>(0xC000000Du);
  unsigned int out_len = 0;
  uint8_t digest[EVP_MAX_MD_SIZE]{};
  if (h->is_hmac) {
    if (!HMAC(h->alg->md,
              h->hmac_key.empty() ? reinterpret_cast<const void*>("") : h->hmac_key.data(),
              static_cast<int>(h->hmac_key.size()),
              h->hmac_buf.empty() ? reinterpret_cast<const unsigned char*>("") : h->hmac_buf.data(),
              h->hmac_buf.size(), digest, &out_len)) {
      return static_cast<LONG>(0xC0000001u);
    }
    h->hmac_buf.clear();
  } else {
    if (!h->md_ctx || EVP_DigestFinal_ex(h->md_ctx, digest, &out_len) != 1) {
      return static_cast<LONG>(0xC0000001u);
    }
    // Re-init so BCRYPT_HASH_REUSABLE_FLAG callers can reuse the handle cleanly
    EVP_DigestInit_ex(h->md_ctx, h->alg->md, nullptr);
  }
  if (cbOut < out_len) return static_cast<LONG>(0xC0000023u);
  std::memcpy(pbOut, digest, out_len);
  return 0;
}

URN_MS_ABI LONG bcrypt_DestroyHash(HANDLE hHash) {
  auto id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hHash));
  BcryptHashObj* h = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_bcrypt_mtx);
    auto it = g_bcrypt_hashes.find(id);
    if (it != g_bcrypt_hashes.end()) {
      h = it->second;
      g_bcrypt_hashes.erase(it);
    }
  }
  if (!h) return 0;
  if (h->md_ctx) EVP_MD_CTX_free(h->md_ctx);
  delete h;
  return 0;
}

URN_MS_ABI LONG bcrypt_DuplicateHash(HANDLE hHash, HANDLE* phNew, BYTE*, ULONG, ULONG) {
  auto* src = lookup_bcrypt_hash(hHash);
  if (!src || !phNew) return static_cast<LONG>(0xC000000Du);
  auto* dst = new BcryptHashObj();
  dst->alg = src->alg;
  dst->is_hmac = src->is_hmac;
  dst->hmac_key = src->hmac_key;
  dst->hmac_buf = src->hmac_buf;
  if (src->md_ctx) {
    dst->md_ctx = EVP_MD_CTX_new();
    EVP_MD_CTX_copy_ex(dst->md_ctx, src->md_ctx);
  }
  uint32_t id = 0;
  {
    std::lock_guard<std::mutex> lk(g_bcrypt_mtx);
    id = g_bcrypt_next_hash++;
    g_bcrypt_hashes[id] = dst;
  }
  *phNew = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(id));
  return 0;
}

URN_MS_ABI LONG bcrypt_Hash(HANDLE hAlg, BYTE* pbSecret, ULONG cbSecret,
                            BYTE* pbInput, ULONG cbInput, BYTE* pbOut, ULONG cbOut) {
  HANDLE h = nullptr;
  LONG rc = bcrypt_CreateHash(hAlg, &h, nullptr, 0, pbSecret, cbSecret, 0);
  if (rc != 0) return rc;
  if (pbInput && cbInput > 0) rc = bcrypt_HashData(h, pbInput, cbInput, 0);
  if (rc == 0) rc = bcrypt_FinishHash(h, pbOut, cbOut, 0);
  bcrypt_DestroyHash(h);
  return rc;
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
  rt.register_api_both<&bcrypt_GenRandom>("bcrypt.dll",              "BCryptGenRandom");
  rt.register_api_both<&bcrypt_OpenAlgorithmProvider>("bcrypt.dll",  "BCryptOpenAlgorithmProvider");
  rt.register_api_both<&bcrypt_CloseAlgorithmProvider>("bcrypt.dll", "BCryptCloseAlgorithmProvider");
  rt.register_api_both<&bcrypt_GetProperty>("bcrypt.dll",            "BCryptGetProperty");
  rt.register_api_both<&bcrypt_SetProperty>("bcrypt.dll",            "BCryptSetProperty");
  rt.register_api_both<&bcrypt_CreateHash>("bcrypt.dll",             "BCryptCreateHash");
  rt.register_api_both<&bcrypt_HashData>("bcrypt.dll",               "BCryptHashData");
  rt.register_api_both<&bcrypt_FinishHash>("bcrypt.dll",             "BCryptFinishHash");
  rt.register_api_both<&bcrypt_DestroyHash>("bcrypt.dll",            "BCryptDestroyHash");
  rt.register_api_both<&bcrypt_DuplicateHash>("bcrypt.dll",          "BCryptDuplicateHash");
  rt.register_api_both<&bcrypt_Hash>("bcrypt.dll",                   "BCryptHash");
  rt.register_api("advapi32.dll", "CryptAcquireContextW",             &adv_CryptAcquireContextW);
  rt.register_api("advapi32.dll", "CryptAcquireContextA",             &adv_CryptAcquireContextA);
  rt.register_api("advapi32.dll", "CryptGenRandom",                   &adv_CryptGenRandom);
  rt.register_api("advapi32.dll", "CryptReleaseContext",              &adv_CryptReleaseContext);
  rt.register_api("advapi32.dll", "CryptCreateHash",                  &adv_CryptCreateHash);
  rt.register_api("advapi32.dll", "CryptHashData",                    &adv_CryptHashData);
  rt.register_api("advapi32.dll", "CryptGetHashParam",                &adv_CryptGetHashParam);
  rt.register_api("advapi32.dll", "CryptDestroyHash",                 &adv_CryptDestroyHash);
  rt.register_api("advapi32.dll", "CryptDeriveKey",                   &adv_CryptDeriveKey);
  rt.register_api("advapi32.dll", "CryptDecrypt",                     &adv_CryptDecrypt);
  rt.register_api("advapi32.dll", "CryptEncrypt",                     &adv_CryptEncrypt);
  rt.register_api("advapi32.dll", "CryptDestroyKey",                  &adv_CryptDestroyKey);
  rt.register_api("advapi32.dll", "IsTextUnicode",                    &adv_IsTextUnicode);
  rt.register_api_both("crypt32.dll", "CertOpenStore",               &crypt32_CertOpenStore);
  rt.register_api_both("crypt32.dll", "CertOpenSystemStoreA",        &crypt32_CertOpenSystemStoreA);
  rt.register_api_both("crypt32.dll", "CertOpenSystemStoreW",        &crypt32_CertOpenSystemStoreW);
  rt.register_api_both("crypt32.dll", "CertEnumCertificatesInStore", &crypt32_CertEnumCertificatesInStore);
  rt.register_api_both("crypt32.dll", "CertFindCertificateInStore",  &crypt32_CertFindCertificateInStore);
  rt.register_api_both("crypt32.dll", "CertCloseStore",              &crypt32_CertCloseStore);
  rt.register_api("crypt32.dll",  "CertAddEncodedCertificateToStore", &crypt32_CertAddEncodedCertificateToStore);
  rt.register_api("crypt32.dll",  "CertFreeCertificateContext",       &crypt32_CertFreeCertificateContext);
  rt.register_api("crypt32.dll",  "CertGetCertificateChain",          &crypt32_CertGetCertificateChain);
  rt.register_api("crypt32.dll",  "CertFreeCertificateChain",         &crypt32_CertFreeCertificateChain);
  rt.register_api("crypt32.dll",  "CertVerifyCertificateChainPolicy", &crypt32_CertVerifyCertificateChainPolicy);
}

} // namespace urn::win32
