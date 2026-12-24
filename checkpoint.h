/* Native checkpoints are prepared from an open, immutable source file. Only
 * the worker touches snapshot bytes. Metadata and edits stay in the client. */
#ifndef ZX_STORAGE_CHECKPOINT_H
#define ZX_STORAGE_CHECKPOINT_H
#include "../sqlite/ziran_sqlite_journal.h"
#include <dirent.h>

static int filename(const char *name);
static int file_version(const char *file, char *out, size_t size);
static int locked_directory(char *file, int create);
static int write_document(const char *file, int directory, const char *text,
                          size_t length);

/* Keep the database and its sidecars out of the document namespace. Each
 * document has its own directory so a name can't alias another DB's WAL. */
static char *journal_path(const char *file, int create) {
  const char *slash = strrchr(file, '/');
  char *p = malloc(strlen(file) + 48);
  if (!p) {
    return NULL;
  }
  sprintf(p, "%.*s/.ziran:transactions", (int)(slash - file), file);
  for (int i = 0; i < 2; ++i) {
    struct stat st;
    if (create) {
      if (!mkdir(p, 0700)) {
        char *last = strrchr(p, '/');
        *last = 0;
        int parent = open(p, O_RDONLY | O_CLOEXEC | O_DIRECTORY);
        *last = '/';
        if (parent < 0) {
          goto error;
        }
        int synced = fsync(parent) == 0;
        close(parent);
        if (!synced) {
          goto error;
        }
      } else if (errno != EEXIST) {
        goto error;
      }
    }
    if (lstat(p, &st)) {
      goto error;
    }
    if (!S_ISDIR(st.st_mode)) {
      errno = ENOTDIR;
      goto error;
    }
    strcat(p, i == 0 ? slash : "/pending.db");
  }
#ifdef __ANDROID__
  // Android maps the trusted private files root through /data/user/0 on
  // older phones. SQLite rejects symlinks, including that platform alias.
  char *base = strrchr(p, '/');
  *base = 0;
  char *resolved = realpath(p, NULL);
  if (!resolved) {
    goto error;
  }
  free(p);
  p = malloc(strlen(resolved) + sizeof "/pending.db");
  if (p) {
    sprintf(p, "%s/pending.db", resolved);
  }
  free(resolved);
#endif
  return p;
error:
  free(p);
  return NULL;
}

/* The namespace lock serializes name checks and renames. The journal binds
 * the private temporary to its source and inode, including across a restart
 * between the snapshot rename and the document replacement. */
static int publish_generation(int dir, const char *name, const char *details) {
  char temporary[256], destination[256], random[7];
  char *end;
  errno = 0;
  unsigned long long inode = strtoull(details, &end, 16);
  if (errno || end == details || *end != ':' || strlen(end) < 9 || end[7] != ':') {
    return 0;
  }
  memcpy(random, end + 1, 6);
  random[6] = 0;
  const char *suffix = end + 8;
  if (!filename(random) || !filename(suffix) ||
      snprintf(temporary, sizeof temporary, ".checkpoint:%s:%s", name, random) >= 256 ||
      snprintf(destination, sizeof destination, "%s%s", name, suffix) >= 256) {
    return 0;
  }
  struct stat st;
  if (!fstatat(dir, destination, &st, AT_SYMLINK_NOFOLLOW)) {
    return S_ISREG(st.st_mode) && st.st_ino == inode && !fsync(dir);
  }
  if (errno != ENOENT || fstatat(dir, temporary, &st, AT_SYMLINK_NOFOLLOW) ||
      !S_ISREG(st.st_mode) || st.st_ino != inode) {
    return 0;
  }
  return !renameat(dir, temporary, dir, destination) && !fsync(dir);
}

/* If the process died after SQLite committed but before the JSON projection
 * was renamed, finish that exact edit. A newer file always wins. */
static int project_pending(const char *file, int directory, const char *db) {
  const char *name = strrchr(file, '/') + 1;
  char *version = NULL, *text = NULL, current[128];
  size_t length = 0;
  int pending = zx_journal_pending(db, name, &version, &text, &length);
  if (pending < 1) {
    return pending == 0;
  }
  int ok = zx_text_utf8_valid((const unsigned char *)text, length) &&
           file_version(file, current, sizeof current);
  char *details = strchr(version, ':');
  if (details) {
    *details++ = 0;
  }
  if (ok && !strcmp(current, version)) {
    ok = (!details || publish_generation(directory, name, details)) &&
         write_document(file, directory, text, length);
  }
  free(text);
  free(version);
  if (ok) {
    ok = !unlink(db) || errno == ENOENT;
  }
  return ok;
}

static int recover_pending(const char *file, int locked) {
  char *db = journal_path(file, 0);
  if (!db) {
    return errno == ENOENT;
  }
  struct stat info;
  if (lstat(db, &info)) {
    int absent = errno == ENOENT;
    free(db);
    return absent;
  }
  if (!S_ISREG(info.st_mode)) {
    free(db);
    return 0;
  }
  char *copy = strdup(file);
  int dir = locked >= 0 ? locked : copy ? locked_directory(copy, 0) : -1;
  free(copy);
  int ok = dir >= 0 && project_pending(file, dir, db);
  if (locked < 0 && dir >= 0) {
    close(dir);
  }
  free(db);
  return ok;
}

/* SQL commit is the durability boundary. A later projection failure leaves
 * the committed transaction available for recovery, never a failed receipt
 * for an edit which can still be observed on restart. */
static int journal_write(const char *file, int dir, const char *text, size_t length) {
  if (faccessat(dir, ".", W_OK, 0)) {
    return 0;
  }
  char version[128];
  char *db = journal_path(file, 1);
  if (!db) {
    return 0;
  }
  const char *name = strrchr(file, '/') + 1;
  int committed = file_version(file, version, sizeof version) &&
                  zx_journal_stage(db, name, version, text, length);
  if (committed && write_document(file, dir, text, length)) {
    unlink(db);
  }
  free(db);
  return committed;
}

typedef struct Snapshot {
  char *source, *destination, *temporary, *version, *prefix, *suffix;
  size_t skip, take;
  int fd;
  char digest[65];
} Snapshot;

static int commit_snapshot(Snapshot *p, int dir, const char *text, size_t length) {
  struct stat st;
  if (!p->digest[0] || !lstat(p->destination, &st) || errno != ENOENT ||
      fstat(p->fd, &st) || faccessat(dir, ".", W_OK, 0)) {
    return 0;
  }
  const char *name = strrchr(p->source, '/') + 1;
  char token[512];
  int size = snprintf(token, sizeof token, "%s:%llx:%s:%s", p->version,
                      (unsigned long long)st.st_ino, strrchr(p->temporary, ':') + 1,
                      p->destination + strlen(p->source));
  char *db = journal_path(p->source, 1);
  int committed = db && size > 0 && (size_t)size < sizeof token &&
                  zx_journal_stage(db, name, token, text, length);
  if (committed) {
    // The journal now owns the temporary, including if projection fails.
    close(p->fd);
    p->fd = -1;
    if (publish_generation(dir, name, strchr(token, ':') + 1) &&
        write_document(p->source, dir, text, length)) {
      unlink(db);
    }
  }
  free(db);
  return committed;
}

static void release_snapshot(Snapshot *p) {
  if (!p) {
    return;
  }
  if (p->fd >= 0) {
    unlink(p->temporary);
    close(p->fd);
  }
  free(p->source);
  free(p->destination);
  free(p->temporary);
  free(p->version);
  free(p->prefix);
  free(p->suffix);
  free(p);
}

static int snapshot_part(Snapshot *p, EVP_MD_CTX *hash, const char *bytes, size_t n) {
  if (!EVP_DigestUpdate(hash, bytes, n)) {
    return 0;
  }
  while (n) {
    ssize_t count = write(p->fd, bytes, n);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      return 0;
    }
    bytes += count;
    n -= count;
  }
  return 1;
}

static int same_source(Snapshot *p) {
  char version[128];
  return file_version(p->source, version, sizeof version) &&
         !strcmp(version, p->version);
}

/* Every live staging file holds an exclusive lock. After a crash the next
 * preparation removes abandoned names, without touching published files. */
static int create_staging(Snapshot *p) {
  char *copy = strdup(p->source);
  int dir = copy ? locked_directory(copy, 0) : -1;
  free(copy);
  if (dir < 0) {
    return 0;
  }
  if (!recover_pending(p->source, dir) || !same_source(p)) {
    close(dir);
    return 0;
  }
  const char *pattern = strrchr(p->temporary, '/') + 1;
  size_t fixed = strlen(pattern) - 6;
  DIR *entries = fdopendir(dir);
  if (!entries) {
    close(dir);
    return 0;
  }
  struct dirent *entry;
  while ((entry = readdir(entries))) {
    const char *name = entry->d_name;
    if (strncmp(name, pattern, fixed) || strlen(name) != fixed + 6) {
      continue;
    }
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) {
      continue;
    }
    if (!flock(fd, LOCK_EX | LOCK_NB)) {
      unlinkat(dir, name, 0);
    }
    close(fd);
  }
  p->fd = mkstemp(p->temporary);
  // Create and sync both private directory entries before the first tap.
  // A committed transaction must always have a durable staging name.
  char *db = journal_path(p->source, 1);
  int ok = db && p->fd >= 0 && !flock(p->fd, LOCK_EX | LOCK_NB) && !fsync(dir);
  free(db);
  closedir(entries);
  return ok;
}

/* Stream a UTF-8 byte range, hashing it with its new framing in one pass.
 * The source is never mutated, and streaming holds no namespace lock. */
static int prepare_snapshot(Snapshot *p) {
  if (!same_source(p)) {
    return 0;
  }
  int in = open(p->source, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (in < 0) {
    return 0;
  }
  struct stat st;
  EVP_MD_CTX *hash = EVP_MD_CTX_new();
  unsigned char bytes[32];
  unsigned used = 0;
  int ok = hash && !fstat(in, &st) && S_ISREG(st.st_mode) &&
           p->skip <= (size_t)st.st_size && p->take <= (size_t)st.st_size - p->skip &&
           lseek(in, (off_t)p->skip, SEEK_SET) >= 0 &&
           EVP_DigestInit_ex(hash, EVP_sha256(), NULL);
  if (ok) {
    ok = create_staging(p) && snapshot_part(p, hash, p->prefix, strlen(p->prefix));
  }
  char buffer[65536];
  for (size_t left = p->take; ok && left;) {
    ssize_t n = read(in, buffer, left < sizeof buffer ? left : sizeof buffer);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0 || !snapshot_part(p, hash, buffer, (size_t)n)) {
      ok = 0;
      break;
    }
    left -= (size_t)n;
  }
  if (ok) {
    ok = snapshot_part(p, hash, p->suffix, strlen(p->suffix)) &&
         EVP_DigestFinal_ex(hash, bytes, &used) && used == 32 && !fsync(p->fd) &&
         same_source(p);
  }
  if (ok) {
    storage_digest_hex(bytes, p->digest);
  }
  EVP_MD_CTX_free(hash);
  close(in);
  return ok;
}
#endif
