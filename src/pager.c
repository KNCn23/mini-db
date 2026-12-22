/* Pager: caches fixed-size pages of the database file.
 *
 * Page 0 is the file header; every other page belongs to a B+tree or to the list
 * of free pages (byte 0: type 3, bytes 8..11: next free page). Dirty pages
 * are never evicted ("no-steal"), so nothing reaches the disk before commit and
 * a rollback simply forgets the dirty frames. A commit goes through the
 * write-ahead log (wal.c) first.
 *
 * A statement that fails inside a transaction must not take the earlier ones with
 * it, so the first time it touches a page that is dirty already, the page is
 * copied.
 */
#include "minidb.h"

#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

enum { FREE_PAGE = 3 }; /* btree.c uses types 1 and 2 */

static const uint8_t MAGIC[8] = {'m', 'i', 'n', 'i', 'd', 'b', '0', '1'};

int pager_fail(Pager *p, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(p->err, sizeof p->err, fmt, ap);
    va_end(ap);
    return -1;
}

static int read_page(Pager *p, uint32_t no, uint8_t *buf) {
    if (file_read(p->file, (int64_t)no * PAGE_SIZE, buf, PAGE_SIZE) != 0)
        return pager_fail(p, "cannot read page %u", no);
    p->reads++;
    return 0;
}

static int write_page(Pager *p, uint32_t no, const uint8_t *buf) {
    if (file_write(p->file, (int64_t)no * PAGE_SIZE, buf, PAGE_SIZE) != 0)
        return pager_fail(p, "cannot write page %u", no);
    p->writes++;
    return 0;
}

/* Unlinks and frees the frame that *link points at. */
static void drop(Pager *p, Frame **link) {
    Frame *f = *link;
    *link = f->hnext;
    free(f->undo);
    free(f);
    p->nframes--;
}

/* Evicts the least recently used clean frame; false if there is none. */
static bool evict_one(Pager *p) {
    Frame **best = NULL;
    for (int b = 0; b < PAGER_BUCKETS; b++)
        for (Frame **l = &p->buckets[b]; *l; l = &(*l)->hnext)
            if (!(*l)->pins && !(*l)->dirty && (!best || (*l)->used < (*best)->used)) best = l;
    if (best) drop(p, best);
    return best != NULL;
}

static Frame *new_frame(Pager *p, uint32_t no) {
    if (p->nframes >= p->cache_limit) evict_one(p); /* all dirty or pinned: grow instead */
    Frame *f = calloc(1, sizeof *f);
    if (!f) {
        pager_fail(p, "out of memory");
        return NULL;
    }
    f->no = no;
    f->pins = 1;
    f->used = ++p->clock;
    f->hnext = p->buckets[no % PAGER_BUCKETS];
    p->buckets[no % PAGER_BUCKETS] = f;
    p->nframes++;
    return f;
}

/* True if the file has content that mini-db did not write. Zeros are fine: a
 * crash can leave them where the header has not arrived yet. */
static bool is_foreign(File *f) {
    static const uint8_t zeros[sizeof MAGIC];
    uint8_t h[sizeof MAGIC];
    return file_read(f, 0, h, sizeof h) != 0 ||
           (memcmp(h, MAGIC, sizeof h) != 0 && memcmp(h, zeros, sizeof h) != 0);
}

int pager_open(Pager *p, const char *path, size_t cache_limit, bool *created) {
    memset(p, 0, sizeof *p);
    p->cache_limit = cache_limit;

    p->file = file_open(path, true, created);
    if (!p->file) return pager_fail(p, "cannot open '%s': %s", path, strerror(errno));
    if (file_lock(p->file) != 0) {
        pager_fail(p, "'%s' is in use by another process", path);
        goto fail;
    }
    size_t n = strlen(path);
    p->wal.path = malloc(n + 5);
    if (!p->wal.path) {
        pager_fail(p, "out of memory");
        goto fail;
    }
    memcpy(p->wal.path, path, n);
    memcpy(p->wal.path + n, "-wal", 5);

    int64_t size = file_size(p->file);
    if (size < 0) {
        pager_fail(p, "cannot determine the size of '%s'", path);
        goto fail;
    }
    if (size == 0) { /* new, or its creation never finished: a log would be stale */
        *created = true;
        p->page_count = p->stmt_count = 1;
        file_remove(p->wal.path);
        if (file_sync_dir(path) != 0) {
            pager_fail(p, "cannot create '%s'", path);
            goto fail;
        }
        return 0;
    }
    if (is_foreign(p->file)) {
        pager_fail(p, "'%s' is not a mini-db file", path);
        goto fail;
    }
    if (wal_recover(p) != 0) goto fail;

    uint8_t h[PAGE_SIZE];
    size = file_size(p->file);
    if (size < PAGE_SIZE || read_page(p, 0, h) != 0 || memcmp(h, MAGIC, sizeof MAGIC) != 0) {
        pager_fail(p, "'%s' is not a mini-db file", path);
        goto fail;
    }
    p->page_count = p->stmt_count = p->committed_count = rd32(h + 12);
    p->catalog_root = rd32(h + 16);
    p->free_head = p->stmt_free = p->committed_free = rd32(h + 20);
    if (rd32(h + 8) != PAGE_SIZE || p->catalog_root == 0 || p->catalog_root >= p->page_count ||
        p->free_head >= p->page_count) {
        pager_fail(p, "'%s' has a corrupt header", path);
        goto fail;
    }
    if (size / PAGE_SIZE < p->page_count) {
        pager_fail(p, "'%s' is truncated", path);
        goto fail;
    }
    return 0;

fail:
    file_close(p->file);
    p->file = NULL;
    free(p->wal.path);
    p->wal.path = NULL;
    return -1;
}

void pager_close(Pager *p) {
    pager_rollback(p);
    for (int b = 0; b < PAGER_BUCKETS; b++)
        while (p->buckets[b]) drop(p, &p->buckets[b]);
    if (p->file) {
        /* The log may only go once the database file is safely on disk. */
        bool clean = !p->broken && (!p->wal.file || file_sync(p->file) == 0);
        wal_close(p, clean);
        file_close(p->file);
    }
    p->file = NULL;
    free(p->wal.path);
    p->wal.path = NULL;
}

static int refuse(Pager *p) {
    return pager_fail(p, "a write to disk failed; reopen the database to recover");
}

Frame *pager_get(Pager *p, uint32_t no) {
    if (p->broken) {
        refuse(p);
        return NULL;
    }
    if (no == 0 || no >= p->page_count) {
        pager_fail(p, "corrupt database: reference to page %u", no);
        return NULL;
    }
    for (Frame *f = p->buckets[no % PAGER_BUCKETS]; f; f = f->hnext)
        if (f->no == no) {
            f->pins++;
            f->used = ++p->clock;
            return f;
        }
    Frame *f = new_frame(p, no);
    if (f && read_page(p, no, f->data) != 0) {
        drop(p, &p->buckets[no % PAGER_BUCKETS]); /* new frames are linked at the head */
        return NULL;
    }
    return f;
}

/* Pins the free page no and returns its successor in *next. */
static Frame *get_free(Pager *p, uint32_t no, uint32_t *next) {
    Frame *f = pager_get(p, no);
    if (f && f->data[0] != FREE_PAGE) {
        pager_fail(p, "corrupt database: page %u in the free list is in use", no);
        pager_unpin(f);
        return NULL;
    }
    if (f) *next = rd32(f->data + 8);
    return f;
}

Frame *pager_alloc(Pager *p) {
    if (p->free_head) {
        uint32_t next;
        Frame *f = get_free(p, p->free_head, &next);
        if (!f) return NULL;
        if (pager_touch(p, f) != 0) {
            pager_unpin(f);
            return NULL;
        }
        memset(f->data, 0, PAGE_SIZE);
        f->checked = true;
        p->free_head = next;
        return f;
    }
    if (p->page_count == UINT32_MAX) {
        pager_fail(p, "database is full");
        return NULL;
    }
    Frame *f = new_frame(p, p->page_count);
    if (!f) return NULL;
    p->page_count++;
    f->checked = true;
    pager_touch(p, f); /* cannot fail: a clean page needs no copy */
    return f;
}

int pager_free(Pager *p, Frame *f) {
    if (pager_touch(p, f) != 0) return -1;
    memset(f->data, 0, PAGE_SIZE);
    f->data[0] = FREE_PAGE;
    wr32(f->data + 8, p->free_head);
    f->checked = false; /* not a b-tree page any more */
    p->free_head = f->no;
    return 0;
}

int pager_count_free(Pager *p, uint32_t *n) {
    *n = 0;
    for (uint32_t no = p->free_head; no;) {
        if (++*n >= p->page_count) return pager_fail(p, "corrupt database: cycle in the free list");
        Frame *f = get_free(p, no, &no);
        if (!f) return -1;
        pager_unpin(f);
    }
    return 0;
}

void pager_unpin(Frame *f) { f->pins--; }

int pager_touch(Pager *p, Frame *f) {
    if (f->touched) return 0;
    if (f->dirty) {
        f->undo = malloc(PAGE_SIZE);
        if (!f->undo) return pager_fail(p, "out of memory");
        memcpy(f->undo, f->data, PAGE_SIZE);
    }
    f->dirty = f->touched = true;
    f->tnext = p->touched;
    p->touched = f;
    return 0;
}

/* Takes the next page off the list of touched ones; NULL when it is empty. */
static Frame *next_touched(Pager *p) {
    Frame *f = p->touched;
    if (f) {
        p->touched = f->tnext;
        f->touched = false;
    }
    return f;
}

void pager_end_stmt(Pager *p) {
    for (Frame *f; (f = next_touched(p));) {
        free(f->undo);
        f->undo = NULL;
    }
    p->stmt_count = p->page_count;
    p->stmt_free = p->free_head;
}

void pager_undo_stmt(Pager *p) {
    for (Frame *f; (f = next_touched(p));) {
        if (f->undo) {
            memcpy(f->data, f->undo, PAGE_SIZE);
            free(f->undo);
            f->undo = NULL;
            f->checked = false; /* the page may have changed its role */
        } else { /* new, or unchanged on disk */
            Frame **l = &p->buckets[f->no % PAGER_BUCKETS];
            while (*l != f) l = &(*l)->hnext;
            drop(p, l);
        }
    }
    p->page_count = p->stmt_count;
    p->free_head = p->stmt_free;
}

/* Adds every changed page to the log, marking the last one as the commit. */
static int log_changes(Pager *p, const uint8_t *header, size_t left) {
    for (int b = 0; b < PAGER_BUCKETS; b++)
        for (Frame *f = p->buckets[b]; f; f = f->hnext)
            if (f->dirty && wal_append(p, f->no, f->data, --left == 0) != 0) return -1;
    return header ? wal_append(p, 0, header, true) : 0;
}

int pager_commit(Pager *p) {
    if (p->broken) return refuse(p);
    pager_end_stmt(p);
    uint8_t h[PAGE_SIZE] = {0};
    bool changed = p->page_count != p->committed_count || p->free_head != p->committed_free;
    const uint8_t *header = changed ? h : NULL;
    memcpy(h, MAGIC, sizeof MAGIC);
    wr32(h + 8, PAGE_SIZE);
    wr32(h + 12, p->page_count);
    wr32(h + 16, p->catalog_root);
    wr32(h + 20, p->free_head);
    size_t changes = header != NULL;
    for (int b = 0; b < PAGER_BUCKETS; b++)
        for (Frame *f = p->buckets[b]; f; f = f->hnext) changes += f->dirty;
    if (changes == 0) return 0;

    int64_t old_size = p->wal.size;
    uint64_t old_sum = p->wal.sum;
    if (log_changes(p, header, changes) != 0) {
        /* For example a full disk. Cut the log back and only this commit fails. */
        char why[sizeof p->err];
        memcpy(why, p->err, sizeof why);
        if (wal_truncate(p, old_size, old_sum) != 0) p->broken = true;
        memcpy(p->err, why, sizeof why);
        return -1;
    }
    if (wal_sync(p) != 0) {
        p->broken = true; /* no telling what is on disk */
        return -1;
    }

    /* The transaction is durable now. If anything below fails, the log still has
     * it: report success, and let reopening repair the database file. */
    for (int b = 0; b < PAGER_BUCKETS; b++)
        for (Frame *f = p->buckets[b]; f; f = f->hnext)
            if (f->dirty) {
                if (write_page(p, f->no, f->data) != 0) p->broken = true;
                f->dirty = false;
            }
    if (header && write_page(p, 0, header) != 0) p->broken = true;
    p->committed_count = p->page_count;
    p->committed_free = p->free_head;
    while (p->nframes > p->cache_limit && evict_one(p)) {}
    if (!p->broken && p->wal.size > WAL_LIMIT) pager_checkpoint(p);
    return 0;
}

int pager_checkpoint(Pager *p) {
    if (p->broken) return refuse(p);
    if (file_sync(p->file) != 0) {
        p->broken = true;
        return pager_fail(p, "cannot sync the database file");
    }
    if (wal_truncate(p, 0, 0) != 0) {
        p->broken = true;
        return -1;
    }
    return 0;
}

void pager_rollback(Pager *p) {
    for (int b = 0; b < PAGER_BUCKETS; b++)
        for (Frame **l = &p->buckets[b]; *l;) {
            if ((*l)->dirty) drop(p, l);
            else l = &(*l)->hnext;
        }
    p->touched = NULL;
    p->page_count = p->stmt_count = p->committed_count;
    p->free_head = p->stmt_free = p->committed_free;
}
