// Host-only stand-in for the few PSA calls bond_sync_proto.h uses (tests/esphome/bond_sync_test.cpp), backed by
// OpenSSL's AES-256-GCM. On the device the real PSA API of ESP-IDF's mbedTLS
// 4.1 is used; the wire format (ciphertext followed by the 16-byte tag, 12-byte
// nonce, AAD) is the same, and the tests also cross-check it against Python's
// `cryptography` implementation.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <openssl/evp.h>

typedef int32_t psa_status_t;
typedef uint32_t psa_key_id_t;
typedef uint32_t psa_algorithm_t;
typedef struct { size_t bits; } psa_key_attributes_t;
#define PSA_SUCCESS ((psa_status_t) 0)
#define PSA_ERROR_INVALID_SIGNATURE ((psa_status_t) -149)
#define PSA_ERROR_GENERIC_ERROR ((psa_status_t) -132)
#define PSA_KEY_ATTRIBUTES_INIT {0}
#define PSA_KEY_TYPE_AES 0x2400
#define PSA_KEY_USAGE_ENCRYPT 1
#define PSA_KEY_USAGE_DECRYPT 2
#define PSA_ALG_GCM 0x05500100

inline psa_status_t psa_crypto_init() { return PSA_SUCCESS; }
inline void psa_set_key_type(psa_key_attributes_t *, int) {}
inline void psa_set_key_bits(psa_key_attributes_t *a, size_t b) { a->bits = b; }
inline void psa_set_key_usage_flags(psa_key_attributes_t *, int) {}
inline void psa_set_key_algorithm(psa_key_attributes_t *, psa_algorithm_t) {}
inline void psa_reset_key_attributes(psa_key_attributes_t *) {}

struct shim_keystore { uint8_t keys[16][32]; bool used[16]; };
inline shim_keystore &shim_ks() { static shim_keystore k{}; return k; }
inline psa_status_t psa_import_key(const psa_key_attributes_t *a, const uint8_t *key, size_t len, psa_key_id_t *id) {
  if (a->bits != 256 || len != 32) return PSA_ERROR_GENERIC_ERROR;
  for (uint32_t i = 0; i < 16; i++) if (!shim_ks().used[i]) { shim_ks().used[i] = true; std::memcpy(shim_ks().keys[i], key, 32); *id = i + 1; return PSA_SUCCESS; }
  return PSA_ERROR_GENERIC_ERROR;
}
inline psa_status_t psa_destroy_key(psa_key_id_t id) { shim_ks().used[id - 1] = false; return PSA_SUCCESS; }

inline psa_status_t psa_aead_encrypt(psa_key_id_t id, psa_algorithm_t, const uint8_t *nonce, size_t nlen, const uint8_t *aad, size_t alen,
                                     const uint8_t *in, size_t ilen, uint8_t *out, size_t ocap, size_t *olen) {
  if (ocap < ilen + 16) return PSA_ERROR_GENERIC_ERROR;
  EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new(); int l = 0, total = 0;
  EVP_EncryptInit_ex(c, EVP_aes_256_gcm(), nullptr, nullptr, nullptr);
  EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_IVLEN, (int) nlen, nullptr);
  EVP_EncryptInit_ex(c, nullptr, nullptr, shim_ks().keys[id - 1], nonce);
  EVP_EncryptUpdate(c, nullptr, &l, aad, (int) alen);
  EVP_EncryptUpdate(c, out, &l, in, (int) ilen); total = l;
  EVP_EncryptFinal_ex(c, out + total, &l); total += l;
  EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, 16, out + total);
  EVP_CIPHER_CTX_free(c); *olen = total + 16; return PSA_SUCCESS;
}
inline psa_status_t psa_aead_decrypt(psa_key_id_t id, psa_algorithm_t, const uint8_t *nonce, size_t nlen, const uint8_t *aad, size_t alen,
                                     const uint8_t *in, size_t ilen, uint8_t *out, size_t ocap, size_t *olen) {
  if (ilen < 16 || ocap < ilen - 16) return PSA_ERROR_GENERIC_ERROR;
  EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new(); int l = 0, total = 0;
  EVP_DecryptInit_ex(c, EVP_aes_256_gcm(), nullptr, nullptr, nullptr);
  EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_IVLEN, (int) nlen, nullptr);
  EVP_DecryptInit_ex(c, nullptr, nullptr, shim_ks().keys[id - 1], nonce);
  EVP_DecryptUpdate(c, nullptr, &l, aad, (int) alen);
  EVP_DecryptUpdate(c, out, &l, in, (int) (ilen - 16)); total = l;
  uint8_t tag[16]; std::memcpy(tag, in + ilen - 16, 16);
  EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_TAG, 16, tag);
  int ok = EVP_DecryptFinal_ex(c, out + total, &l);
  EVP_CIPHER_CTX_free(c);
  if (ok <= 0) return PSA_ERROR_INVALID_SIGNATURE;
  *olen = total + l; return PSA_SUCCESS;
}
