/* Implements file.c in memory for the browser. Each file has two versions: what
 * the program sees and what has been synced. A power cut leaves only the latter. */
#include "mem_file.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

struct File {
    char name[32];
    bool exists;
    uint8_t *now, *disk;
    int64_t size, disk_size;
};

static File files[2]; /* the database and its log */

static File *find(const char *path) {
    for (int i = 0; i < 2; i++) {
        if (!files[i].name[0]) strncpy(files[i].name, path, sizeof files[i].name - 1);
        if (!strcmp(files[i].name, path)) return &files[i];
    }
    abort();
}

static void resize(uint8_t **d, int64_t *size, int64_t to) {
    uint8_t *p = realloc(*d, (size_t)to + 1);
    if (!p) abort();
    if (to > *size) memset(p + *size, 0, (size_t)(to - *size));
    *d = p;
    *size = to;
}

static void copy(uint8_t **to, int64_t *to_size, const uint8_t *from, int64_t size) {
    resize(to, to_size, size);
    if (size) memcpy(*to, from, (size_t)size);
}

void mem_power_cut(void) {
    for (int i = 0; i < 2; i++) copy(&files[i].now, &files[i].size, files[i].disk, files[i].disk_size);
}

void mem_format(void) {
    for (int i = 0; i < 2; i++) {
        files[i].size = files[i].disk_size = 0;
        files[i].exists = false;
    }
}

bool mem_synced(const char *path, int64_t off, int64_t n) {
    const File *f = find(path);
    return off + n <= f->disk_size && off + n <= f->size && memcmp(f->now + off, f->disk + off, (size_t)n) == 0;
}

File *file_open(const char *path, bool create, bool *created) {
    File *f = find(path);
    *created = !f->exists && create;
    if (!f->exists && !create) {
        errno = ENOENT;
        return NULL;
    }
    f->exists = true;
    return f;
}

void file_close(File *f) { (void)f; }
int file_lock(File *f) { return (void)f, 0; }
int64_t file_size(File *f) { return f->size; }

int file_read(File *f, int64_t off, void *buf, size_t n) {
    if (off + (int64_t)n > f->size) return 1;
    memcpy(buf, f->now + off, n);
    return 0;
}

int file_write(File *f, int64_t off, const void *buf, size_t n) {
    if (off + (int64_t)n > f->size) resize(&f->now, &f->size, off + (int64_t)n);
    memcpy(f->now + off, buf, n);
    return 0;
}

int file_truncate(File *f, int64_t size) {
    resize(&f->now, &f->size, size);
    return 0;
}

int file_sync(File *f) {
    copy(&f->disk, &f->disk_size, f->now, f->size);
    return 0;
}

int file_remove(const char *path) {
    File *f = find(path);
    f->size = f->disk_size = 0;
    f->exists = false;
    return 0;
}

int file_sync_dir(const char *path) { return (void)path, 0; }
