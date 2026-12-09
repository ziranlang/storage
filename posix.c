/* Atomic UTF-8 documents shared by Linux and Android hosts. */
#include "../host/services.h"
#include "zx/json.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

static int filename(const char *name) {
  if (!*name || !strcmp(name, ".") || !strcmp(name, "..")) {
    return 0;
  }
  for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
    if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
          (*p >= '0' && *p <= '9') || *p == '.' || *p == '-' || *p == '_')) {
      return 0;
    }
  }
  return 1;
}

static char *path(const char *ns, const char *name) {
  if (!filename(ns) || !filename(name)) {
    return NULL;
  }
  const char *base = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
  if ((!base || !*base) && (!home || !*home)) {
    return NULL;
  }
  size_t length = strlen(base && *base ? base : home) + strlen(ns) + strlen(name) + 40;
  char *result = malloc(length);
  if (!result) {
    return NULL;
  }
  snprintf(result, length,
           base && *base ? "%s/ziran/%s/%s" : "%s/.local/share/ziran/%s/%s",
           base && *base ? base : home, ns, name);
  return result;
}

static ZxValue read_document(ZxRuntime *r, const char *ns, const char *name) {
  char *file = path(ns, name), *text = NULL;
  size_t used = 0;
  int ok = 0, missing = 0;
  if (file) {
    FILE *stream = fopen(file, "rb");
    if (!stream) {
      missing = errno == ENOENT;
      ok = missing;
    } else {
      size_t capacity = 4096;
      text = malloc(capacity);
      if (text) {
        for (;;) {
          size_t count = fread(text + used, 1, capacity - used - 1, stream);
          used += count;
          if (ferror(stream)) {
            break;
          }
          if (feof(stream)) {
            text[used] = 0;
            ok = 1;
            break;
          }
          if (capacity > SIZE_MAX / 2) {
            break;
          }
          capacity *= 2;
          char *grown = realloc(text, capacity);
          if (!grown) {
            break;
          }
          text = grown;
        }
      }
      if (fclose(stream)) {
        ok = 0;
      }
    }
  }
  ZxValue keys[] = {zx_utf8(r, "ok"), zx_utf8(r, "missing"), zx_utf8(r, "text")};
  ZxValue value = zx_utf8_bytes(r, ok && text ? text : "", ok && text ? used : 0);
  // Invalid bytes must not silently change a persisted document on the next write.
  if (ok && text) {
    size_t length;
    char *encoded = zx_to_utf8_bytes(r, value, &length);
    if (length != used || memcmp(encoded, text, used)) {
      ok = 0;
      value = zx_utf8(r, "");
    }
    free(encoded);
  }
  ZxValue values[] = {zx_boolean(ok), zx_boolean(missing), value};
  ZxValue result = zx_object(r, keys, values, 3);
  free(file);
  free(text);
  return result;
}

// Lock the namespace directory itself so existing document names remain valid.
// All mutating calls share this lock across processes.
static int locked_directory(char *file, int create) {
  char *slash = strrchr(file, '/');
  if (create) {
    for (char *p = file + 1; p <= slash; p++) {
      if (*p == '/') {
        *p = 0;
        int result = mkdir(file, 0700);
        *p = '/';
        if (result && errno != EEXIST) {
          return -1;
        }
      }
    }
  }
  *slash = 0;
  int directory = open(file, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  *slash = '/';
  if (directory < 0) {
    return -1;
  }
  int result;
  do {
    result = flock(directory, LOCK_EX);
  } while (result && errno == EINTR);
  if (result) {
    int error = errno;
    close(directory);
    errno = error;
    return -1;
  }
  return directory;
}

static int write_document(const char *file, int directory, const char *text,
                          size_t length) {
  char *temporary = malloc(strlen(file) + 12);
  if (!temporary) {
    return 0;
  }
  sprintf(temporary, "%s.XXXXXX", file);
  int ok = 0, fd = mkstemp(temporary);
  if (fd < 0) {
    free(temporary);
    return 0;
  }
  size_t used = 0;
  while (used < length) {
    ssize_t count = write(fd, text + used, length - used);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      goto done;
    }
    used += (size_t)count;
  }
  if (fsync(fd)) {
    goto done;
  }
  if (close(fd)) {
    fd = -1;
    goto done;
  }
  fd = -1;
  if (rename(temporary, file)) {
    goto done;
  }
  ok = fsync(directory) == 0;
done:
  if (fd >= 0) {
    close(fd);
  }
  unlink(temporary);
  free(temporary);
  return ok;
}

static int remove_document(const char *file, int directory) {
  if (unlink(file)) {
    return errno == ENOENT;
  }
  return fsync(directory) == 0;
}

// Compare-and-write precondition: 1 matches, 0 mismatch, -1 IO failure.
static int document_matches(const char *file, int missing, const char *text,
                            size_t length) {
  FILE *stream = fopen(file, "rb");
  if (!stream) {
    return errno == ENOENT ? missing : -1;
  }
  int matches = 0;
  size_t used = 0;
  char buffer[4096];
  while (!missing) {
    size_t count = fread(buffer, 1, sizeof buffer, stream);
    if (ferror(stream)) {
      matches = -1;
      break;
    }
    if (count > length - used || (count && memcmp(buffer, text + used, count))) {
      break;
    }
    used += count;
    if (feof(stream)) {
      matches = used == length;
      break;
    }
  }
  return fclose(stream) ? -1 : matches;
}

static ZxValue member(ZxRuntime *r, ZxValue value, const char *name) {
  return value.type == ZX_OBJECT ? zx_get(r, value, zx_utf8(r, name)) : zx_void();
}

static int equal(ZxValue value, const char *text) {
  if (value.type != ZX_STRING || value.heap->length != strlen(text)) {
    return 0;
  }
  for (size_t i = 0; i < value.heap->length; i++) {
    if (value.heap->text[i] != (unsigned char)text[i]) {
      return 0;
    }
  }
  return 1;
}

static ZxValue status(ZxRuntime *r, int ok) {
  ZxValue key = zx_utf8(r, "ok"), value = zx_boolean(ok);
  return zx_json_stringify(r, zx_object(r, &key, &value, 1));
}

static ZxValue mutate(ZxRuntime *r, ZxValue request, ZxValue op, char *file) {
  int cas = equal(op, "casWrite") || equal(op, "casRemove");
  int remove = equal(op, "remove") || equal(op, "casRemove");
  ZxValue text = member(r, request, "text");
  if (!remove && ((!cas && !equal(op, "write")) || text.type != ZX_STRING)) {
    return status(r, 0);
  }
  ZxValue expected = member(r, request, "expected");
  ZxValue missing = member(r, expected, "missing"), want = member(r, expected, "text");
  int absent = missing.type == ZX_BOOLEAN && zx_truth(missing);
  int expectation =
      absent ? want.type == ZX_VOID : missing.type == ZX_VOID && want.type == ZX_STRING;
  if (cas && !expectation) {
    return status(r, 0);
  }
  int directory = locked_directory(file, !remove || cas);
  if (directory < 0) {
    return status(r, remove && !cas && errno == ENOENT);
  }
  int matches = 1, applied = 0;
  if (cas) {
    size_t length = 0;
    char *bytes = absent ? NULL : zx_to_utf8_bytes(r, want, &length);
    matches = document_matches(file, absent, bytes, length);
    free(bytes);
  }
  if (matches == 1) {
    if (remove) {
      applied = remove_document(file, directory);
    } else {
      size_t length = 0;
      char *bytes = zx_to_utf8_bytes(r, text, &length);
      applied = write_document(file, directory, bytes, length);
      free(bytes);
    }
  }
  close(directory);
  if (matches == 0) {
    ZxValue keys[] = {zx_utf8(r, "ok"), zx_utf8(r, "conflict")};
    ZxValue values[] = {zx_boolean(1), zx_boolean(1)};
    return zx_json_stringify(r, zx_object(r, keys, values, 2));
  }
  return status(r, applied);
}

static ZxValue call(ZxRuntime *r, void *state, ZxValue input) {
  (void)state;
  if (input.type != ZX_STRING) {
    return status(r, 0);
  }
  ZxValue parsed = zx_json_parse(r, input, 1);
  if (!zx_truth(member(r, parsed, "ok"))) {
    return status(r, 0);
  }
  ZxValue request = member(r, parsed, "value"), op = member(r, request, "op");
  if (equal(op, "ready")) {
    ZxValue keys[] = {zx_utf8(r, "ok"), zx_utf8(r, "ready")};
    ZxValue values[] = {zx_boolean(1), zx_boolean(1)};
    return zx_json_stringify(r, zx_object(r, keys, values, 2));
  }
  ZxValue ns_value = member(r, request, "namespace"),
          name_value = member(r, request, "name");
  if (ns_value.type != ZX_STRING || name_value.type != ZX_STRING) {
    return status(r, 0);
  }
  char *ns = zx_to_utf8(r, ns_value), *name = zx_to_utf8(r, name_value);
  ZxValue result = status(r, 0);
  if (strlen(ns) == ns_value.heap->length && strlen(name) == name_value.heap->length) {
    if (equal(op, "read")) {
      result = zx_json_stringify(r, read_document(r, ns, name));
    } else {
      char *file = path(ns, name);
      if (file) {
        result = mutate(r, request, op, file);
        free(file);
      }
    }
  }
  free(ns);
  free(name);
  return result;
}

void zx_storage_prepare(ZxRuntime *r, void *platform) {
  (void)platform;
  zx_register_service(r, "storage", call, NULL, NULL);
}
