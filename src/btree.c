/* B+tree with 64-bit integer keys and variable-length payloads.
 *
 * Page layout (slotted page):
 *   0      type: 1 leaf, 2 interior
 *   2..3   number of cells
 *   4..5   start of the cell area
 *   8..11  leaf: next leaf (0 = last); interior: right-most child
 *   12..   slot array (u16 cell offsets in key order); cells grow down from the end
 *
 * Leaf cell:      key i64 | length u16 | payload
 * Interior cell:  child u32 | key i64    -- child holds keys <= key
 *
 * A tree's root never moves: when it splits, its content moves to a new page.
 */
#include "minidb.h"

#include <string.h>

enum { LEAF = 1, INTERIOR = 2 };
enum { LEAF_CELL = 10, INTERIOR_CELL = 12, MAX_DEPTH = 32 };
enum { MAX_CELLS = (PAGE_SIZE - PAGE_HDR) / (LEAF_CELL + 2) + 1 };

static int ncells(const uint8_t *d) { return rd16(d + 2); }
static uint32_t link_of(const uint8_t *d) { return rd32(d + 8); }
static const uint8_t *cell(const uint8_t *d, int i) { return d + rd16(d + PAGE_HDR + 2 * i); }
static int64_t key_at(const uint8_t *d, int i) { return rd64(cell(d, i) + (d[0] == LEAF ? 0 : 4)); }
static int cell_size(int type, const uint8_t *c) {
    return type == LEAF ? LEAF_CELL + rd16(c + 8) : INTERIOR_CELL;
}
static int free_space(const uint8_t *d) { return rd16(d + 4) - (PAGE_HDR + 2 * ncells(d)); }
static uint32_t child_at(const uint8_t *d, int i) {
    return i == ncells(d) ? link_of(d) : rd32(cell(d, i));
}

static void init_page(uint8_t *d, int type, uint32_t link) {
    memset(d, 0, PAGE_SIZE);
    d[0] = (uint8_t)type;
    wr16(d + 4, PAGE_SIZE);
    wr32(d + 8, link);
}

/* Caller guarantees that size + 2 bytes are free. */
static void put_cell(uint8_t *d, int pos, const uint8_t *c, int size) {
    int n = ncells(d), start = rd16(d + 4) - size;
    uint8_t *slot = d + PAGE_HDR + 2 * pos;
    memcpy(d + start, c, (size_t)size);
    memmove(slot + 2, slot, (size_t)(n - pos) * 2);
    wr16(slot, (uint32_t)start);
    wr16(d + 2, (uint32_t)n + 1);
    wr16(d + 4, (uint32_t)start);
}

/* A page from disk is untrusted: make sure no offset can lead outside it. */
static bool layout_ok(const uint8_t *d) {
    int n = ncells(d), start = rd16(d + 4);
    if ((d[0] != LEAF && d[0] != INTERIOR) || start > PAGE_SIZE || PAGE_HDR + 2 * n > start)
        return false;
    if (d[0] == INTERIOR && n == 0) return false;
    for (int i = 0; i < n; i++) {
        int off = rd16(d + PAGE_HDR + 2 * i);
        if (off < start || off + (d[0] == LEAF ? LEAF_CELL : INTERIOR_CELL) > PAGE_SIZE) return false;
        if (off + cell_size(d[0], d + off) > PAGE_SIZE) return false;
        if (i && key_at(d, i - 1) >= key_at(d, i)) return false;
    }
    return true;
}

static Frame *get(Pager *p, uint32_t no) {
    Frame *f = pager_get(p, no);
    if (f && !f->checked) {
        if (!layout_ok(f->data)) {
            pager_fail(p, "corrupt database: bad layout in page %u", no);
            pager_unpin(f);
            return NULL;
        }
        f->checked = true;
    }
    return f;
}

/* Index of the first cell with a key >= key. */
static int lower_bound(const uint8_t *d, int64_t key) {
    int lo = 0, hi = ncells(d);
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (key_at(d, mid) < key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

int bt_create(Pager *p, uint32_t *root) {
    Frame *f = pager_alloc(p);
    if (!f) return BT_ERR;
    init_page(f->data, LEAF, 0);
    *root = f->no;
    pager_unpin(f);
    return BT_OK;
}

typedef struct {
    bool happened;
    int64_t sep;    /* largest key left in the original page */
    uint32_t right; /* new page with everything above sep */
} Split;

/* Adds a cell to a page, splitting the page in two when it does not fit. */
static int add_cell(Pager *p, Frame *f, int pos, const uint8_t *c, int size, Split *sp) {
    uint8_t *d = f->data;
    int type = d[0], n = ncells(d);
    if (pager_touch(p, f) != 0) return BT_ERR;
    if (free_space(d) >= size + 2) {
        put_cell(d, pos, c, size);
        return BT_OK;
    }

    Frame *rf = pager_alloc(p);
    if (!rf) return BT_ERR;

    uint8_t old[PAGE_SIZE];
    memcpy(old, d, PAGE_SIZE);
    const uint8_t *cells[MAX_CELLS];
    int sizes[MAX_CELLS], total = n + 1, bytes = 0;
    for (int i = 0; i < total; i++) {
        cells[i] = i == pos ? c : cell(old, i < pos ? i : i - 1);
        sizes[i] = cell_size(type, cells[i]);
        bytes += sizes[i] + 2;
    }

    int cut; /* cells [0, cut) stay */
    if (type == LEAF && pos == n && link_of(old) == 0) {
        cut = n; /* appending at the very end: leave full pages behind */
    } else {
        int left = 0;
        for (cut = 0; cut < total - 1 && left + sizes[cut] + 2 <= bytes / 2; cut++)
            left += sizes[cut] + 2;
        if (cut == 0) cut = 1;
    }

    int from = cut;
    if (type == LEAF) {
        init_page(rf->data, LEAF, link_of(old));
        init_page(d, LEAF, rf->no);
        sp->sep = rd64(cells[cut - 1]);
    } else {
        /* The middle cell moves up; its child becomes the left page's last child. */
        init_page(rf->data, INTERIOR, link_of(old));
        init_page(d, INTERIOR, rd32(cells[cut]));
        sp->sep = rd64(cells[cut] + 4);
        from = cut + 1;
    }
    for (int i = 0; i < cut; i++) put_cell(d, i, cells[i], sizes[i]);
    for (int i = from; i < total; i++) put_cell(rf->data, i - from, cells[i], sizes[i]);

    sp->happened = true;
    sp->right = rf->no;
    pager_unpin(rf);
    return BT_OK;
}

static int insert_into(Pager *p, uint32_t no, int64_t key, const uint8_t *c, int size, int depth,
                       Split *sp) {
    if (depth > MAX_DEPTH) return pager_fail(p, "corrupt database: tree too deep");
    Frame *f = get(p, no);
    if (!f) return BT_ERR;
    uint8_t *d = f->data;
    int pos = lower_bound(d, key), rc;

    if (d[0] == LEAF) {
        if (pos < ncells(d) && key_at(d, pos) == key) rc = BT_DUP;
        else rc = add_cell(p, f, pos, c, size, sp);
    } else {
        Split below = {0};
        uint32_t child = child_at(d, pos);
        rc = insert_into(p, child, key, c, size, depth + 1, &below);
        if (rc == BT_OK && below.happened) rc = pager_touch(p, f);
        if (rc == BT_OK && below.happened) {
            /* The old pointer now leads to the right half; the left half gets a new cell. */
            uint8_t nc[INTERIOR_CELL];
            wr32(nc, child);
            wr64(nc + 4, below.sep);
            if (pos == ncells(d)) wr32(d + 8, below.right);
            else wr32(d + rd16(d + PAGE_HDR + 2 * pos), below.right);
            rc = add_cell(p, f, pos, nc, INTERIOR_CELL, sp);
        }
    }
    pager_unpin(f);
    return rc;
}

int bt_insert(Pager *p, uint32_t root, int64_t key, const uint8_t *data, size_t len) {
    if (len > MAX_PAYLOAD)
        return pager_fail(p, "row too large: %zu bytes, the limit is %d", len, MAX_PAYLOAD);
    uint8_t c[LEAF_CELL + MAX_PAYLOAD];
    wr64(c, key);
    wr16(c + 8, (uint32_t)len);
    if (len) memcpy(c + LEAF_CELL, data, len);

    Split sp = {0};
    int rc = insert_into(p, root, key, c, LEAF_CELL + (int)len, 1, &sp);
    if (rc != BT_OK || !sp.happened) return rc;

    Frame *rf = get(p, root);
    if (!rf) return BT_ERR;
    Frame *lf = pager_touch(p, rf) == 0 ? pager_alloc(p) : NULL;
    if (!lf) {
        pager_unpin(rf);
        return BT_ERR;
    }
    memcpy(lf->data, rf->data, PAGE_SIZE);
    uint8_t nc[INTERIOR_CELL];
    wr32(nc, lf->no);
    wr64(nc + 4, sp.sep);
    init_page(rf->data, INTERIOR, sp.right);
    put_cell(rf->data, 0, nc, INTERIOR_CELL);
    pager_unpin(lf);
    pager_unpin(rf);
    return BT_OK;
}

int bt_last_key(Pager *p, uint32_t root, int64_t *key, bool *empty) {
    uint32_t no = root;
    for (int depth = 1; depth <= MAX_DEPTH; depth++) {
        Frame *f = get(p, no);
        if (!f) return BT_ERR;
        int n = ncells(f->data);
        bool leaf = f->data[0] == LEAF;
        if (leaf) {
            *empty = n == 0;
            if (n) *key = key_at(f->data, n - 1);
        }
        no = link_of(f->data);
        pager_unpin(f);
        if (leaf) return BT_OK;
    }
    return pager_fail(p, "corrupt database: tree too deep");
}

/* ---- cursor ---- */

/* If the cursor is past the last cell of its leaf, moves on to the next leaf. */
static int settle(Cursor *c) {
    const uint8_t *d = c->f->data;
    int n = ncells(d);
    if (c->idx < n) return BT_OK;
    uint32_t next = link_of(d);
    int64_t last = n ? key_at(d, n - 1) : 0;
    bt_close(c);
    if (next == 0) return BT_OK;

    Frame *f = get(c->p, next);
    if (!f) return BT_ERR;
    /* Keys must keep rising, which also rules out cycles in the chain. */
    if (f->data[0] != LEAF || ncells(f->data) == 0 || n == 0 || key_at(f->data, 0) <= last) {
        pager_unpin(f);
        return pager_fail(c->p, "corrupt database: bad leaf chain at page %u", next);
    }
    c->f = f;
    c->idx = 0;
    return BT_OK;
}

int bt_seek(Cursor *c, Pager *p, uint32_t root, int64_t key) {
    *c = (Cursor){.p = p};
    uint32_t no = root;
    for (int depth = 1; depth <= MAX_DEPTH; depth++) {
        Frame *f = get(p, no);
        if (!f) return BT_ERR;
        int pos = lower_bound(f->data, key);
        if (f->data[0] == LEAF) {
            c->f = f;
            c->idx = pos;
            return settle(c);
        }
        no = child_at(f->data, pos);
        pager_unpin(f);
    }
    return pager_fail(p, "corrupt database: tree too deep");
}

void bt_entry(const Cursor *c, int64_t *key, const uint8_t **data, size_t *len) {
    const uint8_t *e = cell(c->f->data, c->idx);
    *key = rd64(e);
    *len = rd16(e + 8);
    *data = e + LEAF_CELL;
}

int bt_next(Cursor *c) {
    c->idx++;
    return settle(c);
}

void bt_close(Cursor *c) {
    if (c->f) pager_unpin(c->f);
    c->f = NULL;
}

/* ---- integrity check and dump ---- */

typedef struct {
    Pager *p;
    TreeStats *st;
    uint32_t next_leaf; /* where the previous leaf says the chain continues */
    bool have_leaf;
} Check;

/* Every key in the subtree must be in (lo, hi]; NULL means unbounded. */
static int check_page(Check *k, uint32_t no, const int64_t *lo, const int64_t *hi, int depth) {
    TreeStats *st = k->st;
    if (depth > MAX_DEPTH || st->leaves + st->interiors >= k->p->page_count)
        return pager_fail(k->p, "corrupt database: page cycle at page %u", no);
    Frame *f = get(k->p, no);
    if (!f) return BT_ERR;
    const uint8_t *d = f->data;
    int n = ncells(d), rc = BT_OK;

    if (n && ((lo && key_at(d, 0) <= *lo) || (hi && key_at(d, n - 1) > *hi)))
        rc = pager_fail(k->p, "corrupt database: key out of range in page %u", no);
    else if (d[0] == LEAF) {
        if (n == 0 && depth > 1) rc = pager_fail(k->p, "corrupt database: empty leaf %u", no);
        else if (st->depth && st->depth != depth)
            rc = pager_fail(k->p, "corrupt database: leaf %u at the wrong depth", no);
        else if (k->have_leaf && k->next_leaf != no)
            rc = pager_fail(k->p, "corrupt database: leaf chain skips page %u", no);
        st->depth = depth;
        st->leaves++;
        st->rows += (uint64_t)n;
        k->have_leaf = true;
        k->next_leaf = link_of(d);
    } else {
        st->interiors++;
        for (int i = 0; i <= n && rc == BT_OK; i++) {
            int64_t a = i > 0 ? key_at(d, i - 1) : 0, b = i < n ? key_at(d, i) : 0;
            rc = check_page(k, child_at(d, i), i > 0 ? &a : lo, i < n ? &b : hi, depth + 1);
        }
    }
    pager_unpin(f);
    return rc;
}

int bt_check(Pager *p, uint32_t root, TreeStats *st) {
    memset(st, 0, sizeof *st);
    Check k = {.p = p, .st = st};
    int rc = check_page(&k, root, NULL, NULL, 1);
    if (rc == BT_OK && k.next_leaf != 0)
        rc = pager_fail(p, "corrupt database: leaf chain runs past the last leaf");
    return rc;
}

static int dump_page(Pager *p, uint32_t no, int depth, FILE *out) {
    Frame *f = get(p, no);
    if (!f) return BT_ERR;
    const uint8_t *d = f->data;
    int n = ncells(d), rc = BT_OK;
    int used = 100 - free_space(d) * 100 / (PAGE_SIZE - PAGE_HDR);
    fprintf(out, "%*s%s %u: ", 2 * (depth - 1), "", d[0] == LEAF ? "leaf" : "interior", no);
    if (d[0] == LEAF) {
        fprintf(out, "%d rows", n);
        if (n) fprintf(out, ", keys %lld..%lld", (long long)key_at(d, 0), (long long)key_at(d, n - 1));
        fprintf(out, ", %d%% full\n", used);
    } else {
        fprintf(out, "%d children, %d%% full\n", n + 1, used);
        for (int i = 0; i <= n && rc == BT_OK; i++) rc = dump_page(p, child_at(d, i), depth + 1, out);
    }
    pager_unpin(f);
    return rc;
}

int bt_dump(Pager *p, uint32_t root, FILE *out) {
    TreeStats st;
    if (bt_check(p, root, &st) != BT_OK) return BT_ERR; /* also guarantees termination */
    return dump_page(p, root, 1, out);
}
