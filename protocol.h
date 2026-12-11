#ifndef ZX_STORAGE_PROTOCOL_H
#define ZX_STORAGE_PROTOCOL_H

/* Protocol 2: magic, JSON header, LF, and an uninterpreted string body.
   The body extends to the end of the length-aware string service message. */
#define STORAGE_MAGIC "ZXStorage2\n"
#define STORAGE_DIGEST_LENGTH 64

#endif
