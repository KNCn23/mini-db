/* The only code that talks to the operating system about files. The crash tests
 * replace it with a simulated disk (tests/fake_file.c). */
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64

#include "minidb.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <io.h>
#include <sys/locking.h>
#define FLAGS (_O_RDWR | _O_BINARY | _O_NOINHERIT)
#define LOCK_OFFSET ((int64_t)1 << 62) /* Windows locks block reads, so stay clear of the data */
#else
#include <unistd.h>
#define FLAGS (O_RDWR | O_CLOEXEC)
#endif

struct File { int fd; };

File *file_open(const char *path, bool create, bool *created) {
    *created = false;
#ifdef _WIN32
    int fd = _open(path, FLAGS);
    if (fd < 0 && errno == ENOENT && create) {
        fd = _open(path, FLAGS | _O_CREAT, _S_IREAD | _S_IWRITE);
        *created = fd >= 0;
    }
#else
    int fd = open(path, FLAGS);
    if (fd < 0 && errno == ENOENT && create) {
        fd = open(path, FLAGS | O_CREAT, 0644);
        *created = fd >= 0;
    }
#endif
    if (fd < 0) return NULL;
    File *f = malloc(sizeof *f);
    if (!f) abort();
    f->fd = fd;
    return f;
}

void file_close(File *f) {
#ifdef _WIN32
    _close(f->fd);
#else
    close(f->fd);
#endif
    free(f);
}

int file_lock(File *f) {
#ifdef _WIN32
    return _lseeki64(f->fd, LOCK_OFFSET, SEEK_SET) < 0 || _locking(f->fd, _LK_NBLCK, 1) != 0 ? -1 : 0;
#else
    struct flock l = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    return fcntl(f->fd, F_SETLK, &l) == -1 ? -1 : 0;
#endif
}

int64_t file_size(File *f) {
#ifdef _WIN32
    return _lseeki64(f->fd, 0, SEEK_END);
#else
    return lseek(f->fd, 0, SEEK_END);
#endif
}

int file_read(File *f, int64_t off, void *buf, size_t n) {
    for (char *p = buf; n > 0;) {
#ifdef _WIN32
        int got = _lseeki64(f->fd, off, SEEK_SET) < 0 ? -1 : _read(f->fd, p, (unsigned)n);
#else
        ssize_t got = pread(f->fd, p, n, (off_t)off);
        if (got < 0 && errno == EINTR) continue;
#endif
        if (got < 0) return -1;
        if (got == 0) return 1;
        p += got;
        off += got;
        n -= (size_t)got;
    }
    return 0;
}

int file_write(File *f, int64_t off, const void *buf, size_t n) {
    for (const char *p = buf; n > 0;) {
#ifdef _WIN32
        int put = _lseeki64(f->fd, off, SEEK_SET) < 0 ? -1 : _write(f->fd, p, (unsigned)n);
#else
        ssize_t put = pwrite(f->fd, p, n, (off_t)off);
        if (put < 0 && errno == EINTR) continue;
#endif
        if (put <= 0) return -1;
        p += put;
        off += put;
        n -= (size_t)put;
    }
    return 0;
}

int file_truncate(File *f, int64_t size) {
#ifdef _WIN32
    return _chsize_s(f->fd, size) == 0 ? 0 : -1;
#else
    return ftruncate(f->fd, (off_t)size);
#endif
}

int file_sync(File *f) {
#ifdef _WIN32
    return _commit(f->fd);
#else
    return fsync(f->fd);
#endif
}

int file_remove(const char *path) { return remove(path); }

int file_sync_dir(const char *path) {
#ifdef _WIN32
    (void)path; /* directories cannot be synced; NTFS journals its metadata */
    return 0;
#else
    const char *slash = strrchr(path, '/');
    size_t n = slash ? (size_t)(slash - path) + 1 : 1;
    char *dir = malloc(n + 1);
    if (!dir) abort();
    memcpy(dir, slash ? path : ".", n);
    dir[n] = '\0';
    int fd = open(dir, O_RDONLY | O_CLOEXEC);
    free(dir);
    if (fd < 0) return -1;
    int rc = fsync(fd);
    close(fd);
    return rc;
#endif
}
