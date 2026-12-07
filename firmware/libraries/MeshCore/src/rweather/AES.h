// HaLowRouter shim, not rweather's AES.h: the AES128 class MeshCore's Utils.cpp uses (setKey,
// encryptBlock, decryptBlock), on mbedtls (ESP32-S3 AES accelerator). rweather's ESP32 AES backend
// needs the ESP-IDF 4 hwcrypto API, which ESP-IDF 5 removed.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <mbedtls/aes.h>

class AES128 {
public:
  AES128() { mbedtls_aes_init(&enc_); mbedtls_aes_init(&dec_); }
  ~AES128() { mbedtls_aes_free(&enc_); mbedtls_aes_free(&dec_); }
  AES128(const AES128 &) = delete;
  AES128 &operator=(const AES128 &) = delete;
  bool setKey(const uint8_t *key, size_t len) {
    if (len != 16) return false;
    return mbedtls_aes_setkey_enc(&enc_, key, 128) == 0 && mbedtls_aes_setkey_dec(&dec_, key, 128) == 0;
  }
  void encryptBlock(uint8_t *output, const uint8_t *input) { mbedtls_aes_crypt_ecb(&enc_, MBEDTLS_AES_ENCRYPT, input, output); }
  void decryptBlock(uint8_t *output, const uint8_t *input) { mbedtls_aes_crypt_ecb(&dec_, MBEDTLS_AES_DECRYPT, input, output); }

private:
  mbedtls_aes_context enc_, dec_;
};
