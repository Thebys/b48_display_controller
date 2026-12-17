/* SQLite VFS for ESP-IDF on top of the stdio/VFS layer (used with LittleFS).
 *
 * Derived from siara-cc/esp32-idf-sqlite3 (itself based on the nodemcu esp8266 VFS and SQLite's test_demovfs.c),
 * with fixes that upstream does not have (see BUGS.md, siara-cc/esp32-idf-sqlite3#40). Do not replace with upstream.
 *
 * Durability model: the database is used with PRAGMA journal_mode=MEMORY (SQLite's own in-memory journal) and
 * synchronous=EXTRA. LittleFS is copy-on-write: data written to a file becomes visible atomically when the file is
 * synced, so each transaction's single xSync of the database file is an atomic commit. A power loss before the sync
 * leaves the previous committed state.
 *
 * Differences from upstream:
 *  - esp32_Access() checks existence with fopen() instead of stat(): stat() is missing from the binary when ESP-IDF
 *    is built with CONFIG_VFS_SUPPORT_DIR=n, which made the VFS believe the database did not exist.
 *  - esp32_Open() creates missing files with open(O_CREAT) and never uses the truncating fopen("w+").
 *  - esp32_Read() zero-fills short reads as required by the VFS contract.
 *  - esp32_Sync() reports fflush()/fsync() failures.
 *  - The hand-written in-memory journal and the shox96 compression functions were removed.
 */

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <esp_random.h>
#include <rom/ets_sys.h>
#include <sqlite3.h>

#undef dbg_printf
// #define dbg_printf(...) printf(__VA_ARGS__)
#define dbg_printf(...)

#define ESP32_MAX_PATHNAME 100
/* Flash sector size, a hardware constant on all ESP32 variants (avoids depending on the spi_flash component). */
#define ESP32_SECTOR_SIZE 4096

typedef struct esp32_file {
  sqlite3_file base;
  FILE *fd;
  char name[ESP32_MAX_PATHNAME];
} esp32_file;

/* --- File methods --- */

static int esp32_Close(sqlite3_file *id) {
  esp32_file *file = (esp32_file *) id;
  int rc = fclose(file->fd);
  dbg_printf("esp32_Close: %s %d\n", file->name, rc);
  return rc ? SQLITE_IOERR_CLOSE : SQLITE_OK;
}

static int esp32_Read(sqlite3_file *id, void *buffer, int amount, sqlite3_int64 offset) {
  esp32_file *file = (esp32_file *) id;
  /* LittleFS allows seeking past the end of the file, so a failed seek is a real I/O error (e.g. the flush of
  ** buffered writes inside fseek() failed). It must not be reported as a short read: SQLite treats that as success
  ** and would use a zero-filled page. */
  if (fseek(file->fd, (long) offset, SEEK_SET) != 0)
    return SQLITE_IOERR_READ;
  clearerr(file->fd); /* The error flag is sticky; only this read should decide */
  size_t n_read = fread(buffer, 1, amount, file->fd);
  if (n_read == (size_t) amount)
    return SQLITE_OK;
  /* The VFS contract requires the unread part of a short read to be zero-filled. */
  memset((char *) buffer + n_read, 0, amount - n_read);
  return ferror(file->fd) ? SQLITE_IOERR_READ : SQLITE_IOERR_SHORT_READ;
}

static int esp32_Write(sqlite3_file *id, const void *buffer, int amount, sqlite3_int64 offset) {
  esp32_file *file = (esp32_file *) id;
  if (fseek(file->fd, (long) offset, SEEK_SET) != 0)
    return SQLITE_IOERR_SEEK;
  if (fwrite(buffer, 1, amount, file->fd) != (size_t) amount)
    return SQLITE_IOERR_WRITE;
  return SQLITE_OK;
}

static int esp32_Truncate(sqlite3_file *id, sqlite3_int64 bytes) {
  esp32_file *file = (esp32_file *) id;
  /* Flush buffered writes first, otherwise they could land beyond the new end of the file. */
  if (fflush(file->fd) != 0 || ftruncate(fileno(file->fd), (off_t) bytes) != 0)
    return SQLITE_IOERR_TRUNCATE;
  return SQLITE_OK;
}

static int esp32_Sync(sqlite3_file *id, int flags) {
  esp32_file *file = (esp32_file *) id;
  /* fflush() moves stdio's buffer into LittleFS, fsync() commits it atomically to flash. */
  if (fflush(file->fd) != 0 || fsync(fileno(file->fd)) != 0) {
    dbg_printf("esp32_Sync: %s failed\n", file->name);
    return SQLITE_IOERR_FSYNC;
  }
  return SQLITE_OK;
}

static int esp32_FileSize(sqlite3_file *id, sqlite3_int64 *size) {
  esp32_file *file = (esp32_file *) id;
  struct stat st;
  /* Flush first so that fstat() sees data still sitting in the stdio buffer. */
  if (fflush(file->fd) != 0 || fstat(fileno(file->fd), &st) != 0)
    return SQLITE_IOERR_FSTAT;
  *size = st.st_size;
  return SQLITE_OK;
}

/* Single connection with locking_mode=EXCLUSIVE: no file locking needed. */
static int esp32_Lock(sqlite3_file *id, int lock_type) { return SQLITE_OK; }
static int esp32_Unlock(sqlite3_file *id, int lock_type) { return SQLITE_OK; }
static int esp32_CheckReservedLock(sqlite3_file *id, int *result) {
  *result = 0;
  return SQLITE_OK;
}
static int esp32_FileControl(sqlite3_file *id, int op, void *arg) { return SQLITE_NOTFOUND; }
static int esp32_SectorSize(sqlite3_file *id) { return ESP32_SECTOR_SIZE; }
static int esp32_DeviceCharacteristics(sqlite3_file *id) { return 0; }

static const sqlite3_io_methods esp32IoMethods = {
    1,
    esp32_Close,
    esp32_Read,
    esp32_Write,
    esp32_Truncate,
    esp32_Sync,
    esp32_FileSize,
    esp32_Lock,
    esp32_Unlock,
    esp32_CheckReservedLock,
    esp32_FileControl,
    esp32_SectorSize,
    esp32_DeviceCharacteristics,
};

/* --- VFS methods --- */

static int esp32_Open(sqlite3_vfs *vfs, const char *path, sqlite3_file *id, int flags, int *outflags) {
  esp32_file *file = (esp32_file *) id;
  /* pMethods must be NULL on failure, as required by the VFS contract. */
  memset(file, 0, sizeof(esp32_file));
  if (path == NULL)
    return SQLITE_IOERR;
  strncpy(file->name, path, ESP32_MAX_PATHNAME - 1);

  const int read_only = (flags & SQLITE_OPEN_READONLY) != 0;
  file->fd = fopen(path, read_only ? "r" : "r+");
  if (file->fd == NULL && !read_only && (flags & SQLITE_OPEN_CREATE)) {
    /* Never use fopen("w+") here: it truncates, so a transient "r+" failure (e.g. too many open files) on an
    ** existing database would wipe it (BUGS.md BUG-001). O_CREAT without O_TRUNC creates a missing file and leaves
    ** an existing one intact. */
    int fd = open(path, O_RDWR | O_CREAT, 0644);
    if (fd >= 0) {
      file->fd = fdopen(fd, "r+");
      if (file->fd == NULL)
        close(fd);
    }
  }
  if (file->fd == NULL)
    return SQLITE_CANTOPEN;

  file->base.pMethods = &esp32IoMethods;
  if (outflags)
    *outflags = read_only ? (flags | SQLITE_OPEN_READONLY) : flags;
  dbg_printf("esp32_Open: %s OK\n", path);
  return SQLITE_OK;
}

static int esp32_Delete(sqlite3_vfs *vfs, const char *path, int sync_dir) {
  return remove(path) == 0 ? SQLITE_OK : SQLITE_IOERR_DELETE;
}

static int esp32_Access(sqlite3_vfs *vfs, const char *path, int flags, int *result) {
  /* fopen() instead of stat(): stat() may be absent when CONFIG_VFS_SUPPORT_DIR=n, and treating its failure as
  ** "file does not exist" is how databases used to get truncated. SQLITE_ACCESS_READWRITE is only used for the
  ** temp_store_directory pragma, which is not relevant here. */
  FILE *f = fopen(path, "r");
  *result = (f != NULL);
  if (f)
    fclose(f);
  return SQLITE_OK;
}

static int esp32_FullPathname(sqlite3_vfs *vfs, const char *path, int len, char *fullpath) {
  strncpy(fullpath, path, len);
  fullpath[len - 1] = '\0';
  return SQLITE_OK;
}

static void *esp32_DlOpen(sqlite3_vfs *vfs, const char *path) { return NULL; }
static void esp32_DlError(sqlite3_vfs *vfs, int len, char *errmsg) {}
static void (*esp32_DlSym(sqlite3_vfs *vfs, void *handle, const char *symbol))(void) { return NULL; }
static void esp32_DlClose(sqlite3_vfs *vfs, void *handle) {}

static int esp32_Randomness(sqlite3_vfs *vfs, int len, char *buffer) {
  esp_fill_random(buffer, len);
  return len;
}

static int esp32_Sleep(sqlite3_vfs *vfs, int microseconds) {
  ets_delay_us(microseconds);
  return microseconds;
}

static int esp32_CurrentTime(sqlite3_vfs *vfs, double *result) {
  *result = time(NULL) / 86400.0 + 2440587.5; /* Julian day */
  return SQLITE_OK;
}

static sqlite3_vfs esp32Vfs = {
    1,                       // iVersion
    sizeof(esp32_file),      // szOsFile
    ESP32_MAX_PATHNAME + 1,  // mxPathname
    NULL,                    // pNext
    "esp32",                 // zName
    NULL,                    // pAppData
    esp32_Open,
    esp32_Delete,
    esp32_Access,
    esp32_FullPathname,
    esp32_DlOpen,
    esp32_DlError,
    esp32_DlSym,
    esp32_DlClose,
    esp32_Randomness,
    esp32_Sleep,
    esp32_CurrentTime,
    NULL,  // xGetLastError
};

int sqlite3_os_init(void) { return sqlite3_vfs_register(&esp32Vfs, 1); }

int sqlite3_os_end(void) { return SQLITE_OK; }
