/* Implements file.c on a simulated disk.
 *
 * Until file_sync, writes and truncations are only pending. When the power goes,
 * every 512-byte sector of a pending write independently reaches the disk or
 * not, in no particular order. Creating or removing a name is pending in the
 * same way until file_sync_dir.
 */
#include "fake_file.h"
#include "../src/minidb.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

enum { SECTOR = 512, MAX_NAMES = 4 };

typedef struct { uint8_t *d; int64_t size; } Bytes;
typedef struct { bool truncate; int64_t off; size_t n; uint8_t *d; } Op;
typedef struct { Bytes now, disk; Op *ops; int nops; } Inode;
typedef struct { char *name; Inode *now, *disk; } Name;
struct File { Inode *i; };

static Name names[MAX_NAMES];
static uint32_t rng = 1;
static Fault fault;
static int countdown, struck;

uint32_t fake_random(void) {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

static void resize(Bytes *b, int64_t size) {
    b->d = realloc(b->d, (size_t)size + 1);
    if (!b->d) abort();
    if (size > b->size) memset(b->d + b->size, 0, (size_t)(size - b->size));
    b->size = size;
}

static void put(Bytes *b, int64_t off, const uint8_t *d, size_t n) {
    if (off + (int64_t)n > b->size) resize(b, off + (int64_t)n);
    memcpy(b->d + off, d, n);
}

static void drop_ops(Inode *i) {
    for (int k = 0; k < i->nops; k++) free(i->ops[k].d);
    free(i->ops);
    i->ops = NULL;
    i->nops = 0;
}

static void drop_inode(Inode *i) {
    if (!i) return;
    drop_ops(i);
    free(i->now.d);
    free(i->disk.d);
    free(i);
}

void fake_reset(uint32_t seed) {
    for (int k = 0; k < MAX_NAMES; k++) {
        if (names[k].now != names[k].disk) drop_inode(names[k].now);
        drop_inode(names[k].disk);
        free(names[k].name);
        names[k] = (Name){0};
    }
    rng = seed * 2654435761u | 1;
    fault = FAULT_NONE;
    struck = 0;
}

void fake_arm(Fault kind, int after_ops) {
    fault = kind;
    countdown = after_ops;
    struck = 0;
}

int fake_struck(void) { return struck; }
int fake_power_is_off(void) { return struck && fault == FAULT_POWER; }

/* Every operation passes here; true means that it fails. */
static bool fails(void) {
    if (fault == FAULT_NONE || --countdown > 0) return false;
    struck++;
    if (fault == FAULT_ONCE) fault = FAULT_NONE;
    errno = EIO;
    return true;
}

void fake_power_cycle(void) {
    fault = FAULT_NONE;
    for (int k = 0; k < MAX_NAMES; k++) {
        Name *n = &names[k];
        if (n->now != n->disk) {
            if (fake_random() % 2) {
                drop_inode(n->disk);
                n->disk = n->now;
            } else {
                drop_inode(n->now);
                n->now = n->disk;
            }
        }
        Inode *i = n->disk;
        if (!i) continue;
        static const uint32_t odds[] = {0, 10, 50, 90, 100};
        uint32_t chance = odds[fake_random() % 5];
        for (int o = 0; o < i->nops; o++) {
            Op *op = &i->ops[o];
            if (op->truncate) {
                if (fake_random() % 100 < chance) resize(&i->disk, op->off);
                continue;
            }
            for (size_t at = 0; at < op->n;) {
                size_t len = SECTOR - (size_t)((op->off + (int64_t)at) % SECTOR);
                if (len > op->n - at) len = op->n - at;
                if (fake_random() % 100 < chance) put(&i->disk, op->off + (int64_t)at, op->d + at, len);
                at += len;
            }
        }
        drop_ops(i);
        resize(&i->now, i->disk.size);
        if (i->disk.size) memcpy(i->now.d, i->disk.d, (size_t)i->disk.size);
    }
}

static Name *find(const char *path) {
    for (int k = 0; k < MAX_NAMES; k++) {
        if (!names[k].name) {
            names[k].name = malloc(strlen(path) + 1);
            if (!names[k].name) abort();
            strcpy(names[k].name, path);
        }
        if (!strcmp(names[k].name, path)) return &names[k];
    }
    abort();
}

static Op *pend(Inode *i) {
    if (i->nops % 64 == 0) i->ops = realloc(i->ops, sizeof *i->ops * (size_t)(i->nops + 64));
    if (!i->ops) abort();
    i->ops[i->nops] = (Op){0};
    return &i->ops[i->nops++];
}

File *file_open(const char *path, bool create, bool *created) {
    *created = false;
    if (fails()) return NULL;
    Name *n = find(path);
    if (!n->now) {
        if (!create) {
            errno = ENOENT;
            return NULL;
        }
        n->now = calloc(1, sizeof *n->now);
        *created = true;
    }
    File *f = malloc(sizeof *f);
    if (!f || !n->now) abort();
    f->i = n->now;
    return f;
}

void file_close(File *f) { free(f); }
int file_lock(File *f) { return (void)f, fails() ? -1 : 0; }
int64_t file_size(File *f) { return fails() ? -1 : f->i->now.size; }

int file_read(File *f, int64_t off, void *buf, size_t n) {
    if (fails()) return -1;
    if (off + (int64_t)n > f->i->now.size) return 1;
    memcpy(buf, f->i->now.d + off, n);
    return 0;
}

int file_write(File *f, int64_t off, const void *buf, size_t n) {
    bool failed = fails();
    if (failed && struck > 1) return -1; /* power is already off */
    if (failed) n = fake_random() % (n + 1); /* the failing write gets only so far */
    if (n) {
        Op *op = pend(f->i);
        op->off = off;
        op->n = n;
        op->d = malloc(n);
        if (!op->d) abort();
        memcpy(op->d, buf, n);
        put(&f->i->now, off, buf, n);
    }
    return failed ? -1 : 0;
}

int file_truncate(File *f, int64_t size) {
    if (fails()) return -1;
    Op *op = pend(f->i);
    op->truncate = true;
    op->off = size;
    resize(&f->i->now, size);
    return 0;
}

int file_sync(File *f) {
    if (fails()) return -1;
    Inode *i = f->i;
    for (int o = 0; o < i->nops; o++) {
        if (i->ops[o].truncate) resize(&i->disk, i->ops[o].off);
        else put(&i->disk, i->ops[o].off, i->ops[o].d, i->ops[o].n);
    }
    drop_ops(i);
    return 0;
}

int file_remove(const char *path) {
    if (fails()) return -1;
    Name *n = find(path);
    if (!n->now) return -1;
    if (n->now != n->disk) drop_inode(n->now);
    n->now = NULL;
    return 0;
}

int file_sync_dir(const char *path) {
    (void)path;
    if (fails()) return -1;
    for (int k = 0; k < MAX_NAMES; k++)
        if (names[k].now != names[k].disk) {
            drop_inode(names[k].disk);
            names[k].disk = names[k].now;
        }
    return 0;
}
