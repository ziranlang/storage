#include "zx/heap.h"
#include "zx/json.h"
#include "zx/sha256.h"

#include <stdlib.h>

#define FIELD_COUNT(values) (sizeof(values) / sizeof((values)[0]))

typedef enum { PENDING, DONE, FAILED, CONFLICT } WriteStatus;

static ZxValue get(ZxRuntime *r, ZxValue object, const char *name) {
  return object.type == ZX_OBJECT || object.type == ZX_TABLE
             ? zx_get(r, object, zx_utf8(r, name))
             : zx_void();
}

static void set(ZxRuntime *r, ZxValue object, const char *name, ZxValue value) {
  zx_set(r, object, zx_utf8(r, name), value);
}

static int is_true(ZxValue value) {
  return value.type == ZX_BOOLEAN && value.number != 0;
}

static ZxValue object(ZxRuntime *r, const char *const *names, const ZxValue *values,
                      size_t count) {
  ZxValue record = zx_object(r, NULL, NULL, 0);
  for (size_t i = 0; i < count; i++) {
    set(r, record, names[i], values[i]);
  }
  return record;
}

static ZxValue invoke(ZxRuntime *r, ZxValue transport, ZxValue message) {
  ZxValue reply = zx_call(r, transport, &message, 1);
  if (reply.type == ZX_VOID) {
    return zx_void();
  }
  ZxValue parsed = zx_json_parse(r, reply, 1);
  return is_true(get(r, parsed, "ok")) ? get(r, parsed, "value") : zx_void();
}

static ZxValue read_result(ZxRuntime *r, ZxValue reply) {
  ZxValue missing = get(r, reply, "missing");
  ZxValue text = get(r, reply, "text");
  int ok = is_true(get(r, reply, "ok")) && missing.type == ZX_BOOLEAN &&
           text.type == ZX_STRING;
  const char *names[] = {"ok", "missing", "text"};
  const ZxValue values[] = {zx_boolean(ok), ok ? missing : zx_boolean(0),
                            ok ? text : zx_utf8(r, "")};
  return object(r, names, values, FIELD_COUNT(names));
}

static void settle(ZxRuntime *r, ZxValue state, WriteStatus status) {
  set(r, state, "status", zx_number(status));
  set(r, state, "id", zx_void());
  set(r, state, "request", zx_void());
  set(r, state, "transport", zx_void());
}

static void accept(ZxRuntime *r, ZxValue state, ZxValue reply, int compare) {
  if (compare && is_true(get(r, reply, "conflict"))) {
    settle(r, state, CONFLICT);
    return;
  }
  ZxValue id = get(r, reply, "id");
  if (id.type == ZX_STRING) {
    set(r, state, "id", id);
    set(r, state, "request", zx_void());
    return;
  }
  settle(r, state, DONE);
}

static WriteStatus poll_ticket(ZxRuntime *r, ZxValue state) {
  WriteStatus status = (WriteStatus)get(r, state, "status").number;
  if (status != PENDING) {
    return status;
  }
  const char *names[] = {"op", "id"};
  const ZxValue values[] = {zx_utf8(r, "status"), get(r, state, "id")};
  ZxValue message = zx_json_stringify(r, object(r, names, values, FIELD_COUNT(names)));
  ZxValue reply = invoke(r, get(r, state, "transport"), message);
  if (is_true(get(r, reply, "ok"))) {
    ZxValue word = get(r, reply, "state");
    if (zx_truth(zx_binary(r, 6, word, zx_utf8(r, "done")))) {
      status = DONE;
    } else if (zx_truth(zx_binary(r, 6, word, zx_utf8(r, "failed")))) {
      status = FAILED;
    } else if (zx_truth(zx_binary(r, 6, word, zx_utf8(r, "conflict")))) {
      status = CONFLICT;
    }
  } else if (!is_true(get(r, reply, "pending"))) {
    status = FAILED;
  }
  if (status != PENDING) {
    settle(r, state, status);
  }
  return status;
}

static WriteStatus poll_write(ZxRuntime *r, ZxValue state) {
  if (!is_true(get(r, state, "retry"))) {
    return poll_ticket(r, state);
  }
  ZxValue request = get(r, state, "request");
  if (request.type == ZX_STRING) {
    ZxValue reply = invoke(r, get(r, state, "transport"), request);
    if (is_true(get(r, reply, "ok"))) {
      accept(r, state, reply, 1);
    } else if (!is_true(get(r, reply, "pending"))) {
      settle(r, state, FAILED);
    } else {
      return PENDING;
    }
  }
  /* After retrying submission, the original client checks done, conflict and
     failed in order. Each check may observe a later broker reply. */
  if (poll_ticket(r, state) == DONE) {
    return DONE;
  }
  if (poll_ticket(r, state) == CONFLICT) {
    return CONFLICT;
  }
  return poll_ticket(r, state) == FAILED ? FAILED : PENDING;
}

static ZxValue write_status(ZxRuntime *r, ZxValue self, const ZxValue *args,
                            size_t count) {
  (void)args;
  (void)count;
  ZxValue *captures = self.heap->items;
  return zx_boolean(poll_write(r, captures[0]) == (WriteStatus)captures[1].number);
}

static ZxValue write_handle(ZxRuntime *r, ZxValue state) {
  const char *names[] = {"done", "failed", "conflict"};
  const WriteStatus statuses[] = {DONE, FAILED, CONFLICT};
  ZxValue values[FIELD_COUNT(names)];
  for (size_t i = 0; i < FIELD_COUNT(names); i++) {
    ZxValue captures[] = {state, zx_number(statuses[i])};
    values[i] = zx_native_closure(r, write_status, captures, FIELD_COUNT(captures));
  }
  return object(r, names, values, FIELD_COUNT(names));
}

static ZxValue version(ZxRuntime *r, ZxValue expected) {
  ZxValue missing = get(r, expected, "missing");
  ZxValue text = zx_lua_text(r, get(r, expected, "text"));
  if (is_true(missing) && text.type == ZX_VOID) {
    return object(r, (const char *[]){"missing"}, &missing, 1);
  }
  if (missing.type == ZX_VOID && text.type == ZX_STRING) {
    return object(r, (const char *[]){"text"}, &text, 1);
  }
  return zx_void();
}

enum { READ, WRITE, REMOVE, WRITE_IF, REMOVE_IF, READY, CHECK_FAILED };

static const char *const client_methods[] = {"read",     "write", "remove", "writeIf",
                                             "removeIf", "ready", "failed"};
static const char *const operations[] = {"read",      "write", "remove", "casWrite",
                                         "casRemove", "ready", "ready"};

static ZxValue send_change(ZxRuntime *r, ZxValue transport, ZxValue message,
                           int compare) {
  ZxRoots root = {r->roots, &message, 1};
  r->roots = &root;
  ZxValue reply = invoke(r, transport, message);
  int accepted = is_true(get(r, reply, "ok"));
  ZxValue ok = get(r, reply, "ok");
  int retry = ok.type == ZX_BOOLEAN && !ok.number && is_true(get(r, reply, "pending"));
  if (!accepted && !retry) {
    r->roots = root.parent;
    return zx_void();
  }
  const char *names[] = {"transport", "status", "retry", "request"};
  const ZxValue values[] = {transport, zx_number(PENDING), zx_boolean(retry),
                            retry ? message : zx_void()};
  ZxValue state = object(r, names, values, FIELD_COUNT(names));
  if (accepted) {
    accept(r, state, reply, compare);
  }
  r->roots = root.parent;
  return write_handle(r, state);
}

static ZxValue client_method(ZxRuntime *r, ZxValue self, const ZxValue *args,
                             size_t count) {
  ZxValue *captures = self.heap->items;
  ZxValue transport = captures[1];
  int method = (int)captures[2].number;
  const char *names[] = {"op", "namespace", "name", "text", "expected"};
  ZxValue values[] = {zx_utf8(r, operations[method]), captures[0],
                      count ? zx_lua_text(r, args[0]) : zx_void()};
  ZxValue request = object(r, names, values, method >= READY ? 1 : FIELD_COUNT(values));
  int has_text = method == WRITE || method == WRITE_IF;
  int compare = method == WRITE_IF || method == REMOVE_IF;
  if (has_text) {
    set(r, request, "text", count > 1 ? zx_lua_text(r, args[1]) : zx_void());
  }
  if (compare) {
    size_t index = has_text ? 2 : 1;
    ZxValue expected = version(r, count > index ? args[index] : zx_void());
    if (expected.type == ZX_VOID) {
      return zx_void();
    }
    set(r, request, "expected", expected);
  }
  ZxValue message = zx_json_stringify(r, request);
  if (method == READ || method >= READY) {
    ZxValue reply = invoke(r, transport, message);
    int ok = is_true(get(r, reply, "ok"));
    if (method == READ) {
      return read_result(r, reply);
    }
    return zx_boolean(method == READY ? ok && is_true(get(r, reply, "ready")) : !ok);
  }
  return send_change(r, transport, message, compare);
}

static ZxValue account_method(ZxRuntime *r, ZxValue self, const ZxValue *args,
                              size_t count) {
  ZxValue *captures = self.heap->items;
  ZxValue prefix = captures[0];
  int method = (int)captures[2].number;
  if (prefix.type == ZX_VOID) {
    if (method == READ) {
      return read_result(r, zx_void());
    }
    return method >= READY ? zx_boolean(method == CHECK_FAILED) : zx_void();
  }
  ZxValue callback = get(r, captures[1], client_methods[method]);
  if (method >= READY) {
    return zx_call(r, callback, NULL, 0);
  }
  ZxValue inputs[3] = {
      zx_binary(r, 0, prefix, count ? zx_lua_text(r, args[0]) : zx_void()),
      count > 1 ? args[1] : zx_void(), count > 2 ? args[2] : zx_void()};
  size_t arity = method == WRITE_IF                       ? 3
                 : method == WRITE || method == REMOVE_IF ? 2
                                                          : 1;
  return zx_call(r, callback, inputs, arity);
}

static ZxValue make_client(ZxRuntime *r, ZxNative method, ZxValue first,
                           ZxValue second) {
  ZxValue values[FIELD_COUNT(client_methods)];
  for (size_t i = 0; i < FIELD_COUNT(client_methods); i++) {
    const ZxValue captures[] = {first, second, zx_number(i)};
    values[i] = zx_native_closure(r, method, captures, FIELD_COUNT(captures));
  }
  return object(r, client_methods, values, FIELD_COUNT(client_methods));
}

static ZxValue document_client(ZxRuntime *r, ZxValue self, const ZxValue *args,
                               size_t count) {
  (void)self;
  return make_client(r, client_method, count ? zx_lua_text(r, args[0]) : zx_void(),
                     count > 1 ? args[1] : zx_void());
}

static ZxValue account_documents(ZxRuntime *r, ZxValue self, const ZxValue *args,
                                 size_t count) {
  (void)self;
  ZxValue scope = count > 1 ? args[1] : zx_void();
  ZxValue prefix = zx_void();
  const ZxValue identity[] = {zx_lua_text(r, get(r, scope, "owner")),
                              zx_lua_text(r, get(r, scope, "node"))};
  if (identity[0].type == ZX_STRING && identity[0].heap->length &&
      identity[1].type == ZX_STRING && identity[1].heap->length) {
    ZxValue json = zx_json_stringify(r, zx_array(r, identity, FIELD_COUNT(identity)));
    size_t length;
    char *bytes = zx_to_utf8_bytes(r, json, &length);
    char key[sizeof("account-") - 1 + 64 + 1 + 1] = "account-";
    zx_sha256_hex(bytes, length, key + sizeof("account-") - 1);
    free(bytes);
    key[sizeof(key) - 2] = '-';
    prefix = zx_utf8(r, key);
  }
  return make_client(r, account_method, prefix, count ? args[0] : zx_void());
}

void zx_storage_register(ZxRuntime *r, void *host) {
  (void)host;
  zx_register_native(r, "storage.documentClient", document_client);
  zx_register_native(r, "storage.accountDocuments", account_documents);
}
