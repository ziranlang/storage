#ifndef ZX_STORAGE_WIRE_H
#define ZX_STORAGE_WIRE_H

#include "zx/heap.h"
#include "../json/host.h"

#include <stdlib.h>
#include <string.h>

#include "protocol.h"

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

/* Reads a request: a JSON document, or a frame whose JSON header line is
 * followed by the text body. A malformed request reads as an error. */
static inline ZiranJsonHostResult storage_parse(ZxRuntime *r, ZxValue input, int framed,
                                                ZxValue *body) {
  ZiranJsonHostResult missing = {zx_void(), "storage request", 0};
  *body = zx_void();
  if (input.type != ZX_STRING) {
    return missing;
  }
  if (!framed) {
    return ziran_json_host_read(r, input);
  }
  size_t start = sizeof STORAGE_MAGIC - 1;
  const uint16_t *units = input.heap->text;
  for (size_t i = start; i < input.heap->length; i++) {
    if (units[i] == '\n') {
      ZxValue header = zx_string(r, units + start, i - start);
      *body = zx_string(r, units + i + 1, input.heap->length - i - 1);
      return ziran_json_host_read(r, header);
    }
  }
  return missing;
}

/* The header of a framed reply: every member of REPLY but its text, which
 * travels as the frame body. */
static inline ZxValue storage_header(ZxRuntime *r, ZxValue reply) {
  size_t count = reply.heap->length, kept = 0;
  ZxValue *keys = malloc((count ? count : 1) * sizeof *keys);
  ZxValue *values = malloc((count ? count : 1) * sizeof *values);
  if (!keys || !values) {
    zx_error("storage: not enough memory for a reply header");
  }
  for (size_t i = 0; i < count; i++) {
    ZxValue key = reply.heap->keys[i];
    if (key.type == ZX_STRING && key.heap->length == 4 && key.heap->text[0] == 't' &&
        key.heap->text[1] == 'e' && key.heap->text[2] == 'x' &&
        key.heap->text[3] == 't') {
      continue;
    }
    keys[kept] = key;
    values[kept++] = reply.heap->items[i];
  }
  ZxValue header = zx_object(r, keys, values, kept);
  free(keys);
  free(values);
  return header;
}

static inline ZxValue storage_encode(ZxRuntime *r, ZxValue header, int framed,
                                     ZxValue body) {
  ZiranJsonHostResult written = ziran_json_host_write(r, header);
  if (written.error) {
    zx_error("storage JSON data: %s", written.error);
  }
  ZxValue json = written.value;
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
