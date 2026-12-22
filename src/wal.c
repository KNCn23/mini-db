/* Write-ahead log: FILE-wal, next to the database.
 *
 *   header  magic (8 bytes) | page size u32 | zero u32
 *   frame   page number u32 | commit u32 | checksum u64 | page image
 *
 * "commit" is non-zero in the last frame of a transaction. The checksum runs over
 * everything before it in the log, so the first damaged or missing frame ends
 * the usable part.
 *
 * A commit appends its pages here and syncs the log; only then may the database
 * file change, without a sync of its own. After a crash the committed frames are
 * simply written to the database again. A checkpoint syncs the database and
 * empties the log.
 *
 * Emptying must be synced before new frames are added. Otherwise a crash could
 * bring back the old log with its tail overwritten, and replaying just the start
 * of it would take pages back to older versions.
 */
#include "minidb.h"

#include <errno.h>
#include <string.h>

enum { WAL_HDR = 16, FRAME_HDR = 16, FRAME = FRAME_HDR + PAGE_SIZE };

static const uint8_t MAGIC[8] = {'m', 'd', 'b', 'w', 'a', 'l', '0', '1'};
#define SUM_SEED UINT64_C(14695981039346656037)

/* 64-bit FNV-1a */
static uint64_t sum_more(uint64_t h, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * UINT64_C(1099511628211);
    return h;
}

static uint64_t frame_sum(uint64_t h, const uint8_t *frame) {
    return sum_more(sum_more(h, frame, 8), frame + FRAME_HDR, PAGE_SIZE);
}

static void make_header(uint8_t *h) {
    memset(h, 0, WAL_HDR);
    memcpy(h, MAGIC, sizeof MAGIC);
    wr32(h + 8, PAGE_SIZE);
}

/* Creates the log if this session has not written to it yet. */
static int open_log(Pager *p) {
    Wal *w = &p->wal;
    if (w->file) return 0;
    bool created;
    w->file = file_open(w->path, true, &created);
    if (!w->file) return pager_fail(p, "cannot create '%s': %s", w->path, strerror(errno));
    if (file_truncate(w->file, 0) != 0 || file_sync(w->file) != 0 || file_sync_dir(w->path) != 0) {
        file_close(w->file);
        w->file = NULL;
        return pager_fail(p, "cannot create '%s'", w->path);
    }
    w->size = 0;
    return 0;
}

int wal_append(Pager *p, uint32_t no, const uint8_t *data, bool commit) {
    Wal *w = &p->wal;
    if (open_log(p) != 0) return -1;
    if (w->size == 0) {
        uint8_t h[WAL_HDR];
        make_header(h);
        if (file_write(w->file, 0, h, sizeof h) != 0) goto fail;
        w->size = WAL_HDR;
        w->sum = SUM_SEED;
    }
    uint8_t f[FRAME];
    wr32(f, no);
    wr32(f + 4, commit);
    memcpy(f + FRAME_HDR, data, PAGE_SIZE);
    uint64_t sum = frame_sum(w->sum, f);
    wr64(f + 8, (int64_t)sum);
    if (file_write(w->file, w->size, f, sizeof f) != 0) goto fail;
    w->size += FRAME;
    w->sum = sum;
    return 0;
fail:
    return pager_fail(p, "cannot write to '%s'", w->path);
}

int wal_sync(Pager *p) {
    return file_sync(p->wal.file) == 0 ? 0 : pager_fail(p, "cannot sync '%s'", p->wal.path);
}

int wal_truncate(Pager *p, int64_t size, uint64_t sum) {
    Wal *w = &p->wal;
    if (!w->file) return 0;
    if (file_truncate(w->file, size) != 0 || file_sync(w->file) != 0)
        return pager_fail(p, "cannot truncate '%s'", w->path);
    w->size = size;
    w->sum = sum;
    return 0;
}

void wal_close(Pager *p, bool discard) {
    if (!p->wal.file) return;
    file_close(p->wal.file);
    p->wal.file = NULL;
    if (discard) file_remove(p->wal.path);
}

int wal_recover(Pager *p) {
    Wal *w = &p->wal;
    bool created;
    File *f = file_open(w->path, false, &created);
    if (!f) return errno == ENOENT ? 0 : pager_fail(p, "cannot open '%s': %s", w->path, strerror(errno));

    uint8_t h[WAL_HDR], want[WAL_HDR], buf[FRAME];
    make_header(want);
    int rc = file_read(f, 0, h, sizeof h);
    if (rc < 0) goto fail;

    /* Find the end of the last complete commit... */
    int64_t end = 0;
    if (rc == 0 && memcmp(h, want, sizeof h) == 0) {
        uint64_t sum = SUM_SEED;
        for (int64_t off = WAL_HDR; (rc = file_read(f, off, buf, sizeof buf)) == 0;) {
            sum = frame_sum(sum, buf);
            if ((uint64_t)rd64(buf + 8) != sum) break;
            off += FRAME;
            if (rd32(buf + 4)) {
                end = off;
                p->recovered++;
            }
        }
        if (rc < 0) goto fail;
    }
    /* ...and write everything up to there to the database. Being interrupted here
     * is harmless: the log is still complete and the next attempt starts over. */
    for (int64_t off = WAL_HDR; off < end; off += FRAME)
        if (file_read(f, off, buf, sizeof buf) != 0 ||
            file_write(p->file, (int64_t)rd32(buf) * PAGE_SIZE, buf + FRAME_HDR, PAGE_SIZE) != 0)
            goto fail;
    if (end && file_sync(p->file) != 0) goto fail;
    file_close(f);
    file_remove(w->path);
    return 0;

fail:
    file_close(f);
    return pager_fail(p, "cannot recover from '%s'", w->path);
}
