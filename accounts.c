#include "client.h"
#include "../../src/zx/sha256.h"

static zx_value account_method(zx_value capture, zx_value args) {
  zx_value scope = get(capture, "scope");
  zx_value prefix = get(scope, "prefix");
  int method = (int)zxv_as_number(get(capture, "method"));
  if (!zxv_is_string(prefix)) {
    if (method == READ) {
      return read_result(zxv_undefined());
    }
    return method >= READY ? zxv_boolean(method == CHECK_FAILED) : zxv_undefined();
  }
  zx_value callback = get(get(scope, "storage"), client_methods[method]);
  zx_value name = zxv_get(args, zxv_number(0));
  if (method == DISCARD) {
    zx_value scoped = zxv_is_string(name) ? zxv_concat(prefix, name) : prefix;
    return zxv_equal(callback, zxv_undefined()) ? zxv_boolean(0)
                                                : zxv_call1(callback, scoped);
  }
  if (method >= READY) {
    return zxv_call0(callback);
  }
  zx_value key = zxv_concat(prefix, zxv_to_string(name));
  zx_value second = zxv_get(args, zxv_number(1));
  if (method == WRITE_IF) {
    return zxv_call3(callback, key, second, zxv_get(args, zxv_number(2)));
  }
  if (method == WRITE || method == REMOVE_IF) {
    return zxv_call2(callback, key, second);
  }
  return zxv_call1(callback, key);
}

/* Persisted names hash the UTF-8 encoding of the exact JSON pair. */
static zx_value account_prefix(zx_value scope, zx_value encode_utf8) {
  zx_value owner = get(scope, "owner");
  zx_value node = get(scope, "node");
  if (!zxv_is_string(owner) || !zxv_length(owner) || !zxv_is_string(node) ||
      !zxv_length(node)) {
    return zxv_undefined();
  }
  zx_value pair = zxv_array();
  zxv_set(pair, zxv_number(0), owner);
  zxv_set(pair, zxv_number(1), node);
  zx_value bytes = zxv_call1(encode_utf8, zxv_json_stringify(pair));
  ZxSha256 hash = zx_sha256_begin();
  unsigned char chunk[64];
  size_t length = (size_t)zxv_length(bytes);
  for (size_t at = 0; at < length;) {
    size_t count = 0;
    while (count < sizeof chunk && at < length) {
      chunk[count++] = (unsigned char)zxv_as_number(zxv_get(bytes, zxv_number(at++)));
    }
    zx_sha256_update(&hash, chunk, count);
  }
  char hex[65];
  zx_sha256_finish(hash, hex);
  return zxv_concat(zxv_concat(zxv_string("account-"), zxv_string(hex)), zxv_char('-'));
}

zx_value zx_storage_account(zx_value storage, zx_value identity, zx_value encode_utf8) {
  zx_value scope = zxv_object();
  set(scope, "storage", storage);
  set(scope, "prefix", account_prefix(identity, encode_utf8));
  return make_client(account_method, scope);
}
