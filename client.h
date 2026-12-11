#ifndef ZX_STORAGE_CLIENT_H
#define ZX_STORAGE_CLIENT_H

#include <ziran_value.h>

enum { READ, WRITE, REMOVE, WRITE_IF, REMOVE_IF, READY, CHECK_FAILED, DISCARD };

static const char *const client_methods[] = {"read",     "write", "remove", "writeIf",
                                             "removeIf", "ready", "failed", "discard"};

static zx_value get(zx_value object, const char *name) {
  if (zxv_equal(object, zxv_null()) || zxv_is_array(object) ||
      !zxv_equal(zxv_typeof(object), zxv_string("object"))) {
    return zxv_undefined();
  }
  return zxv_get(object, zxv_string(name));
}

static void set(zx_value object, const char *name, zx_value value) {
  zxv_set(object, zxv_string(name), value);
}

static int is_true(zx_value value) {
  return zxv_equal(value, zxv_boolean(1));
}

static zx_value read_result(zx_value reply) {
  zx_value missing = get(reply, "missing");
  zx_value text = get(reply, "text");
  int ok = is_true(get(reply, "ok")) && zxv_is_string(text) &&
           (is_true(missing) || zxv_equal(missing, zxv_boolean(0)));
  zx_value result = zxv_object();
  set(result, "ok", zxv_boolean(ok));
  set(result, "missing", ok ? missing : zxv_boolean(0));
  set(result, "text", ok ? text : zxv_string(""));
  return result;
}

static zx_value make_client(zx_value (*method)(zx_value, zx_value), zx_value scope) {
  zx_value client = zxv_object();
  for (unsigned i = 0; i < sizeof client_methods / sizeof *client_methods; i++) {
    zx_value capture = zxv_object();
    set(capture, "scope", scope);
    set(capture, "method", zxv_number(i));
    set(client, client_methods[i], zxv_bind(method, capture));
  }
  return client;
}

#endif
