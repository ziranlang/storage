#include "client.h"
#include "protocol.h"

typedef enum { PENDING, DONE, FAILED, CONFLICT } WriteStatus;

static zx_value encode(zx_value header, int framed, zx_value body) {
  zx_value json = zxv_json_stringify(header);
  if (!framed) {
    return json;
  }
  zx_value frame =
      zxv_concat(zxv_concat(zxv_string(STORAGE_MAGIC), json), zxv_char('\n'));
  return zxv_is_string(body) ? zxv_concat(frame, body) : frame;
}

/* Questions without a document go to the provider as values. The reply is
   undefined when it has no answer, or when its host predates the question. */
static zx_value ask(zx_value scope, zx_value request) {
  if (zxv_equal(get(scope, "digest"), zxv_undefined())) {
    return zxv_undefined();
  }
  zx_value reply = zxv_call1(zxv_value_service("storage"), request);
  return is_true(get(reply, "ok")) ? reply : zxv_undefined();
}

static zx_value invoke(zx_value transport, zx_value message, int framed) {
  zx_value reply = zxv_call1(transport, message);
  if (!zxv_is_string(reply)) {
    return zxv_undefined();
  }
  zx_value header = reply, body = zxv_undefined();
  if (framed) {
    const unsigned start = sizeof STORAGE_MAGIC - 1;
    zx_value magic = zxv_method2(reply, "slice", zxv_number(0), zxv_number(start));
    if (!zxv_equal(magic, zxv_string(STORAGE_MAGIC))) {
      return zxv_undefined();
    }
    double end =
        zxv_as_number(zxv_method2(reply, "indexOf", zxv_char('\n'), zxv_number(start)));
    if (end < start) {
      return zxv_undefined();
    }
    header = zxv_method2(reply, "slice", zxv_number(start), zxv_number(end));
    body = zxv_method1(reply, "slice", zxv_number(end + 1));
  }
  zx_value parsed = zxv_json_parse_safe(header);
  if (!is_true(get(parsed, "ok"))) {
    return zxv_undefined();
  }
  zx_value value = get(parsed, "value");
  if (framed) {
    zx_value missing = get(value, "missing");
    if (is_true(get(value, "ok")) &&
        (is_true(missing) || zxv_equal(missing, zxv_boolean(0)))) {
      if (!zxv_equal(get(value, "text"), zxv_undefined()) ||
          (is_true(missing) && zxv_length(body))) {
        return zxv_undefined();
      }
      set(value, "text", body);
    } else if (zxv_length(body)) {
      return zxv_undefined();
    }
  }
  return value;
}

static void settle(zx_value state, WriteStatus status) {
  set(state, "status", zxv_number(status));
  set(state, "id", zxv_undefined());
  set(state, "request", zxv_undefined());
  set(state, "transport", zxv_undefined());
}

static void accept(zx_value state, zx_value reply, int compare) {
  if (compare && is_true(get(reply, "conflict"))) {
    settle(state, CONFLICT);
    return;
  }
  zx_value id = get(reply, "id");
  if (zxv_is_string(id)) {
    set(state, "id", id);
    set(state, "request", zxv_undefined());
    return;
  }
  settle(state, DONE);
}

static WriteStatus poll_ticket(zx_value state) {
  WriteStatus status = (WriteStatus)zxv_as_number(get(state, "status"));
  if (status != PENDING) {
    return status;
  }
  zx_value request = zxv_object();
  set(request, "op", zxv_string("status"));
  set(request, "id", get(state, "id"));
  int framed = is_true(get(state, "framed"));
  zx_value message = encode(request, framed, zxv_undefined());
  zx_value reply = invoke(get(state, "transport"), message, framed);
  if (is_true(get(reply, "ok"))) {
    zx_value word = get(reply, "state");
    if (zxv_equal(word, zxv_string("done"))) {
      set(state, "digest", get(reply, "digest"));
      status = DONE;
    } else if (zxv_equal(word, zxv_string("failed"))) {
      status = FAILED;
    } else if (zxv_equal(word, zxv_string("conflict"))) {
      status = CONFLICT;
    }
  } else if (!is_true(get(reply, "pending"))) {
    status = FAILED;
  }
  if (status != PENDING) {
    settle(state, status);
  }
  return status;
}

static WriteStatus poll_write(zx_value state) {
  if (!is_true(get(state, "retry"))) {
    return poll_ticket(state);
  }
  zx_value request = get(state, "request");
  if (zxv_is_string(request)) {
    zx_value reply =
        invoke(get(state, "transport"), request, is_true(get(state, "framed")));
    if (is_true(get(reply, "ok"))) {
      accept(state, reply, 1);
    } else if (!is_true(get(reply, "pending"))) {
      settle(state, FAILED);
    } else {
      return PENDING;
    }
  }
  /* After retrying submission, the original client checks done, conflict and
     failed in order. Each check may observe a later broker reply. */
  if (poll_ticket(state) == DONE) {
    return DONE;
  }
  if (poll_ticket(state) == CONFLICT) {
    return CONFLICT;
  }
  return poll_ticket(state) == FAILED ? FAILED : PENDING;
}

static zx_value write_status(zx_value capture, zx_value args) {
  (void)args;
  WriteStatus wanted = (WriteStatus)zxv_as_number(get(capture, "wanted"));
  return zxv_boolean(poll_write(get(capture, "state")) == wanted);
}

static zx_value saved_digest(zx_value state, zx_value args) {
  (void)args;
  return get(state, "digest");
}

static zx_value write_handle(zx_value state) {
  static const char *const names[] = {"done", "failed", "conflict"};
  zx_value handle = zxv_object();
  for (int status = DONE; status <= CONFLICT; status++) {
    zx_value capture = zxv_object();
    set(capture, "state", state);
    set(capture, "wanted", zxv_number(status));
    set(handle, names[status - DONE], zxv_bind(write_status, capture));
  }
  set(handle, "digest", zxv_bind(saved_digest, state));
  return handle;
}

/* Framed providers compare digests. Reuse the last exact expectation on a
   retry, including a retry after a transport failure. */
static zx_value remembered_digest(zx_value scope, zx_value text) {
  zx_value cache = get(scope, "digestCache");
  zx_value known = get(cache, "text");
  if (!zxv_equal(known, zxv_undefined()) && zxv_equal(known, text)) {
    zx_value hash = get(cache, "hash");
    if (zxv_is_string(hash) && zxv_length(hash) == STORAGE_DIGEST_LENGTH) {
      return hash;
    }
  }
  zx_value hash = zxv_call1(get(scope, "digest"), text);
  if (!zxv_is_string(hash) || zxv_length(hash) != STORAGE_DIGEST_LENGTH) {
    return zxv_undefined();
  }
  cache = zxv_object();
  set(cache, "text", text);
  set(cache, "hash", hash);
  set(scope, "digestCache", cache);
  return hash;
}

static zx_value version(zx_value expected, zx_value scope, int use_digest) {
  zx_value missing = get(expected, "missing");
  zx_value text = get(expected, "text");
  zx_value result = zxv_object();
  if (is_true(missing) && zxv_equal(text, zxv_undefined())) {
    set(result, "missing", missing);
  } else if (zxv_equal(missing, zxv_undefined()) && zxv_is_string(text)) {
    if (!use_digest) {
      set(result, "text", text);
      if (is_true(get(expected, "journal"))) {
        set(result, "journal", zxv_boolean(1));
      }
    } else {
      zx_value hash = remembered_digest(scope, text);
      if (zxv_equal(hash, zxv_undefined())) {
        return zxv_undefined();
      }
      set(result, "sha256", hash);
    }
  } else {
    return zxv_undefined();
  }
  return result;
}

static zx_value send_change(zx_value transport, zx_value message, int compare,
                            int framed) {
  zx_value reply = invoke(transport, message, framed);
  zx_value ok = get(reply, "ok");
  int retry = zxv_equal(ok, zxv_boolean(0)) && is_true(get(reply, "pending"));
  if (!is_true(ok) && !retry) {
    return zxv_undefined();
  }
  zx_value state = zxv_object();
  set(state, "transport", transport);
  set(state, "status", zxv_number(PENDING));
  set(state, "framed", zxv_boolean(framed));
  set(state, "retry", zxv_boolean(retry));
  if (retry) {
    set(state, "request", message);
  } else {
    accept(state, reply, compare);
  }
  return write_handle(state);
}

static zx_value value_write(zx_value scope, zx_value reply, int compare) {
  if (!is_true(get(reply, "ok"))) {
    return zxv_undefined();
  }
  zx_value state = zxv_object();
  set(state, "transport", get(scope, "transport"));
  set(state, "status", zxv_number(PENDING));
  set(state, "framed", zxv_boolean(!zxv_equal(get(scope, "digest"), zxv_undefined())));
  set(state, "retry", zxv_boolean(0));
  accept(state, reply, compare);
  return write_handle(state);
}

/* Query the transport before any mutation. Never resend a rejected write on
   another transport. Web stores keep their framed open/retry protocol. */
static int direct_documents(zx_value scope) {
  zx_value direct = get(scope, "directDocuments");
  if (zxv_equal(direct, zxv_undefined())) {
    zx_value request = zxv_object();
    set(request, "op", zxv_string("ready"));
    zx_value reply = ask(scope, request);
    direct = zxv_boolean(is_true(get(reply, "directDocuments")));
    set(scope, "directDocuments", direct);
    set(scope, "directCompare", zxv_boolean(is_true(get(reply, "directCompare"))));
  }
  return is_true(direct);
}

/* A read-bound checkpoint can only replace its source. The host fills the
 * 64-byte digest field in the new document before committing the edit. */
static zx_value commit_range(zx_value capture, zx_value args) {
  zx_value scope = get(capture, "scope"), request = zxv_object(),
           expected = zxv_object();
  set(request, "namespace", get(scope, "namespace"));
  set(request, "name", get(capture, "name"));
  set(request, "op", zxv_string("casWrite"));
  set(request, "text", zxv_get(args, zxv_number(0)));
  set(expected, "text", zxv_string(""));
  set(expected, "checkpoint", get(capture, "token"));
  set(expected, "offset", zxv_get(args, zxv_number(1)));
  set(request, "expected", expected);
  return value_write(scope, ask(scope, request), 1);
}

static int text_boundary(zx_value source, double at) {
  if (at != (unsigned)at) {
    return 0;
  }
  if (at == 0 || at == zxv_length(source)) {
    return 1;
  }
  double unit = zxv_char_code(source, at);
  return unit < 0xdc00 || unit > 0xdfff;
}

static zx_value prepare_range(zx_value capture, zx_value args) {
  zx_value scope = get(capture, "scope"), request = zxv_object(),
           spec = zxv_get(args, zxv_number(0));
  zx_value source = get(capture, "source"), start = get(spec, "start"),
           end = get(spec, "end");
  if (!zxv_equal(zxv_typeof(start), zxv_string("number")) ||
      !zxv_equal(zxv_typeof(end), zxv_string("number")) ||
      !(zxv_as_number(start) >= 0 && zxv_as_number(start) <= zxv_as_number(end) &&
        zxv_as_number(end) <= zxv_length(source)) ||
      !text_boundary(source, zxv_as_number(start)) ||
      !text_boundary(source, zxv_as_number(end))) {
    return zxv_undefined();
  }
  set(request, "namespace", get(scope, "namespace"));
  set(request, "name", get(capture, "name"));
  set(request, "op", zxv_string("prepareRange"));
  set(request, "revision", get(capture, "revision"));
  set(request, "lead", zxv_method2(source, "slice", zxv_number(0), start));
  set(request, "tail", zxv_method1(source, "slice", end));
  set(request, "suffix", get(spec, "suffix"));
  set(request, "prefix", get(spec, "prefix"));
  set(request, "ending", get(spec, "ending"));
  zx_value reply = ask(scope, request), id = get(reply, "id");
  if (!zxv_is_string(id)) {
    return zxv_undefined();
  }
  zx_value commit = zxv_object();
  set(commit, "scope", scope);
  set(commit, "name", get(capture, "name"));
  set(commit, "token", zxv_method1(id, "slice", zxv_number(1)));
  return zxv_bind(commit_range, commit);
}

static zx_value client_method(zx_value capture, zx_value args) {
  static const char *const operations[] = {"read",      "write", "remove", "casWrite",
                                           "casRemove", "ready", "ready",  "discard"};
  zx_value scope = get(capture, "scope");
  zx_value transport = get(scope, "transport");
  zx_value digest = get(scope, "digest");
  int framed = !zxv_equal(digest, zxv_undefined());
  int method = (int)zxv_as_number(get(capture, "method"));
  zx_value request = zxv_object();
  set(request, "op", zxv_string(operations[method]));
  if (method < READY || method == DISCARD) {
    set(request, "namespace", get(scope, "namespace"));
    set(request, method == DISCARD ? "prefix" : "name", zxv_get(args, zxv_number(0)));
  }
  int has_text = method == WRITE || method == WRITE_IF;
  int compare = method == WRITE_IF || method == REMOVE_IF;
  int direct = framed && (has_text || method == READ) && direct_documents(scope);
  /* The native worker can compare exact bytes under the same lock as the
     replacement. Older hosts and framed transports still expect a digest. */
  int plain = direct && method == WRITE_IF && is_true(get(scope, "directCompare"));
  zx_value text = zxv_undefined();
  if (has_text) {
    text = zxv_get(args, zxv_number(1));
    if (framed && !zxv_is_string(text)) {
      return zxv_undefined();
    }
    if (!framed || plain) {
      set(request, "text", text);
    }
  }
  if (compare) {
    zx_value expected =
        version(zxv_get(args, zxv_number(has_text ? 2 : 1)), scope, framed && !plain);
    if (zxv_equal(expected, zxv_undefined())) {
      return zxv_undefined();
    }
    set(request, "expected", expected);
  }
  if (method == READY || method == CHECK_FAILED) {
    zx_value known = ask(scope, request);
    if (!zxv_equal(known, zxv_undefined())) {
      return zxv_boolean(method == READY && is_true(get(known, "ready")));
    }
  }
  if (direct) {
    if (has_text && !plain) {
      set(request, "body", text);
    }
    zx_value reply = zxv_call1(zxv_value_service("storage"), request);
    if (has_text) {
      return value_write(scope, reply, compare);
    }
    zx_value result = read_result(reply);
    if (zxv_is_string(get(reply, "revision"))) {
      zx_value snapshot = zxv_object();
      set(snapshot, "scope", scope);
      set(snapshot, "name", get(request, "name"));
      set(snapshot, "revision", get(reply, "revision"));
      set(snapshot, "source", get(result, "text"));
      set(result, "checkpoint", zxv_bind(prepare_range, snapshot));
    }
    return result;
  }
  zx_value message = encode(request, framed, text);
  if (method == READ || method >= READY) {
    zx_value reply = invoke(transport, message, framed);
    int ok = is_true(get(reply, "ok"));
    if (method == READ) {
      return read_result(reply);
    }
    if (method == DISCARD) {
      return zxv_boolean(ok);
    }
    return zxv_boolean(method == READY ? ok && is_true(get(reply, "ready")) : !ok);
  }
  return send_change(transport, message, compare, framed);
}

static zx_value storage_scope(zx_value name, zx_value transport, zx_value digest) {
  zx_value scope = zxv_object();
  set(scope, "namespace", name);
  set(scope, "transport", transport);
  set(scope, "digest", digest);
  return scope;
}

/* One text for the state of several documents, without reading them. */
static zx_value documents_version(zx_value scope, zx_value args) {
  zx_value digest = get(scope, "digest");
  int framed = !zxv_equal(digest, zxv_undefined());
  zx_value request = zxv_object();
  set(request, "op", zxv_string("version"));
  set(request, "namespace", get(scope, "namespace"));
  set(request, "names", zxv_get(args, zxv_number(0)));
  zx_value reply = ask(scope, request);
  if (zxv_equal(reply, zxv_undefined())) {
    reply = invoke(get(scope, "transport"), encode(request, framed, zxv_undefined()),
                   framed);
  }
  zx_value id = get(reply, "id");
  return is_true(get(reply, "ok")) && zxv_is_string(id) ? id : zxv_undefined();
}

/* A count that grows after a document of the namespace changed. */
static zx_value documents_changes(zx_value scope, zx_value args) {
  (void)args;
  zx_value request = zxv_object();
  set(request, "op", zxv_string("changes"));
  set(request, "namespace", get(scope, "namespace"));
  return get(ask(scope, request), "count");
}

static zx_value read_bytes(zx_value scope, zx_value args) {
  zx_value request = zxv_object();
  set(request, "op", zxv_string("readBytes"));
  set(request, "namespace", get(scope, "namespace"));
  set(request, "name", zxv_get(args, zxv_number(0)));
  zx_value reply = zxv_call1(zxv_value_service("storage"), request);
  zx_value missing = get(reply, "missing");
  zx_value bytes = get(reply, "bytes");
  int ok = is_true(get(reply, "ok")) &&
           (is_true(missing) || zxv_equal(missing, zxv_boolean(0))) &&
           (zxv_is_array(bytes) || zxv_equal(bytes, zxv_undefined()));
  zx_value result = zxv_object();
  set(result, "ok", zxv_boolean(ok));
  set(result, "missing", ok ? missing : zxv_boolean(0));
  set(result, "bytes", ok ? bytes : zxv_undefined());
  return result;
}

static zx_value write_bytes(zx_value scope, zx_value args) {
  zx_value bytes = zxv_get(args, zxv_number(1));
  if (!zxv_is_array(bytes)) {
    return zxv_undefined();
  }
  zx_value request = zxv_object();
  set(request, "op", zxv_string("writeBytes"));
  set(request, "namespace", get(scope, "namespace"));
  set(request, "name", zxv_get(args, zxv_number(0)));
  set(request, "bytes", bytes);
  zx_value reply = zxv_call1(zxv_value_service("storage"), request);
  return value_write(scope, reply, 0);
}

zx_value zx_storage_local(zx_value name, zx_value transport, zx_value digest) {
  zx_value scope = storage_scope(name, transport, digest);
  zx_value client = make_client(client_method, scope);
  set(client, "version", zxv_bind(documents_version, scope));
  set(client, "changes", zxv_bind(documents_changes, scope));
  set(client, "readBytes", zxv_bind(read_bytes, scope));
  set(client, "writeBytes", zxv_bind(write_bytes, scope));
  return client;
}

zx_value zx_storage_client(zx_value name, zx_value transport) {
  return make_client(client_method, storage_scope(name, transport, zxv_undefined()));
}
