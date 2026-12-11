/* Storage compares the bytes kept by its host. This is the only client
 * primitive that depends on the provider's representation of a document. */
#include "digest.h"
#include "wire.h"
#include "zx/sha256.h"

#include <stdlib.h>

static ZxValue document_digest(ZxRuntime *r, ZxValue text) {
  char hex[STORAGE_DIGEST_LENGTH + 1];
#ifdef __EMSCRIPTEN__
  /* IndexedDB preserves each UTF-16 code unit, including unmatched surrogates. */
  zx_sha256_hex((const char *)text.heap->text, text.heap->length * sizeof(uint16_t),
                hex);
#else
  /* POSIX stores the same normalized UTF-8 bytes the legacy CAS compared. */
  size_t length;
  char *bytes = zx_to_utf8_bytes(r, text, &length);
  unsigned char digest[STORAGE_DIGEST_BYTES];
  unsigned int used = 0;
  int ok = EVP_Digest(bytes, length, digest, &used, EVP_sha256(), NULL);
  free(bytes);
  if (!ok || used != sizeof digest) {
    return zx_void();
  }
  storage_digest_hex(digest, hex);
#endif
  return zx_utf8(r, hex);
}

static ZxValue storage_digest(ZxRuntime *r, ZxValue self, const ZxValue *args,
                              size_t count) {
  (void)self;
  return count == 1 && args[0].type == ZX_STRING ? document_digest(r, args[0])
                                                 : zx_void();
}

void zx_storage_register(ZxRuntime *r, void *host) {
  (void)host;
  zx_register_native(r, "storage.digest", storage_digest);
}
