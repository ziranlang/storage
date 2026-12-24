/* Atomic UTF-8 documents for native hosts. */
#include "../bytes/ziran_bytes.h"
#include "../host/services.h"
#include "../text/ziran_text.h"
#include "digest.h"
#include "wire.h"
#include <errno.h>
#include <math.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include "platform/windows/host.h"
#include <direct.h>
#include <io.h>
#else
#include <sys/file.h>
#endif
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include "checkpoint.h"
#endif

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
#ifdef _WIN32
  if (!_stricmp(name, ".ziran-storage-lock")) {
    return NULL;
  }
  char *windows_base = zx_windows_appdata();
  const char *base = windows_base, *home = NULL;
#else
  const char *base = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
#endif
  if ((!base || !*base) && (!home || !*home)) {
    return NULL;
  }
  size_t length = strlen(base && *base ? base : home) + strlen(ns) + strlen(name) + 40;
  char *result = malloc(length);
  if (!result) {
#ifdef _WIN32
    free(windows_base);
#endif
    return NULL;
  }
  snprintf(result, length,
           base && *base ? "%s/ziran/%s/%s" : "%s/.local/share/ziran/%s/%s",
           base && *base ? base : home, ns, name);
#ifdef _WIN32
  free(windows_base);
#endif
  return result;
}

static FILE *open_document(const char *path) {
#ifdef _WIN32
  FILE *stream = zx_windows_open_regular(path);
  if (!stream) {
    DWORD error = GetLastError();
    errno = error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? ENOENT
                                                                           : EACCES;
  }
  return stream;
#else
  return fopen(path, "rb");
#endif
}

#ifdef _WIN32
static int locked_directory(char *file, int create);
#endif

static ZxValue read_document(ZxRuntime *r, const char *ns, const char *name) {
  char *file = path(ns, name), *text = NULL;
  size_t used = 0;
  int ok = 0, missing = 0;
#ifdef __linux__
  char version[128], after[128];
  int stable = file && recover_pending(file, -1);
  if (file && !stable) {
    free(file);
    file = NULL;
  }
  stable = stable && file_version(file, version, sizeof version);
#endif
  if (file) {
#ifdef _WIN32
    /* Keep open provider readers out of the atomic Win32 replacement. */
    int directory = locked_directory(file, 0);
    FILE *stream = directory >= 0 ? open_document(file) : NULL;
#else
    FILE *stream = open_document(file);
#endif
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
#ifdef _WIN32
    if (directory >= 0) {
      close(directory);
    }
#endif
  }
  ZxValue keys[] = {zx_utf8(r, "ok"), zx_utf8(r, "missing"), zx_utf8(r, "text")};
  /* Reject malformed input before decoding. Re-encoding the whole document
     just to verify the decoder used a second, worst-case-sized buffer. */
  if (ok && text && !zx_text_utf8_valid((const unsigned char *)text, used)) {
    ok = 0;
  }
  ZxValue value = zx_utf8_bytes(r, ok && text ? text : "", ok && text ? used : 0);
  ZxValue values[] = {zx_boolean(ok), zx_boolean(missing), value};
  ZxValue result = zx_object(r, keys, values, 3);
#ifdef __linux__
  if (stable && ok && !missing && file_version(file, after, sizeof after) &&
      !strcmp(version, after)) {
    zx_set(r, result, zx_utf8(r, "revision"), zx_utf8(r, version));
  }
#endif
  free(file);
  free(text);
  return result;
}

/* Coordinate namespace access across processes. */
static int locked_directory(char *file, int create) {
  char *slash = strrchr(file, '/');
  if (create) {
    for (char *p = file + 1; p <= slash; p++) {
      if (*p == '/') {
#ifdef _WIN32
        if (p == file + 2 && file[1] == ':') {
          continue;
        }
        *p = 0;
        WCHAR *wide = zx_windows_wide(file);
        int result = wide ? _wmkdir(wide) : -1;
        free(wide);
#else
        *p = 0;
        int result = mkdir(file, 0700);
#endif
        *p = '/';
        if (result && errno != EEXIST) {
          return -1;
        }
      }
    }
  }
  *slash = 0;
#ifdef _WIN32
  static const char lock_name[] = "/.ziran-storage-lock";
  size_t length = (size_t)(slash - file);
  char *path = malloc(length + sizeof lock_name);
  if (path) {
    memcpy(path, file, length);
    memcpy(path + length, lock_name, sizeof lock_name);
  }
  *slash = '/';
  WCHAR *wide = path ? zx_windows_wide(path) : NULL;
  free(path);
  HANDLE lock =
      wide ? CreateFileW(wide, GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
                         FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_OPEN_REPARSE_POINT, NULL)
           : INVALID_HANDLE_VALUE;
  DWORD error = GetLastError();
  free(wide);
  if (lock == INVALID_HANDLE_VALUE) {
    errno = error == ERROR_PATH_NOT_FOUND || error == ERROR_FILE_NOT_FOUND ? ENOENT
                                                                           : EACCES;
    return -1;
  }
  OVERLAPPED region = {0};
  BY_HANDLE_FILE_INFORMATION info;
  int fd = GetFileInformationByHandle(lock, &info) &&
                   !(info.dwFileAttributes &
                     (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) &&
                   LockFileEx(lock, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &region)
               ? _open_osfhandle((intptr_t)lock, _O_RDWR | _O_BINARY | _O_NOINHERIT)
               : -1;
  if (fd < 0) {
    CloseHandle(lock);
    errno = EACCES;
  }
  return fd;
#else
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
#endif
}

static int write_document(const char *file, int directory, const char *text,
                          size_t length) {
  char *temporary = malloc(strlen(file) + 12);
  if (!temporary) {
    return 0;
  }
  sprintf(temporary, "%s.XXXXXX", file);
#ifdef _WIN32
  (void)directory;
  WCHAR *wide = zx_windows_wide(temporary), *destination = zx_windows_wide(file);
  free(temporary);
  int ok = 0;
  int fd = wide && destination && !_wmktemp_s(wide, wcslen(wide) + 1)
               ? _wopen(wide, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY | _O_NOINHERIT,
                        _S_IREAD | _S_IWRITE)
               : -1;
  if (fd >= 0) {
    size_t used = 0;
    while (used < length) {
      size_t left = length - used;
      int count = _write(fd, text + used, left > 32768 ? 32768 : (unsigned)left);
      if (count <= 0) {
        break;
      }
      used += (size_t)count;
    }
    int flushed = used == length && !_commit(fd);
    if (!_close(fd) && flushed) {
      ok = MoveFileExW(wide, destination,
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    }
    if (!ok) {
      DeleteFileW(wide);
    }
  }
  free(wide);
  free(destination);
  return ok;
#else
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
#endif
}

static int remove_document(const char *file, int directory) {
#ifdef _WIN32
  (void)directory;
  WCHAR *wide = zx_windows_wide(file);
  if (!wide) {
    return 0;
  }
  int ok = DeleteFileW(wide);
  DWORD error = GetLastError();
  free(wide);
  return ok || error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
#else
  if (unlink(file)) {
    return errno == ENOENT;
  }
  return fsync(directory) == 0;
#endif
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

// Compare-and-write precondition: 1 matches, 0 mismatch, -1 IO failure.
static int document_matches(const char *file, int missing, const char *text,
                            size_t length, const char *expected_digest) {
  FILE *stream = open_document(file);
  if (!stream) {
    return errno == ENOENT ? missing : -1;
  }
  int hash = expected_digest != NULL;
  EVP_MD_CTX *digest = hash ? EVP_MD_CTX_new() : NULL;
  if (hash && (!digest || !EVP_DigestInit_ex(digest, EVP_sha256(), NULL))) {
    EVP_MD_CTX_free(digest);
    fclose(stream);
    return -1;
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
    if (hash) {
      if (!EVP_DigestUpdate(digest, buffer, count)) {
        matches = -1;
        break;
      }
    } else if (count > length - used || (count && memcmp(buffer, text + used, count))) {
      break;
    }
    if (feof(stream)) {
      if (hash) {
        unsigned char bytes[STORAGE_DIGEST_BYTES];
        char hex[STORAGE_DIGEST_LENGTH + 1];
        unsigned int size = 0;
        if (!EVP_DigestFinal_ex(digest, bytes, &size) || size != sizeof bytes) {
          matches = -1;
        } else {
          storage_digest_hex(bytes, hex);
          matches = !strcmp(expected_digest, hex);
        }
      } else {
        matches = used + count == length;
      }
      break;
    }
    if (!hash) {
      used += count;
    }
  }
  EVP_MD_CTX_free(digest);
  return fclose(stream) ? -1 : matches;
}

enum { JOB_WRITE, JOB_REMOVE, JOB_CAS_WRITE, JOB_CAS_REMOVE, JOB_PREPARE };

enum { JOB_PENDING, JOB_DONE, JOB_FAILED, JOB_CONFLICT };

enum { SETTLED_KEEP = 4096, STORAGE_LIMIT = 16, WATCH_LIMIT = 16 };

/* A namespace whose changes the application follows. */
typedef struct {
  char *ns;
  int descriptor;
  double count;
} Watch;

typedef struct Job {
  struct Job *next;
  uint64_t id;
  int kind, absent, running;
  char *ns, *name, *file, *text, *expected, *digest;
  size_t length, expected_length;
#ifdef __linux__
  Snapshot *snapshot;
  size_t offset;
  int journal;
  uint64_t checkpoint;
#endif
} Job;

typedef struct {
  pthread_mutex_t lock;
  pthread_cond_t changed;
  pthread_t thread;
  int started, stopping, wake_fd, woken;
  Job *head, *tail;
  uint64_t next;
  uint64_t settled_id[SETTLED_KEEP];
  unsigned char settled_state[SETTLED_KEEP];
  size_t settled_at;
#ifdef __linux__
  struct {
    uint64_t id;
    Snapshot *snapshot;
  } prepared[8];

  size_t next_snapshot;
  char hashes[SETTLED_KEEP][65];
#endif
  int watch_fd;
  size_t watch_count;
  Watch watches[WATCH_LIMIT];
} Storage;

static Storage *live_storage[STORAGE_LIMIT];
static pthread_mutex_t live_lock = PTHREAD_MUTEX_INITIALIZER;
static int flush_registered;

static void free_job(Job *job) {
#ifdef __linux__
  release_snapshot(job->snapshot);
#endif
  free(job->ns);
  free(job->name);
  free(job->file);
  free(job->text);
  free(job->expected);
  free(job->digest);
  free(job);
}

static int run_job(Job *job) {
#ifdef __linux__
  if (job->checkpoint && !job->snapshot) {
    return JOB_CONFLICT;
  }
  if (job->kind == JOB_PREPARE) {
    return prepare_snapshot(job->snapshot) ? JOB_DONE : JOB_FAILED;
  }
#endif
  int cas = job->kind == JOB_CAS_WRITE || job->kind == JOB_CAS_REMOVE;
  int remove = job->kind == JOB_REMOVE || job->kind == JOB_CAS_REMOVE;
  char *locked = strdup(job->file);
  int directory = locked ? locked_directory(locked, !remove || cas) : -1;
  int error = errno;
  free(locked);
  if (directory < 0) {
    return remove && !cas && error == ENOENT ? JOB_DONE : JOB_FAILED;
  }
  int matches = 1, applied = 0;
#ifdef __linux__
  if (!recover_pending(job->file, directory)) {
    close(directory);
    return JOB_FAILED;
  }
  if (job->snapshot) {
    Snapshot *p = job->snapshot;
    if (!same_source(p)) {
      close(directory);
      return JOB_CONFLICT;
    }
    memcpy(job->text + job->offset, p->digest, 64);
    applied = commit_snapshot(p, directory, job->text, job->length);
    close(directory);
    return applied ? JOB_DONE : JOB_FAILED;
  }
#endif
  if (cas) {
    matches = document_matches(job->file, job->absent, job->expected,
                               job->expected_length, job->digest);
  }
  if (matches == 1) {
#ifdef __linux__
    if (job->journal) {
      applied = journal_write(job->file, directory, job->text, job->length);
    } else
#endif
      applied = remove ? remove_document(job->file, directory)
                       : write_document(job->file, directory, job->text, job->length);
  }
  close(directory);
  return matches == 0 ? JOB_CONFLICT : applied ? JOB_DONE : JOB_FAILED;
}

static void record(Storage *s, uint64_t id, int state) {
#ifdef __linux__
  s->hashes[s->settled_at][0] = 0;
#endif
  s->settled_id[s->settled_at] = id;
  s->settled_state[s->settled_at] = (unsigned char)state;
  s->settled_at = (s->settled_at + 1) % SETTLED_KEEP;
}

static void signal_settled(Storage *s) {
#ifdef __linux__
  if (s->wake_fd >= 0) {
    uint64_t one = 1;
    ssize_t written = write(s->wake_fd, &one, sizeof one);
    (void)written;
  }
#else
  (void)s;
#endif
}

static void *worker(void *data) {
  Storage *s = data;
  pthread_mutex_lock(&s->lock);
  for (;;) {
    while (!s->head && !s->stopping) {
      pthread_cond_wait(&s->changed, &s->lock);
    }
    Job *job = s->head;
    if (!job) {
      break;
    }
#ifdef __linux__
    if (job->checkpoint) {
      for (size_t slot = 0; slot < 8; ++slot) {
        if (s->prepared[slot].id == job->checkpoint && s->prepared[slot].snapshot &&
            !strcmp(job->file, s->prepared[slot].snapshot->source)) {
          job->snapshot = s->prepared[slot].snapshot;
          s->prepared[slot].snapshot = NULL;
          break;
        }
      }
    }
#endif
    job->running = 1;
    pthread_mutex_unlock(&s->lock);
    int state = run_job(job);
    pthread_mutex_lock(&s->lock);
    s->head = job->next;
    if (!s->head) {
      s->tail = NULL;
    }
#ifdef __linux__
    size_t index = s->settled_at;
#endif
    record(s, job->id, state);
#ifdef __linux__
    if (job->kind == JOB_PREPARE) {
      size_t slot = s->next_snapshot++ % 8;
      release_snapshot(s->prepared[slot].snapshot);
      s->prepared[slot].snapshot = job->snapshot;
      s->prepared[slot].id = job->id;
      job->snapshot = NULL;
    } else if (job->snapshot && state == JOB_DONE) {
      memcpy(s->hashes[index], job->snapshot->digest, 65);
    }
#endif
    free_job(job);
    pthread_cond_broadcast(&s->changed);
    signal_settled(s);
  }
  pthread_mutex_unlock(&s->lock);
  return NULL;
}

static void flush(Storage *s) {
  pthread_mutex_lock(&s->lock);
  while (s->head) {
    pthread_cond_wait(&s->changed, &s->lock);
  }
  pthread_mutex_unlock(&s->lock);
}

static void flush_all(void) {
  pthread_mutex_lock(&live_lock);
  for (size_t i = 0; i < STORAGE_LIMIT; i++) {
    if (live_storage[i]) {
      flush(live_storage[i]);
    }
  }
  pthread_mutex_unlock(&live_lock);
}

static void release_wake(ZxRuntime *r, Storage *s) {
#ifdef __linux__
  if (s->wake_fd >= 0) {
    uint64_t count;
    ssize_t drained = read(s->wake_fd, &count, sizeof count);
    (void)drained;
  }
#endif
  if (s->woken && !s->head && r->wake) {
    r->wake(r, s->wake_fd, 0);
    s->woken = 0;
  }
}

static ZxValue member(ZxRuntime *r, ZxValue value, const char *name) {
  return value.type == ZX_OBJECT ? zx_get(r, value, zx_utf8(r, name)) : zx_void();
}

static ZxValue status(ZxRuntime *r, int ok) {
  ZxValue key = zx_utf8(r, "ok"), value = zx_boolean(ok);
  return zx_object(r, &key, &value, 1);
}

static ZxValue ticket(ZxRuntime *r, uint64_t id) {
  char text[32];
  snprintf(text, sizeof text, "W%llu", (unsigned long long)id);
  ZxValue keys[] = {zx_utf8(r, "ok"), zx_utf8(r, "id")};
  ZxValue values[] = {zx_boolean(1), zx_utf8(r, text)};
  return zx_object(r, keys, values, 2);
}

static char *copy_text(const char *text) {
  char *copy = text ? strdup(text) : NULL;
  if (text && !copy) {
    zx_error("out of memory");
  }
  return copy;
}

static ZxValue queue_job(ZxRuntime *r, Storage *s, Job *job, uint64_t checkpoint) {
  pthread_mutex_lock(&s->lock);
#ifdef __linux__
  job->checkpoint = checkpoint;
#else
  (void)checkpoint;
#endif
  if (!s->started) {
    if (pthread_create(&s->thread, NULL, worker, s)) {
      pthread_mutex_unlock(&s->lock);
      free_job(job);
      return status(r, 0);
    }
    s->started = 1;
  }
  job->id = ++s->next;
  if (s->tail) {
    s->tail->next = job;
  } else {
    s->head = job;
  }
  s->tail = job;
  uint64_t id = job->id;
  pthread_cond_broadcast(&s->changed);
  pthread_mutex_unlock(&s->lock);
  if (!s->woken && s->wake_fd >= 0 && r->wake && r->wake(r, s->wake_fd, 1) == 0) {
    s->woken = 1;
  }
  return ticket(r, id);
}

#ifdef __linux__
static ZxValue prepare_range(ZxRuntime *r, Storage *s, ZxValue request, const char *ns,
                             const char *name, const char *file) {
  ZxValue version = member(r, request, "revision"), tail = member(r, request, "tail"),
          lead = member(r, request, "lead"), suffix = member(r, request, "suffix"),
          prefix = member(r, request, "prefix"), ending = member(r, request, "ending");
  if (version.type != ZX_STRING || suffix.type != ZX_STRING || !suffix.heap->length ||
      prefix.type != ZX_STRING || ending.type != ZX_STRING || lead.type != ZX_STRING ||
      tail.type != ZX_STRING || suffix.heap->length + strlen(name) > 255 ||
      strlen(name) > 236) {
    return status(r, 0);
  }
  char *part = zx_to_utf8(r, suffix);
  if (!filename(part) || strlen(part) != suffix.heap->length) {
    free(part);
    return status(r, 0);
  }
  Job *job = calloc(1, sizeof *job);
  Snapshot *p = calloc(1, sizeof *p);
  if (!job || !p) {
    zx_error("out of memory");
  }
  job->kind = JOB_PREPARE;
  job->ns = copy_text(ns);
  job->name = copy_text(name);
  job->file = copy_text(file);
  job->snapshot = p;
  p->fd = -1;
  p->source = copy_text(file);
  p->version = zx_to_utf8(r, version);
  p->prefix = zx_to_utf8(r, prefix);
  p->suffix = zx_to_utf8(r, ending);
  p->temporary = malloc(strlen(file) + 30);
  p->destination = malloc(strlen(file) + strlen(part) + 1);
  if (!p->temporary || !p->destination) {
    zx_error("out of memory");
  }
  sprintf(p->destination, "%s%s", file, part);
  free(part);
  sprintf(p->temporary, "%.*s/.checkpoint:%s:XXXXXX", (int)(strrchr(file, '/') - file),
          file, name);
  size_t trailing;
  free(zx_to_utf8_bytes(r, lead, &p->skip));
  free(zx_to_utf8_bytes(r, tail, &trailing));
  struct stat st;
  if (lstat(file, &st) || !S_ISREG(st.st_mode) ||
      p->skip + trailing > (size_t)st.st_size || !same_source(p) ||
      strlen(p->prefix) != prefix.heap->length ||
      strlen(p->suffix) != ending.heap->length) {
    free_job(job);
    return status(r, 0);
  }
  p->take = (size_t)st.st_size - p->skip - trailing;
  return queue_job(r, s, job, 0);
}
#endif

static ZxValue enqueue(ZxRuntime *r, Storage *s, ZxValue request, ZxValue op,
                       const char *ns, const char *name, char *file, int framed,
                       ZxValue body) {
#ifdef __linux__
  if (!framed && equal(op, "prepareRange")) {
    return prepare_range(r, s, request, ns, name, file);
  }
#endif
  int cas = equal(op, "casWrite") || equal(op, "casRemove");
  int remove = equal(op, "remove") || equal(op, "casRemove");
  ZxValue text = framed ? body : member(r, request, "text");
  if (!remove && ((!cas && !equal(op, "write")) || text.type != ZX_STRING)) {
    return status(r, 0);
  }
  ZxValue expected = member(r, request, "expected");
  ZxValue missing = member(r, expected, "missing");
  ZxValue want = member(r, expected, framed ? "sha256" : "text");
  int absent = missing.type == ZX_BOOLEAN && zx_truth(missing);
  int known = framed ? storage_valid_digest(want) : want.type == ZX_STRING;
  int expectation = absent ? want.type == ZX_VOID : missing.type == ZX_VOID && known;
  if (cas &&
      (!expectation || (framed && member(r, expected, "text").type != ZX_VOID))) {
    return status(r, 0);
  }
  Job *job = calloc(1, sizeof *job);
  if (!job) {
    zx_error("out of memory");
  }
  job->kind = cas ? (remove ? JOB_CAS_REMOVE : JOB_CAS_WRITE)
                  : (remove ? JOB_REMOVE : JOB_WRITE);
  job->absent = absent;
  job->ns = copy_text(ns);
  job->name = copy_text(name);
  job->file = copy_text(file);
  if (!remove) {
    job->text = zx_to_utf8_bytes(r, text, &job->length);
  }
  uint64_t checkpoint = 0;
#ifdef __linux__
  if (cas && !remove && !framed && !absent) {
    ZxValue token = member(r, expected, "checkpoint");
    job->journal = zx_truth(member(r, expected, "journal"));
    if (token.type != ZX_VOID) {
      ZxValue offset = member(r, expected, "offset");
      char *identifier = token.type == ZX_STRING ? zx_to_utf8(r, token) : NULL,
           *end = NULL;
      checkpoint = identifier ? strtoull(identifier, &end, 10) : 0;
      int valid =
          checkpoint && end && !*end && strlen(identifier) == token.heap->length;
      free(identifier);
      if (!valid || offset.type != ZX_NUMBER ||
          !(offset.number >= 0 && offset.number + 64 <= job->length) ||
          floor(offset.number) != offset.number ||
          memcmp(job->text + (size_t)offset.number,
                 "0000000000000000000000000000000000000000000000000000000000000000",
                 64)) {
        free_job(job);
        return status(r, 0);
      }
      job->offset = (size_t)offset.number;
    }
  }
#endif
  if (cas && !absent && !checkpoint) {
    if (framed) {
      job->digest = zx_to_utf8(r, want);
    } else {
      job->expected = zx_to_utf8_bytes(r, want, &job->expected_length);
    }
  }
  return queue_job(r, s, job, checkpoint);
}

static ZxValue overlay_result(ZxRuntime *r, const Job *job) {
  ZxValue keys[] = {zx_utf8(r, "ok"), zx_utf8(r, "missing"), zx_utf8(r, "text")};
  int missing = job->kind == JOB_REMOVE;
  ZxValue values[] = {zx_boolean(1), zx_boolean(missing),
                      missing ? zx_utf8(r, "")
                              : zx_utf8_bytes(r, job->text, job->length)};
  return zx_object(r, keys, values, 3);
}

static ZxValue read_view(ZxRuntime *r, Storage *s, const char *ns, const char *name) {
  char *file = path(ns, name);
  if (file) {
    pthread_mutex_lock(&s->lock);
    for (;;) {
      const Job *overlay = NULL;
      int running = 0;
      for (const Job *job = s->head; job; job = job->next) {
        if (!strcmp(job->file, file)) {
          if (job->kind == JOB_WRITE || job->kind == JOB_REMOVE) {
            overlay = job;
          } else if (job->running && job->kind != JOB_PREPARE) {
            running = 1;
          }
        }
      }
      if (overlay) {
        ZxValue result = overlay_result(r, overlay);
        pthread_mutex_unlock(&s->lock);
        free(file);
        return result;
      }
      if (!running) {
        break;
      }
      pthread_cond_wait(&s->changed, &s->lock);
    }
    pthread_mutex_unlock(&s->lock);
    free(file);
  }
  return read_document(r, ns, name);
}

/* Every change replaces the file, so its identity, size and times name the state.
   Returns 0 when the state is unknown. */
static int file_version(const char *file, char *out, size_t size) {
#ifdef _WIN32
  WCHAR *wide = zx_windows_wide(file);
  WIN32_FILE_ATTRIBUTE_DATA info;
  int found = wide && GetFileAttributesExW(wide, GetFileExInfoStandard, &info);
  DWORD error = wide ? GetLastError() : ERROR_NOT_ENOUGH_MEMORY;
  free(wide);
  if (!found) {
    snprintf(out, size, "-");
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
  }
  snprintf(out, size, "%lx.%lx.%lx.%lx", info.nFileSizeHigh, info.nFileSizeLow,
           info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime);
#else
  struct stat info;
  if (stat(file, &info)) {
    snprintf(out, size, "-");
    return errno == ENOENT;
  }
  snprintf(out, size, "%llx.%llx.%llx.%lx.%llx.%lx", (unsigned long long)info.st_ino,
           (unsigned long long)info.st_size, (unsigned long long)info.st_mtim.tv_sec,
           (unsigned long)info.st_mtim.tv_nsec, (unsigned long long)info.st_ctim.tv_sec,
           (unsigned long)info.st_ctim.tv_nsec);
#endif
  return 1;
}

/* The state a read of NAME would show: this process's pending change, or the file. */
static int document_version(Storage *s, const char *ns, const char *name, char *out,
                            size_t size) {
  char *file = path(ns, name);
  if (!file) {
    return 0;
  }
  uint64_t pending = 0;
  pthread_mutex_lock(&s->lock);
  for (const Job *job = s->head; job; job = job->next) {
    if (!strcmp(job->file, file) &&
        (job->kind == JOB_WRITE || job->kind == JOB_REMOVE)) {
      pending = job->id;
    }
  }
  pthread_mutex_unlock(&s->lock);
  int known = 1;
#ifdef __linux__
  if (!pending && !recover_pending(file, -1)) {
    free(file);
    return 0;
  }
#endif
  if (pending) {
    snprintf(out, size, "W%llu", (unsigned long long)pending);
  } else {
    known = file_version(file, out, size);
  }
  free(file);
  return known;
}

static ZxValue documents_version(ZxRuntime *r, Storage *s, const char *ns,
                                 ZxValue names) {
  enum { COUNT = 8, LENGTH = 128 };

  if (names.type != ZX_ARRAY || !names.heap->length || names.heap->length > COUNT) {
    return status(r, 0);
  }
  char text[COUNT * LENGTH];
  size_t used = 0;
  for (size_t i = 0; i < names.heap->length; i++) {
    ZxValue item = names.heap->items[i];
    char *name = item.type == ZX_STRING ? zx_to_utf8(r, item) : NULL;
    char one[LENGTH - 1];
    int known = name && strlen(name) == item.heap->length &&
                document_version(s, ns, name, one, sizeof one);
    free(name);
    if (!known) {
      return status(r, 0);
    }
    used += (size_t)snprintf(text + used, sizeof text - used, i ? " %s" : "%s", one);
  }
  ZxValue keys[] = {zx_utf8(r, "ok"), zx_utf8(r, "id")};
  ZxValue values[] = {zx_boolean(1), zx_utf8(r, text)};
  return zx_object(r, keys, values, 2);
}

#ifdef __linux__
/* Counts what changed since the last call. The window was already woken. */
static void read_changes(Storage *s) {
  char buffer[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
  ssize_t bytes;
  while ((bytes = read(s->watch_fd, buffer, sizeof buffer)) > 0) {
    for (ssize_t at = 0; at < bytes;) {
      const struct inotify_event *event = (const struct inotify_event *)(buffer + at);
      for (size_t i = 0; i < s->watch_count; i++) {
        Watch *watch = &s->watches[i];
        if (watch->descriptor == event->wd || (event->mask & IN_Q_OVERFLOW)) {
          watch->count++;
          if (event->mask & (IN_IGNORED | IN_MOVE_SELF)) {
            watch->descriptor = -1;
          }
        }
      }
      at += (ssize_t)(sizeof *event + event->len);
    }
  }
}

static int watch_folder(Storage *s, const char *ns) {
  char *file = path(ns, "watch");
  /* A missing folder is created, because only an existing one can be watched. */
  int directory = file ? locked_directory(file, 1) : -1;
  int descriptor = -1;
  if (directory >= 0) {
    close(directory);
    *strrchr(file, '/') = 0;
    descriptor = inotify_add_watch(s->watch_fd, file,
                                   IN_MOVED_TO | IN_DELETE | IN_MOVE_SELF | IN_ONLYDIR);
  }
  free(file);
  return descriptor;
}

static ZxValue documents_changes(ZxRuntime *r, Storage *s, const char *ns) {
  if (s->watch_fd < 0) {
    int fd = r->wake ? inotify_init1(IN_NONBLOCK | IN_CLOEXEC) : -1;
    if (fd < 0 || r->wake(r, fd, 1)) {
      if (fd >= 0) {
        close(fd);
      }
      return status(r, 0);
    }
    s->watch_fd = fd;
  }
  read_changes(s);
  size_t i = 0;
  while (i < s->watch_count && strcmp(s->watches[i].ns, ns)) {
    i++;
  }
  if (i == WATCH_LIMIT) {
    return status(r, 0);
  }
  Watch *watch = &s->watches[i];
  if (i == s->watch_count) {
    *watch = (Watch){copy_text(ns), -1, 0};
    s->watch_count++;
  }
  if (watch->descriptor < 0) {
    watch->descriptor = watch_folder(s, ns);
    if (watch->descriptor < 0) {
      return status(r, 0);
    }
  }
  ZxValue keys[] = {zx_utf8(r, "ok"), zx_utf8(r, "count")};
  ZxValue values[] = {zx_boolean(1), zx_number(watch->count)};
  return zx_object(r, keys, values, 2);
}
#else
static ZxValue documents_changes(ZxRuntime *r, Storage *s, const char *ns) {
  (void)s;
  (void)ns;
  return status(r, 0);
}
#endif

static const char *const state_names[] = {"pending", "done", "failed", "conflict"};

static ZxValue ticket_status(ZxRuntime *r, Storage *s, ZxValue id) {
  char *text = id.type == ZX_STRING ? zx_to_utf8(r, id) : NULL;
  char *end = NULL;
  unsigned long long number =
      text && text[0] == 'W' && text[1] ? strtoull(text + 1, &end, 10) : 0;
  int valid = number && end && !*end;
  free(text);
  int state = -1;
  char hash[65] = {0};
  pthread_mutex_lock(&s->lock);
  if (valid) {
    for (const Job *job = s->head; job && state < 0; job = job->next) {
      if (job->id == number) {
        state = JOB_PENDING;
      }
    }
    for (size_t i = 0; i < SETTLED_KEEP && state < 0; i++) {
      if (s->settled_id[i] == number) {
        state = s->settled_state[i];
#ifdef __linux__
        memcpy(hash, s->hashes[i], 65);
#endif
      }
    }
  }
  pthread_mutex_unlock(&s->lock);
  if (state < 0) {
    return status(r, 0);
  }
  if (hash[0]) {
    ZxValue keys[] = {zx_utf8(r, "ok"), zx_utf8(r, "state"), zx_utf8(r, "digest")};
    ZxValue values[] = {zx_boolean(1), zx_utf8(r, state_names[state]),
                        zx_utf8(r, hash)};
    return zx_object(r, keys, values, 3);
  }
  ZxValue keys[] = {zx_utf8(r, "ok"), zx_utf8(r, "state")};
  ZxValue values[] = {zx_boolean(1), zx_utf8(r, state_names[state])};
  return zx_object(r, keys, values, 2);
}

static ZxValue discard(ZxRuntime *r, Storage *s, const char *ns, const char *prefix) {
  pthread_mutex_lock(&s->lock);
  Job **link = &s->head, *last = NULL;
  while (*link) {
    Job *job = *link;
    if (!job->running && !strcmp(job->ns, ns) &&
        !strncmp(job->name, prefix, strlen(prefix))) {
      *link = job->next;
      record(s, job->id, JOB_FAILED);
      free_job(job);
    } else {
      last = job;
      link = &job->next;
    }
  }
  s->tail = last;
  pthread_cond_broadcast(&s->changed);
  pthread_mutex_unlock(&s->lock);
  return status(r, 1);
}

static ZxValue handle_request(ZxRuntime *r, Storage *s, ZxValue request, int framed,
                              ZxValue body) {
  ZxValue op = member(r, request, "op");
  if (framed &&
      (member(r, request, "text").type != ZX_VOID ||
       (body.heap->length && !equal(op, "write") && !equal(op, "casWrite")))) {
    return status(r, 0);
  }
  if (equal(op, "ready")) {
    ZxValue keys[] = {zx_utf8(r, "ok"), zx_utf8(r, "ready")};
    ZxValue values[] = {zx_boolean(1), zx_boolean(1)};
    return zx_object(r, keys, values, 2);
  }
  if (equal(op, "status")) {
    return ticket_status(r, s, member(r, request, "id"));
  }
  ZxValue ns_value = member(r, request, "namespace"),
          name_value = member(r, request, "name");
  if (ns_value.type != ZX_STRING) {
    return status(r, 0);
  }
  char *ns = zx_to_utf8(r, ns_value);
  ZxValue result = status(r, 0);
  if (strlen(ns) == ns_value.heap->length && filename(ns)) {
    if (equal(op, "version")) {
      result = documents_version(r, s, ns, member(r, request, "names"));
    } else if (equal(op, "changes")) {
      result = documents_changes(r, s, ns);
    } else if (equal(op, "discard")) {
      ZxValue prefix = member(r, request, "prefix");
      char *text = prefix.type == ZX_STRING ? zx_to_utf8(r, prefix) : NULL;
      if (prefix.type == ZX_VOID || (text && strlen(text) == prefix.heap->length)) {
        result = discard(r, s, ns, text ? text : "");
      }
      free(text);
    } else if (name_value.type == ZX_STRING) {
      char *name = zx_to_utf8(r, name_value);
      if (strlen(name) == name_value.heap->length) {
        if (equal(op, "read")) {
          result = read_view(r, s, ns, name);
        } else {
          char *file = path(ns, name);
          if (file) {
            result = enqueue(r, s, request, op, ns, name, file, framed, body);
            free(file);
          }
        }
      }
      free(name);
    }
  }
  free(ns);
  return result;
}

static ZxValue byte_document(ZxRuntime *r, ZxValue found) {
  if (!zx_truth(member(r, found, "ok"))) {
    return status(r, 0);
  }
  int missing = zx_truth(member(r, found, "missing"));
  ZxValue text = member(r, found, "text");
  ZxValue keys[] = {zx_utf8(r, "ok"), zx_utf8(r, "missing"), zx_utf8(r, "bytes")};
  ZxValue values[] = {zx_boolean(1), zx_boolean(missing), zx_void()};
  if (missing) {
    values[2] = zx_array(r, NULL, 0);
  } else if (text.type == ZX_STRING && text.heap->length % 2 == 0) {
    size_t count = text.heap->length / 2;
    unsigned char *bytes = malloc(count ? count : 1);
    ZxValue *items = malloc((count ? count : 1) * sizeof *items);
    if (!bytes || !items) {
      zx_error("out of memory");
    }
    if (zx_hex_decode(text.heap->text, bytes, count)) {
      for (size_t i = 0; i < count; i++) {
        items[i] = zx_number(bytes[i]);
      }
      values[2] = zx_array(r, items, count);
    }
    free(items);
    free(bytes);
  }
  return zx_object(r, keys, values, 3);
}

static ZxValue hex_document(ZxRuntime *r, ZxValue bytes) {
  if (bytes.type != ZX_ARRAY || bytes.heap->length > (SIZE_MAX - 1) / 2) {
    return zx_void();
  }
  size_t count = bytes.heap->length;
  unsigned char *raw = malloc(count ? count : 1);
  char *text = malloc(count * 2 + 1);
  if (!raw || !text) {
    zx_error("out of memory");
  }
  ZxValue result = zx_void();
  size_t i = 0;
  for (; i < count; i++) {
    ZxValue item = bytes.heap->items[i];
    if (item.type != ZX_NUMBER || !(item.number >= 0 && item.number <= 255) ||
        floor(item.number) != item.number) {
      break;
    }
    raw[i] = (unsigned char)item.number;
  }
  if (i == count) {
    zx_hex_encode(raw, text, count);
    result = zx_utf8_bytes(r, text, count * 2);
  }
  free(text);
  free(raw);
  return result;
}

static ZxValue call_values(ZxRuntime *r, void *state, ZxValue request) {
  Storage *s = state;
  release_wake(r, s);
  ZxValue op = member(r, request, "op");
  if (equal(op, "ready")) {
    ZxValue keys[] = {zx_utf8(r, "ok"), zx_utf8(r, "ready"),
                      zx_utf8(r, "directDocuments"), zx_utf8(r, "directCompare")};
    ZxValue values[] = {zx_boolean(1), zx_boolean(1), zx_boolean(1), zx_boolean(1)};
    return zx_object(r, keys, values, 4);
  }
  if (equal(op, "write") || equal(op, "casWrite")) {
    /* Direct comparisons use the existing unframed byte comparison. Reject
       ambiguous requests before dispatching either representation. */
    if (equal(op, "casWrite") && member(r, request, "text").type == ZX_STRING) {
      ZxValue expected = member(r, request, "expected");
      if (member(r, request, "body").type != ZX_VOID ||
          member(r, expected, "sha256").type != ZX_VOID) {
        return status(r, 0);
      }
      return handle_request(r, s, request, 0, zx_void());
    }
    ZxValue body = member(r, request, "body");
    return body.type == ZX_STRING ? handle_request(r, s, request, 1, body)
                                  : status(r, 0);
  }
  if (equal(op, "prepareRange") || equal(op, "read") || equal(op, "version") ||
      equal(op, "changes")) {
    return handle_request(r, s, request, 0, zx_void());
  }
  int reading = equal(op, "readBytes");
  ZxValue ns_value = member(r, request, "namespace"),
          name_value = member(r, request, "name");
  if ((!reading && !equal(op, "writeBytes")) || ns_value.type != ZX_STRING ||
      name_value.type != ZX_STRING) {
    return status(r, 0);
  }
  char *ns = zx_to_utf8(r, ns_value), *name = zx_to_utf8(r, name_value);
  ZxValue result = status(r, 0);
  if (strlen(ns) == ns_value.heap->length && filename(ns) &&
      strlen(name) == name_value.heap->length) {
    if (reading) {
      result = byte_document(r, read_view(r, s, ns, name));
    } else {
      ZxValue text = hex_document(r, member(r, request, "bytes"));
      char *file = text.type == ZX_STRING ? path(ns, name) : NULL;
      if (file) {
        ZxValue key = zx_utf8(r, "text");
        result = enqueue(r, s, zx_object(r, &key, &text, 1), zx_utf8(r, "write"), ns,
                         name, file, 0, zx_void());
        free(file);
      }
    }
  }
  free(name);
  free(ns);
  return result;
}

static ZxValue call(ZxRuntime *r, void *state, ZxValue input) {
  Storage *s = state;
  release_wake(r, s);
  int framed = storage_is_frame(input);
  ZxValue body;
  ZiranJsonHostResult parsed = storage_parse(r, input, framed, &body);
  ZxValue reply =
      parsed.error ? status(r, 0) : handle_request(r, s, parsed.value, framed, body);
  body = zx_void();
  if (framed) {
    body = member(r, reply, "text");
    if (body.type == ZX_STRING) {
      reply = storage_header(r, reply);
    }
  }
  return storage_encode(r, reply, framed, body);
}

static void dispose(void *state) {
  Storage *s = state;
  flush(s);
  pthread_mutex_lock(&live_lock);
  for (size_t i = 0; i < STORAGE_LIMIT; i++) {
    if (live_storage[i] == s) {
      live_storage[i] = NULL;
    }
  }
  pthread_mutex_unlock(&live_lock);
  pthread_mutex_lock(&s->lock);
  s->stopping = 1;
  pthread_cond_broadcast(&s->changed);
  pthread_mutex_unlock(&s->lock);
  if (s->started) {
    pthread_join(s->thread, NULL);
  }
  if (s->wake_fd >= 0) {
    close(s->wake_fd);
  }
  if (s->watch_fd >= 0) {
    close(s->watch_fd);
  }
  for (size_t i = 0; i < s->watch_count; i++) {
    free(s->watches[i].ns);
  }
#ifdef __linux__
  for (size_t i = 0; i < 8; i++) {
    release_snapshot(s->prepared[i].snapshot);
  }
#endif
  pthread_cond_destroy(&s->changed);
  pthread_mutex_destroy(&s->lock);
  free(s);
}

static void flush_service(void *state) {
  flush(state);
}

void zx_storage_prepare(ZxRuntime *r, void *platform) {
  (void)platform;
  Storage *s = calloc(1, sizeof *s);
  if (!s || pthread_mutex_init(&s->lock, NULL) ||
      pthread_cond_init(&s->changed, NULL)) {
    zx_error("cannot start the storage service");
  }
  s->wake_fd = s->watch_fd = -1;
#ifdef __linux__
  s->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
#endif
  pthread_mutex_lock(&live_lock);
  size_t slot = 0;
  while (slot < STORAGE_LIMIT && live_storage[slot]) {
    slot++;
  }
  if (slot < STORAGE_LIMIT) {
    live_storage[slot] = s;
  }
  if (!flush_registered) {
    flush_registered = atexit(flush_all) == 0;
  }
  pthread_mutex_unlock(&live_lock);
  zx_register_service(r, "storage", call, s, dispose);
  zx_register_service_flush(r, "storage", flush_service);
  zx_register_value_service(r, "storage", call_values, s, NULL);
}
