#ifndef ZX_STORAGE_WIRE_H
#define ZX_STORAGE_WIRE_H

#include "zx/heap.h"
#include "zx/json.h"

#include <string.h>

/* Protocol 2: magic, JSON header, LF, and an uninterpreted string body.
   The body extends to the end of the length-aware string service message. */
#define STORAGE_MAGIC "ZXStorage2\n"
#define STORAGE_DIGEST_LENGTH 64

static inline int storage_is_frame(ZxValue value) {
  if (value.type != ZX_STRING || value.heap->length < sizeof STORAGE_MAGIC - 1) {
    return 0;
  }
  for (size_t i = 0; i < sizeof STORAGE_MAGIC - 1; i++) {
    if (value.heap->text[i] != STORAGE_MAGIC[i]) {
      return 0;
    }
  }
  return 1;
}

static inline ZxValue storage_parse(ZxRuntime *r, ZxValue input, int framed,
                                    ZxValue *body) {
  *body = zx_void();
  if (input.type != ZX_STRING) {
    return zx_void();
  }
  if (!framed) {
    return zx_json_parse(r, input, 1);
  }
  size_t start = sizeof STORAGE_MAGIC - 1;
  const uint16_t *units = input.heap->text;
  for (size_t i = start; i < input.heap->length; i++) {
    if (units[i] == '\n') {
      ZxValue header = zx_string(r, units + start, i - start);
      ZxValue parsed = zx_json_parse(r, header, 1);
      *body = zx_string(r, units + i + 1, input.heap->length - i - 1);
      return parsed;
    }
  }
  return zx_void();
}

static inline ZxValue storage_encode(ZxRuntime *r, ZxValue header, int framed,
                                     ZxValue body) {
  ZxValue json = zx_json_stringify(r, header);
  if (!framed) {
    return json;
  }
  size_t prefix_length = sizeof STORAGE_MAGIC - 1;
  size_t header_length = json.heap->length;
  size_t body_length = body.type == ZX_STRING ? body.heap->length : 0;
  if (body_length > SIZE_MAX - prefix_length - header_length - 1) {
    return zx_void();
  }
  ZxValue frame =
      zx_heap_value(r, ZX_STRING, prefix_length + header_length + 1 + body_length);
  uint16_t *units = frame.heap->text;
  for (size_t i = 0; i < prefix_length; i++) {
    units[i] = STORAGE_MAGIC[i];
  }
  memcpy(units + prefix_length, json.heap->text, header_length * sizeof *units);
  units[prefix_length + header_length] = '\n';
  if (body_length) {
    memcpy(units + prefix_length + header_length + 1, body.heap->text,
           body_length * sizeof *units);
  }
  return frame;
}

static inline int storage_valid_digest(ZxValue value) {
  if (value.type != ZX_STRING || value.heap->length != STORAGE_DIGEST_LENGTH) {
    return 0;
  }
  for (size_t i = 0; i < STORAGE_DIGEST_LENGTH; i++) {
    uint16_t c = value.heap->text[i];
    if ((c < '0' || c > '9') && (c < 'a' || c > 'f')) {
      return 0;
    }
  }
  return 1;
}

#endif
