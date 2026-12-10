#ifndef ZX_STORAGE_DIGEST_H
#define ZX_STORAGE_DIGEST_H

#define STORAGE_DIGEST_BYTES 32

#ifndef __EMSCRIPTEN__
#include <openssl/evp.h>

static inline void storage_digest_hex(const unsigned char *bytes, char *hex) {
  const char digits[] = "0123456789abcdef";
  for (size_t i = 0; i < STORAGE_DIGEST_BYTES; i++) {
    hex[i * 2] = digits[bytes[i] >> 4];
    hex[i * 2 + 1] = digits[bytes[i] & 0x0f];
  }
  hex[STORAGE_DIGEST_BYTES * 2] = '\0';
}
#endif

#endif
