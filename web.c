#include "../bytes/ziran_bytes.h"
#include "platform/web/service.h"
#include "zx/runtime.h"
#include "zx/sha256.h"

#include <emscripten.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { OPENING, READY, FAILED };

enum { PENDING, DONE, FAILED_FLIGHT, CONFLICT };

enum { EXPECT_MISSING, EXPECT_TEXT, EXPECT_SHA256 };

enum { VERDICT_ABORT, VERDICT_CONFLICT, VERDICT_APPLY };

enum { SETTLED_KEEP = 4096, MAGIC_LENGTH = 11, FIRST_PULL = 64 };

static const char magic[] = "ZXStorage2\n";

typedef struct {
  uint16_t *units;
  size_t length;
} Text;

typedef struct {
  Text key;
  int key_text, namespace_text, name_text;
  int mirror;
  int overlay;
  size_t plain_pending;
  int changed;
} Doc;

typedef struct {
  uint32_t id;
  Doc *doc;
  int state, cas, removes, conflict;
  int text;
  int expectation;
  int expected;
  uint16_t sha256[64];
} Flight;

typedef struct {
  Text key;
  void *value;
} Slot;

typedef struct {
  Slot *slots;
  size_t capacity, count;
} Table;

typedef struct {
  Flight **slots;
  size_t capacity, count, removed;
} Flights;

typedef struct {
  Text key, namespace, name;
  int text;
  int fresh;
} Legacy;

typedef struct {
  int state, disposed, database, refreshing, pending;
  uint32_t next;
  /* Counts changes to the read view, from this page or another. */
  uint32_t version;
  Table docs;
  Flights flights;
  uint32_t settled[SETTLED_KEEP];
  size_t settled_start, settled_count;
  Doc **changed;
  size_t changed_count, changed_capacity;
  Doc **refresh;
  size_t refresh_count;
  Legacy *legacy;
  size_t legacy_count, legacy_capacity;
  Table covered;
  Text *covered_order;
  size_t covered_count, covered_capacity;
  Text *imported;
  size_t imported_count, imported_capacity;
  uint16_t *buffers[2];
  size_t buffer_sizes[2];
  uint16_t *request;
  size_t request_capacity, pulled;
  uint16_t *document_key;
  size_t document_key_capacity;
  uint16_t *digest;
  size_t digest_capacity;
} Store;

static Store store;

extern int zx_storage_adapter_open(void);
extern void zx_storage_adapter_close_database(void);
extern void zx_storage_adapter_detach(void);
extern void zx_storage_adapter_close_channel(void);
extern void zx_storage_adapter_post_begin(void);
extern void zx_storage_adapter_post_key(const uint16_t *, size_t);
extern void zx_storage_adapter_post_send(void);
extern int zx_storage_adapter_migrate(void);
extern int zx_storage_adapter_legacy_text(const uint16_t *, size_t);
extern void zx_storage_adapter_migrate_check(int, const uint16_t *, size_t);
extern void zx_storage_adapter_migrate_put(const uint16_t *, size_t, const uint16_t *,
                                           size_t, const uint16_t *, size_t, int);
extern void zx_storage_adapter_marker_begin(void);
extern void zx_storage_adapter_marker_key(const uint16_t *, size_t);
extern void zx_storage_adapter_marker_put(void);
extern int zx_storage_adapter_load(void);
extern int zx_storage_adapter_write(int, int, int, int, int, int, int);
extern void zx_storage_adapter_refresh_begin(void);
extern void zx_storage_adapter_refresh_key(const uint16_t *, size_t);
extern int zx_storage_adapter_refresh_start(void);
extern void zx_storage_adapter_wake(void);

static void *allocate(size_t bytes) {
  void *memory = malloc(bytes ? bytes : 1);
  if (!memory) {
    abort();
  }
  return memory;
}

static void *grow(void *memory, size_t *capacity, size_t needed, size_t size) {
  if (needed <= *capacity) {
    return memory;
  }
  size_t next = *capacity ? *capacity * 2 : 8;
  while (next < needed) {
    next *= 2;
  }
  void *grown = realloc(memory, next * size);
  if (!grown) {
    abort();
  }
  *capacity = next;
  return grown;
}

static Text text_copy(const uint16_t *units, size_t length) {
  Text text = {allocate(length * sizeof *units), length};
  if (length) {
    memcpy(text.units, units, length * sizeof *units);
  }
  return text;
}

static void text_free(Text *text) {
  free(text->units);
  *text = (Text){0};
}

static int text_equal(Text a, const uint16_t *units, size_t length) {
  return a.length == length && (!length || !memcmp(a.units, units, length * 2));
}

static uint64_t text_hash(const uint16_t *units, size_t length) {
  uint64_t hash = 1469598103934665603ull;
  for (size_t i = 0; i < length; i++) {
    hash = (hash ^ units[i]) * 1099511628211ull;
  }
  return hash;
}

static Slot *table_find(Table *table, const uint16_t *units, size_t length) {
  if (!table->capacity) {
    return NULL;
  }
  size_t mask = table->capacity - 1;
  for (size_t at = text_hash(units, length) & mask;; at = (at + 1) & mask) {
    Slot *slot = &table->slots[at];
    if (!slot->value) {
      return NULL;
    }
    if (text_equal(slot->key, units, length)) {
      return slot;
    }
  }
}

static void table_insert(Table *table, Text key, void *value) {
  if ((table->count + 1) * 2 > table->capacity) {
    size_t capacity = table->capacity ? table->capacity * 2 : 64;
    Slot *old = table->slots;
    size_t old_capacity = table->capacity;
    table->slots = calloc(capacity, sizeof *table->slots);
    if (!table->slots) {
      abort();
    }
    table->capacity = capacity;
    table->count = 0;
    for (size_t i = 0; i < old_capacity; i++) {
      if (old[i].value) {
        table_insert(table, old[i].key, old[i].value);
      }
    }
    free(old);
  }
  size_t mask = table->capacity - 1;
  size_t at = text_hash(key.units, key.length) & mask;
  while (table->slots[at].value) {
    at = (at + 1) & mask;
  }
  table->slots[at] = (Slot){key, value};
  table->count++;
}

static void table_clear(Table *table, int free_values) {
  for (size_t i = 0; i < table->capacity; i++) {
    if (table->slots[i].value) {
      text_free(&table->slots[i].key);
      if (free_values) {
        free(table->slots[i].value);
      }
    }
  }
  free(table->slots);
  *table = (Table){0};
}

static Doc *doc_find(const uint16_t *units, size_t length) {
  Slot *slot = table_find(&store.docs, units, length);
  return slot ? slot->value : NULL;
}

static Doc *doc_get(const uint16_t *units, size_t length) {
  Doc *doc = doc_find(units, length);
  if (!doc) {
    doc = calloc(1, sizeof *doc);
    if (!doc) {
      abort();
    }
    doc->key = text_copy(units, length);
    table_insert(&store.docs, text_copy(units, length), doc);
  }
  return doc;
}

static void release(int text) {
  if (text > 0) {
    zx_web_text_release(text);
  }
}

static void mirror_set(Doc *doc, int text) {
  store.version++;
  release(doc->mirror);
  doc->mirror = store.disposed ? 0 : text;
  if (store.disposed) {
    release(text);
  }
}

static void mirror_delete(Doc *doc) {
  store.version++;
  release(doc->mirror);
  doc->mirror = 0;
}

static void overlay_clear(Doc *doc) {
  store.version++;
  release(doc->overlay);
  doc->overlay = 0;
}

static uint64_t id_hash(uint32_t id) {
  return (uint64_t)id * 11400714819323198485ull;
}

#define REMOVED_FLIGHT ((Flight *)1)

static Flight **flight_slot(uint32_t id) {
  if (!store.flights.capacity) {
    return NULL;
  }
  size_t mask = store.flights.capacity - 1;
  for (size_t at = id_hash(id) & mask;; at = (at + 1) & mask) {
    Flight **slot = &store.flights.slots[at];
    if (!*slot) {
      return NULL;
    }
    if (*slot != REMOVED_FLIGHT && (*slot)->id == id) {
      return slot;
    }
  }
}

static Flight *flight_find(uint32_t id) {
  Flight **slot = flight_slot(id);
  return slot ? *slot : NULL;
}

static void flight_insert(Flight *flight) {
  Flights *table = &store.flights;
  if ((table->count + table->removed + 1) * 2 > table->capacity) {
    size_t capacity = table->capacity ? table->capacity : 64;
    while ((table->count + 1) * 4 > capacity) {
      capacity *= 2;
    }
    Flight **old = table->slots;
    size_t old_capacity = table->capacity;
    table->slots = calloc(capacity, sizeof *table->slots);
    if (!table->slots) {
      abort();
    }
    table->capacity = capacity;
    table->count = table->removed = 0;
    for (size_t i = 0; i < old_capacity; i++) {
      if (old[i] && old[i] != REMOVED_FLIGHT) {
        flight_insert(old[i]);
      }
    }
    free(old);
  }
  size_t mask = table->capacity - 1;
  size_t at = id_hash(flight->id) & mask;
  while (table->slots[at] && table->slots[at] != REMOVED_FLIGHT) {
    at = (at + 1) & mask;
  }
  if (table->slots[at] == REMOVED_FLIGHT) {
    table->removed--;
  }
  table->slots[at] = flight;
  table->count++;
}

static void flight_delete(uint32_t id) {
  Flight **slot = flight_slot(id);
  if (!slot) {
    return;
  }
  Flight *flight = *slot;
  release(flight->text);
  release(flight->expected);
  free(flight);
  *slot = REMOVED_FLIGHT;
  store.flights.count--;
  store.flights.removed++;
}

static int valid_name(const uint16_t *units, size_t length) {
  if (!length || (length == 1 && units[0] == '.') ||
      (length == 2 && units[0] == '.' && units[1] == '.')) {
    return 0;
  }
  for (size_t i = 0; i < length; i++) {
    uint16_t c = units[i];
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
          c == '_' || c == '.' || c == '-')) {
      return 0;
    }
  }
  return 1;
}

static int starts_with(const uint16_t *units, size_t length, const char *prefix) {
  size_t n = strlen(prefix);
  if (length < n) {
    return 0;
  }
  for (size_t i = 0; i < n; i++) {
    if (units[i] != (unsigned char)prefix[i]) {
      return 0;
    }
  }
  return 1;
}

static int legacy_key(const uint16_t *units, size_t length, size_t *namespace_start,
                      size_t *namespace_length, size_t *name_start,
                      size_t *name_length) {
  if (!starts_with(units, length, "ziran:")) {
    return 0;
  }
  size_t at = 6;
  while (at < length && units[at] != ':') {
    at++;
  }
  size_t space_end = at;
  if (!starts_with(units + at, length - at, ":document:")) {
    return 0;
  }
  size_t name = at + 10;
  if (name >= length) {
    return 0;
  }
  for (size_t i = name; i < length; i++) {
    if (units[i] == ':') {
      return 0;
    }
  }
  if (!valid_name(units + 6, space_end - 6) ||
      !valid_name(units + name, length - name)) {
    return 0;
  }
  *namespace_start = 6;
  *namespace_length = space_end - 6;
  *name_start = name;
  *name_length = length - name;
  return 1;
}

static Text document_key(Text namespace, Text name) {
  size_t length = 6 + namespace.length + 10 + name.length;
  store.document_key = grow(store.document_key, &store.document_key_capacity, length,
                            sizeof *store.document_key);
  Text key = {store.document_key, length};
  size_t at = 0;
  for (const char *p = "ziran:"; *p; p++) {
    key.units[at++] = (unsigned char)*p;
  }
  memcpy(key.units + at, namespace.units, namespace.length * 2);
  at += namespace.length;
  for (const char *p = ":document:"; *p; p++) {
    key.units[at++] = (unsigned char)*p;
  }
  memcpy(key.units + at, name.units, name.length * 2);
  return key;
}

typedef struct {
  uint16_t *units;
  size_t length, capacity;
} Out;

static void out_unit(Out *out, uint16_t unit) {
  out->units = grow(out->units, &out->capacity, out->length + 1, sizeof *out->units);
  out->units[out->length++] = unit;
}

static void out_ascii(Out *out, const char *text) {
  while (*text) {
    out_unit(out, (unsigned char)*text++);
  }
}

typedef struct {
  int ok;
  int has_ready, ready;
  int has_pending;
  int has_missing, missing;
  int has_text;
  int text;
  int has_id;
  uint32_t id;
  int has_state;
  int state;
} Reply;

static const char *const flight_states[] = {"pending", "done", "failed", "conflict"};

static Out reply_out;
static int constants[4096];
static int close_brace;
static int id_prefix[2], id_suffix[2];
static int parts[6];

static int ascii_text(const char *text) {
  uint16_t units[32];
  size_t length = strlen(text);
  for (size_t i = 0; i < length; i++) {
    units[i] = (unsigned char)text[i];
  }
  return zx_web_text_new(units, length);
}

static int reply_header(Reply value, int framed, int text) {
  int code = framed | value.ok << 1 | value.has_ready << 2 | value.ready << 3 |
             value.has_pending << 4 | value.has_missing << 5 | value.missing << 6 |
             value.has_text << 7 | value.has_state << 8 | value.state << 9 |
             (text != 0) << 11;
  if (constants[code]) {
    return constants[code];
  }
  Out out = reply_out;
  out.length = 0;
  if (framed) {
    out_ascii(&out, magic);
  }
  out_ascii(&out, value.ok ? "{\"ok\":true" : "{\"ok\":false");
  if (value.has_ready) {
    out_ascii(&out, value.ready ? ",\"ready\":true" : ",\"ready\":false");
  }
  if (value.has_pending) {
    out_ascii(&out, ",\"pending\":true");
  }
  if (value.has_missing) {
    out_ascii(&out, value.missing ? ",\"missing\":true" : ",\"missing\":false");
  }
  if (value.has_text && !framed) {
    out_ascii(&out, text ? ",\"text\":" : ",\"text\":\"\"");
  }
  if (value.has_state) {
    out_ascii(&out, ",\"state\":\"");
    out_ascii(&out, flight_states[value.state]);
    out_unit(&out, '"');
  }
  if (framed || !text) {
    out_unit(&out, '}');
  }
  if (framed) {
    out_unit(&out, '\n');
  }
  reply_out = out;
  constants[code] = zx_web_text_new(out.units, out.length);
  return constants[code];
}

static ptrdiff_t reply(Reply value, int framed) {
  size_t count = 1;
  if (value.has_id) {
    if (!id_prefix[framed]) {
      id_prefix[framed] = ascii_text(framed ? "ZXStorage2\n{\"ok\":true,\"id\":\"W"
                                            : "{\"ok\":true,\"id\":\"W");
      id_suffix[framed] = ascii_text(framed ? "\"}\n" : "\"}");
    }
    parts[0] = id_prefix[framed];
    parts[1] = 0;
    parts[2] = (int)value.id;
    parts[3] = 2;
    parts[4] = id_suffix[framed];
    parts[5] = 0;
    count = 3;
  } else {
    int text = value.has_text ? value.text : 0;
    parts[0] = reply_header(value, framed, text);
    parts[1] = 0;
    if (text) {
      parts[2] = text;
      parts[3] = !framed;
      count = 2;
      if (!framed) {
        if (!close_brace) {
          close_brace = ascii_text("}");
        }
        parts[4] = close_brace;
        parts[5] = 0;
        count = 3;
      }
    }
  }
  zx_web_reply_texts(parts, count);
  return 0;
}

static Reply refused(void) {
  return (Reply){0};
}

static void fail(void) {
  store.state = FAILED;
}

static void close_changes(void) {
  if (store.disposed && !store.pending) {
    zx_storage_adapter_close_channel();
  }
}

static void finish_mutation(const Text *keys, size_t count) {
  if (count) {
    zx_storage_adapter_post_begin();
    for (size_t i = 0; i < count; i++) {
      zx_storage_adapter_post_key(keys[i].units, keys[i].length);
    }
    zx_storage_adapter_post_send();
  }
  store.pending--;
  close_changes();
}

static void refresh_peers(void) {
  if (!store.database || store.disposed || store.state != READY || store.refreshing ||
      !store.changed_count) {
    return;
  }
  free(store.refresh);
  store.refresh = store.changed;
  store.refresh_count = store.changed_count;
  store.changed = NULL;
  store.changed_count = store.changed_capacity = 0;
  zx_storage_adapter_refresh_begin();
  for (size_t i = 0; i < store.refresh_count; i++) {
    store.refresh[i]->changed = 0;
    zx_storage_adapter_refresh_key(store.refresh[i]->key.units,
                                   store.refresh[i]->key.length);
  }
  store.refreshing = 1;
  if (!zx_storage_adapter_refresh_start()) {
    fail();
  }
}

static void clear_changed(void) {
  for (size_t i = 0; i < store.changed_count; i++) {
    store.changed[i]->changed = 0;
  }
  store.changed_count = 0;
}

EMSCRIPTEN_KEEPALIVE uint16_t *zx_storage_web_buffer(int slot, size_t length) {
  store.buffers[slot] = grow(store.buffers[slot], &store.buffer_sizes[slot],
                             length ? length : 1, sizeof(uint16_t));
  return store.buffers[slot];
}

EMSCRIPTEN_KEEPALIVE int zx_storage_web_peer_begin(void) {
  return !store.disposed && store.state != FAILED;
}

EMSCRIPTEN_KEEPALIVE void zx_storage_web_peer_key(size_t length) {
  const uint16_t *units = store.buffers[0];
  size_t a, b, c, d;
  if (!legacy_key(units, length, &a, &b, &c, &d)) {
    return;
  }
  Doc *doc = doc_get(units, length);
  if (!doc->changed) {
    doc->changed = 1;
    store.changed = grow(store.changed, &store.changed_capacity,
                         store.changed_count + 1, sizeof *store.changed);
    store.changed[store.changed_count++] = doc;
  }
}

EMSCRIPTEN_KEEPALIVE void zx_storage_web_peer_end(void) {
  refresh_peers();
}

EMSCRIPTEN_KEEPALIVE int zx_storage_web_refresh_rows(void) {
  return !store.disposed;
}

EMSCRIPTEN_KEEPALIVE void zx_storage_web_refresh_row(size_t index, int text) {
  if (index >= store.refresh_count) {
    release(text);
    return;
  }
  if (text) {
    mirror_set(store.refresh[index], text);
  } else {
    mirror_delete(store.refresh[index]);
  }
}

EMSCRIPTEN_KEEPALIVE void zx_storage_web_refresh_done(void) {
  store.refreshing = 0;
  zx_storage_adapter_wake();
  refresh_peers();
}

EMSCRIPTEN_KEEPALIVE void zx_storage_web_fail(void) {
  fail();
}

static void load(void) {
  if (!store.database) {
    return;
  }
  if (!zx_storage_adapter_load()) {
    fail();
  }
}

static void migration_clear(void) {
  for (size_t i = 0; i < store.legacy_count; i++) {
    text_free(&store.legacy[i].key);
    text_free(&store.legacy[i].namespace);
    text_free(&store.legacy[i].name);
    release(store.legacy[i].text);
  }
  store.legacy_count = 0;
  table_clear(&store.covered, 0);
  for (size_t i = 0; i < store.covered_count; i++) {
    text_free(&store.covered_order[i]);
  }
  store.covered_count = 0;
  for (size_t i = 0; i < store.imported_count; i++) {
    text_free(&store.imported[i]);
  }
  store.imported_count = 0;
}

static void migrate(void) {
  if (!store.database) {
    return;
  }
  migration_clear();
  if (!zx_storage_adapter_migrate()) {
    fail();
    return;
  }
  store.pending++;
}

EMSCRIPTEN_KEEPALIVE int zx_storage_web_opened(void) {
  if (store.disposed) {
    return 0;
  }
  store.database = 1;
  migrate();
  return 1;
}

EMSCRIPTEN_KEEPALIVE void zx_storage_web_legacy_key(size_t length) {
  const uint16_t *units = store.buffers[0];
  size_t space, space_length, name, name_length;
  if (!legacy_key(units, length, &space, &space_length, &name, &name_length)) {
    return;
  }
  store.legacy = grow(store.legacy, &store.legacy_capacity, store.legacy_count + 1,
                      sizeof *store.legacy);
  store.legacy[store.legacy_count++] =
      (Legacy){text_copy(units, length), text_copy(units + space, space_length),
               text_copy(units + name, name_length), 0, 0};
}

EMSCRIPTEN_KEEPALIVE void zx_storage_web_covered(size_t length) {
  const uint16_t *units = store.buffers[0];
  if (table_find(&store.covered, units, length)) {
    return;
  }
  Text key = text_copy(units, length);
  table_insert(&store.covered, text_copy(units, length), &store.covered);
  store.covered_order = grow(store.covered_order, &store.covered_capacity,
                             store.covered_count + 1, sizeof *store.covered_order);
  store.covered_order[store.covered_count++] = key;
}

EMSCRIPTEN_KEEPALIVE void zx_storage_web_migrate_scan(void) {
  for (size_t i = 0; i < store.legacy_count; i++) {
    Legacy *entry = &store.legacy[i];
    if (table_find(&store.covered, entry->key.units, entry->key.length)) {
      continue;
    }
    int text = zx_storage_adapter_legacy_text(entry->key.units, entry->key.length);
    if (!text) {
      continue;
    }
    entry->text = text;
    entry->fresh = 1;
    zx_storage_adapter_migrate_check((int)i, entry->key.units, entry->key.length);
  }
  zx_storage_adapter_marker_begin();
  for (size_t i = 0; i < store.covered_count; i++) {
    zx_storage_adapter_marker_key(store.covered_order[i].units,
                                  store.covered_order[i].length);
  }
  for (size_t i = 0; i < store.legacy_count; i++) {
    if (store.legacy[i].fresh) {
      zx_storage_adapter_marker_key(store.legacy[i].key.units,
                                    store.legacy[i].key.length);
    }
  }
  zx_storage_adapter_marker_put();
}

EMSCRIPTEN_KEEPALIVE void zx_storage_web_migrate_absent(int index) {
  if (index < 0 || (size_t)index >= store.legacy_count) {
    return;
  }
  Legacy *entry = &store.legacy[index];
  store.imported = grow(store.imported, &store.imported_capacity,
                        store.imported_count + 1, sizeof *store.imported);
  store.imported[store.imported_count++] =
      text_copy(entry->key.units, entry->key.length);
  zx_storage_adapter_migrate_put(entry->key.units, entry->key.length,
                                 entry->namespace.units, entry->namespace.length,
                                 entry->name.units, entry->name.length, entry->text);
}

EMSCRIPTEN_KEEPALIVE void zx_storage_web_migrated(int completed) {
  if (completed) {
    finish_mutation(store.imported, store.imported_count);
  } else {
    fail();
    finish_mutation(NULL, 0);
  }
  migration_clear();
  if (completed) {
    load();
  }
}

EMSCRIPTEN_KEEPALIVE int zx_storage_web_load_begin(void) {
  return !store.disposed;
}

EMSCRIPTEN_KEEPALIVE void zx_storage_web_load_row(size_t key_length, int text) {
  mirror_set(doc_get(store.buffers[0], key_length), text);
}

EMSCRIPTEN_KEEPALIVE void zx_storage_web_loaded(void) {
  store.state = READY;
  refresh_peers();
}

static void remember_settled(uint32_t id) {
  if (store.settled_count == SETTLED_KEEP) {
    uint32_t oldest = store.settled[store.settled_start];
    store.settled[store.settled_start] = id;
    store.settled_start = (store.settled_start + 1) % SETTLED_KEEP;
    Flight *flight = flight_find(oldest);
    if (flight && flight->state != PENDING) {
      flight_delete(oldest);
    }
    return;
  }
  store.settled[(store.settled_start + store.settled_count) % SETTLED_KEEP] = id;
  store.settled_count++;
}

static void settle(uint32_t id, int outcome) {
  Flight *flight = flight_find(id);
  if (!flight || flight->state != PENDING) {
    return;
  }
  flight->state = outcome;
  Doc *doc = flight->doc;
  int cas = flight->cas;
  if (outcome == DONE) {
    if (flight->removes) {
      mirror_delete(doc);
    } else {
      mirror_set(doc, flight->text);
      flight->text = 0;
    }
  }
  release(flight->text);
  flight->text = 0;
  release(flight->expected);
  flight->expected = 0;
  remember_settled(id);
  // The latest plain change stays visible until every plain flight settles.
  if (!cas && --doc->plain_pending == 0) {
    overlay_clear(doc);
  }
}

static Reply accept(Text namespace, Text name, int text, int removes, int cas,
                    int expectation, int expected, const uint16_t *sha256) {
  if (store.disposed || store.state == FAILED) {
    release(text);
    release(expected);
    return refused();
  }
  if (store.state != READY) {
    release(text);
    release(expected);
    return (Reply){.has_pending = 1};
  }
  if (!store.database) {
    release(text);
    release(expected);
    return refused();
  }
  Text key = document_key(namespace, name);
  Doc *doc = doc_get(key.units, key.length);
  if (!doc->key_text) {
    doc->key_text = zx_web_text_new(doc->key.units, doc->key.length);
    doc->namespace_text = zx_web_text_new(namespace.units, namespace.length);
    doc->name_text = zx_web_text_new(name.units, name.length);
  }
  uint32_t id = ++store.next;
  if (!cas) {
    release(doc->overlay);
    doc->overlay = removes ? 0 : zx_web_text_copy(text);
    doc->plain_pending++;
    store.version++;
  }
  Flight *flight = calloc(1, sizeof *flight);
  if (!flight) {
    abort();
  }
  *flight = (Flight){.id = id,
                     .doc = doc,
                     .state = PENDING,
                     .cas = cas,
                     .removes = removes,
                     .text = removes ? 0 : text,
                     .expectation = expectation,
                     .expected = expected};
  if (sha256) {
    memcpy(flight->sha256, sha256, sizeof flight->sha256);
  }
  if (removes) {
    release(text);
  }
  flight_insert(flight);
  Reply accepted = {.ok = 1, .has_id = 1, .id = id};
  if (!zx_storage_adapter_write((int)id, cas, removes, doc->key_text,
                                doc->namespace_text, doc->name_text, flight->text)) {
    settle(id, FAILED_FLIGHT);
    return accepted;
  }
  store.pending++;
  return accepted;
}

EMSCRIPTEN_KEEPALIVE int zx_storage_web_compare(int id, int current) {
  Flight *flight = flight_find((uint32_t)id);
  if (!flight) {
    release(current);
    return VERDICT_ABORT;
  }
  int matches;
  if (flight->expectation == EXPECT_SHA256 && current) {
    size_t length = zx_web_text_length(current);
    store.digest = grow(store.digest, &store.digest_capacity, length ? length : 1,
                        sizeof *store.digest);
    zx_web_text_units(current, store.digest);
    char digest[65];
    zx_sha256_hex((const char *)store.digest, length * sizeof *store.digest, digest);
    matches = 1;
    for (size_t i = 0; matches && i < 64; i++) {
      matches = flight->sha256[i] == (unsigned char)digest[i];
    }
  } else if (flight->expectation == EXPECT_MISSING) {
    matches = !current;
  } else {
    matches = flight->expectation == EXPECT_TEXT && current &&
              zx_web_text_equal(flight->expected, current);
  }
  if (matches) {
    release(current);
    return VERDICT_APPLY;
  }
  flight->conflict = 1;
  if (current) {
    mirror_set(flight->doc, current);
  } else {
    mirror_delete(flight->doc);
  }
  return VERDICT_CONFLICT;
}

EMSCRIPTEN_KEEPALIVE void zx_storage_web_settled(int id, int completed) {
  Flight *flight = flight_find((uint32_t)id);
  if (completed) {
    Text key = flight ? flight->doc->key : (Text){0};
    settle((uint32_t)id, DONE);
    finish_mutation(&key, 1);
  } else {
    settle((uint32_t)id, flight && flight->conflict ? CONFLICT : FAILED_FLIGHT);
    finish_mutation(NULL, 0);
  }
}

static Reply read_document(Text namespace, Text name) {
  if (store.disposed || store.state == FAILED) {
    return refused();
  }
  if (store.state != READY) {
    return (Reply){.has_pending = 1};
  }
  Text key = document_key(namespace, name);
  Doc *doc = doc_find(key.units, key.length);
  Reply found = {.ok = 1, .has_missing = 1, .has_text = 1};
  if (doc && doc->plain_pending) {
    found.missing = !doc->overlay;
    found.text = doc->overlay;
    return found;
  }
  found.missing = !doc || !doc->mirror;
  found.text = found.missing ? 0 : doc->mirror;
  return found;
}

enum { J_NONE, J_STRING, J_NUMBER, J_TRUE, J_FALSE, J_NULL, J_OBJECT, J_ARRAY };

enum { WINDOW = 128 };

typedef struct {
  int type;
  size_t start, length, quote, close;
} Field;

typedef struct {
  Field op, namespace, name, id, text, expected, missing, expected_text, sha256;
} Request;

typedef struct {
  const uint16_t *s;
  size_t n, at, limit;
  uint16_t *arena;
  size_t arena_length, arena_capacity;
  unsigned char *stack;
  size_t stack_length, stack_capacity;
} Json;

static Json json;

static void pull_range(size_t from, size_t to) {
  zx_web_request_units(from, to, store.request + from);
}

static void reach(Json *j, size_t end) {
  if (end > j->limit) {
    end = j->limit;
  }
  if (end <= j->n) {
    return;
  }
  size_t from = j->at > j->n ? j->at : j->n;
  size_t to = end + WINDOW < j->limit ? end + WINDOW : j->limit;
  pull_range(from, to);
  j->n = to;
}

static int have(Json *j) {
  reach(j, j->at + 1);
  return j->at < j->n;
}

static void json_space(Json *j) {
  while (have(j) && (j->s[j->at] == ' ' || j->s[j->at] == '\t' || j->s[j->at] == '\n' ||
                     j->s[j->at] == '\r')) {
    j->at++;
  }
}

static void arena_unit(Json *j, uint16_t unit) {
  j->arena = grow(j->arena, &j->arena_capacity, j->arena_length + 1, sizeof *j->arena);
  j->arena[j->arena_length++] = unit;
}

static int hex_value(uint16_t c) {
  return c >= '0' && c <= '9'   ? c - '0'
         : c >= 'a' && c <= 'f' ? c - 'a' + 10
         : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                : -1;
}

static int json_string(Json *j, int keep, size_t *start, size_t *length) {
  if (!have(j) || j->s[j->at] != '"') {
    return 0;
  }
  j->at++;
  size_t first = j->arena_length;
  for (;;) {
    if (!have(j)) {
      return 0;
    }
    uint16_t c = j->s[j->at++];
    if (c == '"') {
      break;
    }
    if (c < 0x20) {
      return 0;
    }
    if (c == '\\') {
      if (!have(j)) {
        return 0;
      }
      uint16_t e = j->s[j->at++];
      if (e == 'u') {
        reach(j, j->at + 4);
        if (j->at + 4 > j->n) {
          return 0;
        }
        int value = 0;
        for (int i = 0; i < 4; i++) {
          int digit = hex_value(j->s[j->at++]);
          if (digit < 0) {
            return 0;
          }
          value = value * 16 + digit;
        }
        c = (uint16_t)value;
      } else if (e == '"' || e == '\\' || e == '/') {
        c = e;
      } else if (e == 'b') {
        c = '\b';
      } else if (e == 'f') {
        c = '\f';
      } else if (e == 'n') {
        c = '\n';
      } else if (e == 'r') {
        c = '\r';
      } else if (e == 't') {
        c = '\t';
      } else {
        return 0;
      }
    }
    if (keep) {
      arena_unit(j, c);
    }
  }
  if (start) {
    *start = first;
    *length = j->arena_length - first;
  }
  return 1;
}

static int raw_string(Json *j, Field *field) {
  ptrdiff_t close = zx_web_request_string(j->at);
  if (close < 0) {
    return 0;
  }
  *field = (Field){J_STRING, 0, 0, j->at, (size_t)close};
  j->at = (size_t)close + 1;
  return 1;
}

static int digits(Json *j) {
  size_t first = j->at;
  while (have(j) && j->s[j->at] >= '0' && j->s[j->at] <= '9') {
    j->at++;
  }
  return j->at > first;
}

static int json_number(Json *j) {
  if (have(j) && j->s[j->at] == '-') {
    j->at++;
  }
  if (have(j) && j->s[j->at] == '0') {
    j->at++;
  } else if (!(have(j) && j->s[j->at] >= '1' && j->s[j->at] <= '9') || !digits(j)) {
    return 0;
  }
  if (have(j) && j->s[j->at] == '.') {
    j->at++;
    if (!digits(j)) {
      return 0;
    }
  }
  if (have(j) && (j->s[j->at] == 'e' || j->s[j->at] == 'E')) {
    j->at++;
    if (have(j) && (j->s[j->at] == '+' || j->s[j->at] == '-')) {
      j->at++;
    }
    if (!digits(j)) {
      return 0;
    }
  }
  return 1;
}

static int json_literal(Json *j, const char *word) {
  size_t n = strlen(word);
  reach(j, j->at + n);
  if (j->at + n > j->n || !starts_with(j->s + j->at, n, word)) {
    return 0;
  }
  j->at += n;
  return 1;
}

static int json_scalar(Json *j, Field *field, int raw) {
  uint16_t c = j->s[j->at];
  int type;
  size_t start = 0, length = 0;
  if (c == '"') {
    if (raw && field) {
      return raw_string(j, field);
    }
    if (!json_string(j, field != NULL, &start, &length)) {
      return 0;
    }
    type = J_STRING;
  } else if (c == 't') {
    type = J_TRUE;
    if (!json_literal(j, "true")) {
      return 0;
    }
  } else if (c == 'f') {
    type = J_FALSE;
    if (!json_literal(j, "false")) {
      return 0;
    }
  } else if (c == 'n') {
    type = J_NULL;
    if (!json_literal(j, "null")) {
      return 0;
    }
  } else if (c == '-' || (c >= '0' && c <= '9')) {
    type = J_NUMBER;
    if (!json_number(j)) {
      return 0;
    }
  } else {
    return 0;
  }
  if (field) {
    *field = (Field){type, start, length, 0, 0};
  }
  return 1;
}

static void push(Json *j, unsigned char kind) {
  j->stack = grow(j->stack, &j->stack_capacity, j->stack_length + 1, 1);
  j->stack[j->stack_length++] = kind;
}

static int json_skip(Json *j) {
  size_t base = j->stack_length;
  for (;;) {
    json_space(j);
    if (!have(j)) {
      return 0;
    }
    uint16_t c = j->s[j->at];
    if (c == '{' || c == '[') {
      j->at++;
      json_space(j);
      if (have(j) && j->s[j->at] == (c == '{' ? '}' : ']')) {
        j->at++;
      } else {
        push(j, (unsigned char)c);
        if (c == '{') {
          if (!json_string(j, 0, NULL, NULL)) {
            return 0;
          }
          json_space(j);
          if (!have(j) || j->s[j->at++] != ':') {
            return 0;
          }
        }
        continue;
      }
    } else if (!json_scalar(j, NULL, 0)) {
      return 0;
    }
    for (;;) {
      if (j->stack_length == base) {
        return 1;
      }
      json_space(j);
      if (!have(j)) {
        return 0;
      }
      unsigned char top = j->stack[j->stack_length - 1];
      uint16_t next = j->s[j->at++];
      if (next == ',') {
        if (top == '{') {
          json_space(j);
          if (!json_string(j, 0, NULL, NULL)) {
            return 0;
          }
          json_space(j);
          if (!have(j) || j->s[j->at++] != ':') {
            return 0;
          }
        }
        break;
      }
      if (next != (top == '{' ? '}' : ']')) {
        return 0;
      }
      j->stack_length--;
    }
  }
}

static int json_value(Json *j, Field *field, int raw) {
  json_space(j);
  if (!have(j)) {
    return 0;
  }
  uint16_t c = j->s[j->at];
  if (c == '{' || c == '[') {
    *field = (Field){c == '{' ? J_OBJECT : J_ARRAY, 0, 0, 0, 0};
    return json_skip(j);
  }
  return json_scalar(j, field, raw);
}

static int key_is(Json *j, size_t start, size_t length, const char *name) {
  return length == strlen(name) && starts_with(j->arena + start, length, name);
}

static int json_members(Json *j, Request *request, int nested) {
  j->at++;
  json_space(j);
  if (have(j) && j->s[j->at] == '}') {
    j->at++;
    return 1;
  }
  for (;;) {
    json_space(j);
    size_t mark = j->arena_length, start, length;
    if (!json_string(j, 1, &start, &length)) {
      return 0;
    }
    json_space(j);
    if (!have(j) || j->s[j->at++] != ':') {
      return 0;
    }
    Field *target = NULL;
    int expected = 0;
    if (nested) {
      target = key_is(j, start, length, "missing")  ? &request->missing
               : key_is(j, start, length, "text")   ? &request->expected_text
               : key_is(j, start, length, "sha256") ? &request->sha256
                                                    : NULL;
    } else if (key_is(j, start, length, "expected")) {
      expected = 1;
    } else {
      target = key_is(j, start, length, "op")          ? &request->op
               : key_is(j, start, length, "namespace") ? &request->namespace
               : key_is(j, start, length, "name")      ? &request->name
               : key_is(j, start, length, "id")        ? &request->id
               : key_is(j, start, length, "text")      ? &request->text
                                                       : NULL;
    }
    int raw = target && (target == &request->text || target == &request->expected_text);
    j->arena_length = mark;
    json_space(j);
    if (expected) {
      request->missing = request->expected_text = request->sha256 = (Field){0};
      if (have(j) && j->s[j->at] == '{') {
        request->expected = (Field){J_OBJECT, 0, 0, 0, 0};
        if (!json_members(j, request, 1)) {
          return 0;
        }
      } else if (!json_value(j, &request->expected, 0)) {
        return 0;
      }
    } else if (target) {
      if (!json_value(j, target, raw)) {
        return 0;
      }
    } else {
      Field ignored;
      if (!json_value(j, &ignored, 0)) {
        return 0;
      }
    }
    json_space(j);
    if (!have(j)) {
      return 0;
    }
    uint16_t next = j->s[j->at++];
    if (next == '}') {
      return 1;
    }
    if (next != ',') {
      return 0;
    }
  }
}

static int parse_request(size_t start, size_t end, size_t pulled, Request *request) {
  json.s = store.request;
  json.limit = end;
  json.n = pulled < end ? pulled : end;
  json.at = start;
  json.arena_length = 0;
  json.stack_length = 0;
  *request = (Request){0};
  json_space(&json);
  if (!have(&json) || json.s[json.at] != '{' || !json_members(&json, request, 0)) {
    return 0;
  }
  json_space(&json);
  return json.at == json.limit;
}

static const uint16_t *field_units(Field field) {
  return json.arena + field.start;
}

static Text field_text(Field field) {
  return (Text){json.arena + field.start, field.length};
}

static int field_is(Field field, const char *expected) {
  size_t n = strlen(expected);
  return field.type == J_STRING && field.length == n &&
         starts_with(field_units(field), n, expected);
}

static int field_valid(Field field) {
  return field.type == J_STRING && valid_name(field_units(field), field.length);
}

static int raw_text(Field field) {
  return zx_web_text_parse(field.quote, field.close + 1);
}

static void pull(size_t end) {
  if (end <= store.pulled) {
    return;
  }
  zx_web_request_units(store.pulled, end, store.request + store.pulled);
  store.pulled = end;
}

static Reply status_of(Field field) {
  if (store.disposed) {
    return refused();
  }
  const uint16_t *units = field_units(field);
  size_t length = field.length;
  if (length < 2 || length > 11 || units[0] != 'W' || units[1] == '0') {
    return refused();
  }
  uint64_t number = 0;
  for (size_t i = 1; i < length; i++) {
    if (units[i] < '0' || units[i] > '9') {
      return refused();
    }
    number = number * 10 + (units[i] - '0');
  }
  if (number > UINT32_MAX) {
    return refused();
  }
  Flight *flight = flight_find((uint32_t)number);
  return flight ? (Reply){.ok = 1, .has_state = 1, .state = flight->state} : refused();
}

static Reply dispatch(size_t length, int framed) {
  if (store.disposed) {
    return refused();
  }
  size_t end = 0;
  if (framed) {
    end = MAGIC_LENGTH;
    for (;;) {
      while (end < store.pulled && store.request[end] != '\n') {
        end++;
      }
      if (end < store.pulled || store.pulled == length) {
        break;
      }
      pull(store.pulled * 2 < length ? store.pulled * 2 : length);
    }
    if (end >= length) {
      return refused();
    }
  }
  Request request;
  if (!parse_request(framed ? MAGIC_LENGTH : 0, framed ? end : length, store.pulled,
                     &request)) {
    return refused();
  }
  int writes = field_is(request.op, "write") || field_is(request.op, "casWrite");
  if (framed && (request.text.type != J_NONE || (!writes && end + 1 != length))) {
    return refused();
  }
  if (field_is(request.op, "ready")) {
    return store.state == FAILED
               ? refused()
               : (Reply){.ok = 1, .has_ready = 1, .ready = store.state == READY};
  }
  if (field_is(request.op, "discard")) {
    return (Reply){.ok = !store.disposed && field_valid(request.namespace)};
  }
  /* The names don't matter here: the count covers every document. */
  if (field_is(request.op, "version")) {
    return store.state == READY && field_valid(request.namespace)
               ? (Reply){.ok = 1, .has_id = 1, .id = store.version}
               : refused();
  }
  if (field_is(request.op, "status") && request.id.type == J_STRING) {
    return status_of(request.id);
  }
  if (!field_valid(request.namespace) || !field_valid(request.name)) {
    return refused();
  }
  Text namespace = field_text(request.namespace), name = field_text(request.name);
  if (field_is(request.op, "read")) {
    return read_document(namespace, name);
  }
  int framed_text = framed && writes;
  int has_text = framed_text || request.text.type == J_STRING;
  if (field_is(request.op, "write") && has_text) {
    return accept(namespace, name,
                  framed_text ? zx_web_text_slice(end + 1, length)
                              : raw_text(request.text),
                  0, 0, 0, 0, NULL);
  }
  if (field_is(request.op, "remove")) {
    return accept(namespace, name, 0, 1, 0, 0, 0, NULL);
  }
  int removes = field_is(request.op, "casRemove");
  if (!removes && !(field_is(request.op, "casWrite") && has_text)) {
    return refused();
  }
  if (request.expected.type != J_OBJECT) {
    return refused();
  }
  if (framed && request.expected_text.type != J_NONE) {
    return refused();
  }
  Field content = framed ? request.sha256 : request.expected_text;
  if (!(request.missing.type == J_TRUE && content.type == J_NONE) &&
      (request.missing.type != J_NONE || content.type != J_STRING)) {
    return refused();
  }
  if (framed && content.type == J_STRING) {
    if (content.length != 64) {
      return refused();
    }
    for (size_t i = 0; i < 64; i++) {
      uint16_t c = field_units(content)[i];
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
        return refused();
      }
    }
  }
  int text = removes       ? 0
             : framed_text ? zx_web_text_slice(end + 1, length)
                           : raw_text(request.text);
  if (content.type == J_NONE) {
    return accept(namespace, name, text, removes, 1, EXPECT_MISSING, 0, NULL);
  }
  if (framed) {
    return accept(namespace, name, text, removes, 1, EXPECT_SHA256, 0,
                  field_units(content));
  }
  return accept(namespace, name, text, removes, 1, EXPECT_TEXT, raw_text(content),
                NULL);
}

static ptrdiff_t call(void *state, ptrdiff_t length, const uint16_t **result) {
  (void)state;
  (void)result;
  store.pulled = 0;
  if (length < 0) {
    return reply(refused(), 0);
  }
  size_t n = (size_t)length;
  store.request =
      grow(store.request, &store.request_capacity, n ? n : 1, sizeof *store.request);
  pull(n < FIRST_PULL ? n : FIRST_PULL);
  int framed = starts_with(store.request, store.pulled, magic);
  return reply(dispatch(n, framed), framed);
}

static void dispose(void *state) {
  (void)state;
  if (store.disposed) {
    return;
  }
  store.disposed = 1;
  store.state = FAILED;
  zx_storage_adapter_detach();
  clear_changed();
  close_changes();
  store.database = 0;
  zx_storage_adapter_close_database();
  for (size_t i = 0; i < store.docs.capacity; i++) {
    Doc *doc = store.docs.slots[i].value;
    if (doc) {
      release(doc->mirror);
      doc->mirror = 0;
      release(doc->overlay);
      doc->overlay = 0;
      release(doc->key_text);
      release(doc->namespace_text);
      release(doc->name_text);
      doc->key_text = doc->namespace_text = doc->name_text = 0;
    }
  }
}

static ZxValue value_member(ZxRuntime *r, ZxValue value, const char *name) {
  return value.type == ZX_OBJECT ? zx_get(r, value, zx_utf8(r, name)) : zx_void();
}

static int value_name(ZxValue value, Text *text) {
  if (value.type != ZX_STRING || !valid_name(value.heap->text, value.heap->length)) {
    return 0;
  }
  *text = (Text){(uint16_t *)value.heap->text, value.heap->length};
  return 1;
}

static ZxValue value_reply(ZxRuntime *r, Reply value) {
  ZxValue keys[3], values[3];
  size_t count = 0;
  keys[count] = zx_utf8(r, "ok");
  values[count++] = zx_boolean(value.ok);
  if (value.has_pending) {
    keys[count] = zx_utf8(r, "pending");
    values[count++] = zx_boolean(1);
  }
  if (value.has_id) {
    char id[16];
    snprintf(id, sizeof id, "W%u", (unsigned)value.id);
    keys[count] = zx_utf8(r, "id");
    values[count++] = zx_utf8(r, id);
  }
  return zx_object(r, keys, values, count);
}

static ZxValue read_bytes(ZxRuntime *r, Text namespace, Text name) {
  Reply found = read_document(namespace, name);
  if (!found.ok) {
    return value_reply(r, found);
  }
  ZxValue keys[] = {zx_utf8(r, "ok"), zx_utf8(r, "missing"), zx_utf8(r, "bytes")};
  ZxValue values[] = {zx_boolean(1), zx_boolean(found.missing), zx_void()};
  if (found.missing) {
    values[2] = zx_array(r, NULL, 0);
    return zx_object(r, keys, values, 3);
  }
  size_t length = zx_web_text_length(found.text);
  if (length % 2 == 0) {
    size_t count = length / 2;
    uint16_t *units = malloc((length ? length : 1) * sizeof *units);
    unsigned char *bytes = malloc(count ? count : 1);
    ZxValue *items = malloc((count ? count : 1) * sizeof *items);
    if (!units || !bytes || !items) {
      abort();
    }
    zx_web_text_units(found.text, units);
    if (zx_hex_decode(units, bytes, count)) {
      for (size_t i = 0; i < count; i++) {
        items[i] = zx_number(bytes[i]);
      }
      values[2] = zx_array(r, items, count);
    }
    free(items);
    free(bytes);
    free(units);
  }
  return zx_object(r, keys, values, 3);
}

static int hex_text(ZxValue bytes) {
  if (bytes.type != ZX_ARRAY || bytes.heap->length > SIZE_MAX / 4) {
    return 0;
  }
  size_t count = bytes.heap->length;
  uint16_t *units = malloc((count ? count : 1) * 2 * sizeof *units);
  if (!units) {
    abort();
  }
  for (size_t i = 0; i < count; i++) {
    ZxValue item = bytes.heap->items[i];
    if (item.type != ZX_NUMBER || !(item.number >= 0 && item.number <= 255) ||
        (double)(unsigned)item.number != item.number) {
      free(units);
      return 0;
    }
    char digits[2];
    zx_hex_encode_byte((unsigned)item.number, digits);
    units[2 * i] = (unsigned char)digits[0];
    units[2 * i + 1] = (unsigned char)digits[1];
  }
  int text = zx_web_text_new(units, count * 2);
  free(units);
  return text;
}

static int op_is(ZxValue op, const char *name) {
  size_t length = strlen(name);
  if (op.type != ZX_STRING || op.heap->length != length) {
    return 0;
  }
  for (size_t i = 0; i < length; i++) {
    if (op.heap->text[i] != (unsigned char)name[i]) {
      return 0;
    }
  }
  return 1;
}

static ZxValue field_reply(ZxRuntime *r, const char *name, ZxValue value) {
  ZxValue keys[] = {zx_utf8(r, "ok"), zx_utf8(r, name)};
  ZxValue values[] = {zx_boolean(1), value};
  return zx_object(r, keys, values, 2);
}

static ZxValue call_values(ZxRuntime *r, void *state, ZxValue request) {
  (void)state;
  ZxValue op = value_member(r, request, "op");
  int usable = !store.disposed && store.state != FAILED;
  if (usable && op_is(op, "ready")) {
    return field_reply(r, "ready", zx_boolean(store.state == READY));
  }
  /* The count covers every document; another tab's change wakes the window. */
  if (usable && store.state == READY && op_is(op, "version")) {
    return value_reply(r, (Reply){.ok = 1, .has_id = 1, .id = store.version});
  }
  if (usable && store.state == READY && op_is(op, "changes")) {
    return field_reply(r, "count", zx_number(store.version));
  }
  Text namespace, name;
  if (store.disposed ||
      !value_name(value_member(r, request, "namespace"), &namespace) ||
      !value_name(value_member(r, request, "name"), &name)) {
    return value_reply(r, refused());
  }
  if (op_is(op, "readBytes")) {
    return read_bytes(r, namespace, name);
  }
  if (op_is(op, "writeBytes")) {
    int text = hex_text(value_member(r, request, "bytes"));
    return value_reply(r, text ? accept(namespace, name, text, 0, 0, 0, 0, NULL)
                               : refused());
  }
  return value_reply(r, refused());
}

void zx_storage_web_register(ZxRuntime *r, void *host) {
  (void)r;
  (void)host;
  zx_web_register_service("storage", call, dispose, &store);
  zx_web_register_value_service("storage", call_values, &store, NULL);
  if (!zx_storage_adapter_open()) {
    fail();
  }
}
