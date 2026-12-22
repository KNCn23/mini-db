/* Pager: caches fixed-size pages of the database file.
 *
 * Page 0 is the file header; every other page belongs to a B+tree. Dirty pages
 * are never evicted ("no-steal"), so nothing reaches the file before commit and
 * a failed statement is undone by simply forgetting its dirty frames.
 */
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64

#include "minidb.h"

#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#define seek64(f, off, wh) _fseeki64(f, off, wh)
#define tell64(f) _ftelli64(f)
#define sync_file(f) _commit(_fileno(f))
#else
#include <sys/types.h>
#include <unistd.h>
#define seek64(f, off, wh) fseeko(f, (off_t)(off), wh)
#define tell64(f) ((int64_t)ftello(f))
#define sync_file(f) fsync(fileno(f))
#endif

static const uint8_t MAGIC[8] = {'m', 'i', 'n', 'i', 'd', 'b', '0', '1'};

int pager_fail(Pager *p, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(p->err, sizeof p->err, fmt, ap);
    va_end(ap);
    return -1;
}

static int read_page(Pager *p, uint32_t no, uint8_t *buf) {
    if (seek64(p->file, (int64_t)no * PAGE_SIZE, SEEK_SET) != 0 ||
        fread(buf, PAGE_SIZE, 1, p->file) != 1)
        return pager_fail(p, "cannot read page %u", no);
    p->reads++;
    return 0;
}

static int write_page(Pager *p, uint32_t no, const uint8_t *buf) {
    if (seek64(p->file, (int64_t)no * PAGE_SIZE, SEEK_SET) != 0 ||
        fwrite(buf, PAGE_SIZE, 1, p->file) != 1)
        return pager_fail(p, "cannot write page %u", no);
    p->writes++;
    return 0;
}

/* Unlinks and frees the frame that *link points at. */
static void drop(Pager *p, Frame **link) {
    Frame *f = *link;
    *link = f->hnext;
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

int pager_open(Pager *p, const char *path, size_t cache_limit, bool *created) {
    memset(p, 0, sizeof *p);
    p->cache_limit = cache_limit;
    *created = false;

    p->file = fopen(path, "r+b");
    if (!p->file && errno == ENOENT) p->file = fopen(path, "w+b");
    if (!p->file) return pager_fail(p, "cannot open '%s': %s", path, strerror(errno));

    int64_t size = -1;
    if (seek64(p->file, 0, SEEK_END) == 0) size = tell64(p->file);
    if (size < 0) {
        pager_fail(p, "cannot determine the size of '%s'", path);
        goto fail;
    }
    if (size == 0) {
        p->page_count = 1;
        *created = true;
        return 0;
    }

    uint8_t h[PAGE_SIZE];
    if (size < PAGE_SIZE || read_page(p, 0, h) != 0 || memcmp(h, MAGIC, sizeof MAGIC) != 0) {
        pager_fail(p, "'%s' is not a mini-db file", path);
        goto fail;
    }
    p->page_count = p->committed_count = rd32(h + 12);
    p->catalog_root = rd32(h + 16);
    if (rd32(h + 8) != PAGE_SIZE || p->catalog_root == 0 || p->catalog_root >= p->page_count) {
        pager_fail(p, "'%s' has a corrupt header", path);
        goto fail;
    }
    if (size / PAGE_SIZE < p->page_count) {
        pager_fail(p, "'%s' is truncated", path);
        goto fail;
    }
    return 0;

fail:
    fclose(p->file);
    p->file = NULL;
    return -1;
}

void pager_close(Pager *p) {
    pager_rollback(p);
    for (int b = 0; b < PAGER_BUCKETS; b++)
        while (p->buckets[b]) drop(p, &p->buckets[b]);
    if (p->file) {
        sync_file(p->file);
        fclose(p->file);
    }
    p->file = NULL;
}

Frame *pager_get(Pager *p, uint32_t no) {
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

Frame *pager_alloc(Pager *p) {
    if (p->page_count == UINT32_MAX) {
        pager_fail(p, "database is full");
        return NULL;
    }
    Frame *f = new_frame(p, p->page_count);
    if (!f) return NULL;
    p->page_count++;
    f->dirty = f->checked = true;
    return f;
}

void pager_unpin(Frame *f) { f->pins--; }

int pager_commit(Pager *p) {
    if (p->broken) return pager_fail(p, "database is unusable after a failed write");
    for (int b = 0; b < PAGER_BUCKETS; b++)
        for (Frame *f = p->buckets[b]; f; f = f->hnext)
            if (f->dirty) {
                if (write_page(p, f->no, f->data) != 0) goto fail;
                f->dirty = false;
            }
    /* The header goes last. This is not crash-safe: that needs the write-ahead log. */
    if (p->page_count != p->committed_count) {
        uint8_t h[PAGE_SIZE] = {0};
        memcpy(h, MAGIC, sizeof MAGIC);
        wr32(h + 8, PAGE_SIZE);
        wr32(h + 12, p->page_count);
        wr32(h + 16, p->catalog_root);
        if (write_page(p, 0, h) != 0) goto fail;
    }
    if (fflush(p->file) != 0) {
        pager_fail(p, "cannot flush the database file: %s", strerror(errno));
        goto fail;
    }
    p->committed_count = p->page_count;
    while (p->nframes > p->cache_limit && evict_one(p)) {}
    return 0;

fail:
    p->broken = true;
    return -1;
}

void pager_rollback(Pager *p) {
    for (int b = 0; b < PAGER_BUCKETS; b++)
        for (Frame **l = &p->buckets[b]; *l;) {
            if ((*l)->dirty) drop(p, l);
            else l = &(*l)->hnext;
        }
    p->page_count = p->committed_count;
}
