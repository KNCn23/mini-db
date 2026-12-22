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
 * A tree's root never moves: when it splits, its content moves to a new page, and
 * when only one child is left, that child's content moves back into it.
 *
 * After a delete, a page that is less than a quarter full is merged with a
 * neighbour, or evened out with it when they do not fit into one page.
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

/* Closes the gap, so that free space is always in one piece. */
static void remove_cell(uint8_t *d, int pos) {
    int n = ncells(d), start = rd16(d + 4), off = rd16(d + PAGE_HDR + 2 * pos);
    int size = cell_size(d[0], d + off);
    uint8_t *slot = d + PAGE_HDR + 2 * pos;
    memmove(d + start + size, d + start, (size_t)(off - start));
    memmove(slot, slot + 2, (size_t)(n - pos - 1) * 2);
    for (int i = 0; i < n - 1; i++) {
        uint8_t *s = d + PAGE_HDR + 2 * i;
        if (rd16(s) < off) wr16(s, (uint32_t)(rd16(s) + size));
    }
    wr16(d + 2, (uint32_t)n - 1);
    wr16(d + 4, (uint32_t)(start + size));
}

static void set_child(uint8_t *d, int i, uint32_t no) {
    if (i == ncells(d)) wr32(d + 8, no);
    else wr32(d + rd16(d + PAGE_HDR + 2 * i), no);
}

/* A page from disk is untrusted: make sure that no offset leads outside it and
 * that the cells fill the cell area without gaps or overlaps, since splitting and
 * merging rely on their sizes adding up. */
static bool layout_ok(const uint8_t *d) {
    int n = ncells(d), start = rd16(d + 4);
    if ((d[0] != LEAF && d[0] != INTERIOR) || start > PAGE_SIZE || PAGE_HDR + 2 * n > start)
        return false;
    if (d[0] == INTERIOR && n == 0) return false;
    bool begins[PAGE_SIZE] = {false};
    for (int i = 0; i < n; i++) {
        int off = rd16(d + PAGE_HDR + 2 * i);
        if (off < start || off + (d[0] == LEAF ? LEAF_CELL : INTERIOR_CELL) > PAGE_SIZE) return false;
        if (off + cell_size(d[0], d + off) > PAGE_SIZE) return false;
        if (i && key_at(d, i - 1) >= key_at(d, i)) return false;
        begins[off] = true;
    }
    int count = 0;
    for (int off = start; off < PAGE_SIZE; off += cell_size(d[0], d + off), count++)
        if (!begins[off]) return false;
    return count == n;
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

/* Like get, for pages about to be changed. Whoever changes a tree holds pins on
 * the path from the root, so a page that is pinned already closes a cycle. */
static Frame *get_unshared(Pager *p, uint32_t no) {
    Frame *f = get(p, no);
    if (f && f->pins != 1) {
        pager_fail(p, "corrupt database: page %u is used twice", no);
        pager_unpin(f);
        return NULL;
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

/* Where to divide cells between two pages so that both get about half the bytes. */
static int middle(const int *sizes, int total, int bytes) {
    int cut = 0, left = 0;
    while (cut < total - 1 && left + sizes[cut] + 2 <= bytes / 2) left += sizes[cut++] + 2;
    return cut ? cut : 1;
}

/* Rewrites two neighbours: cells [0, cut) go left, the rest goes right. Returns
 * the separator. The cells must not point into the pages themselves. */
static int64_t fill_pair(Frame *l, Frame *r, int type, uint32_t link, const uint8_t **cells,
                         const int *sizes, int total, int cut) {
    int64_t sep;
    int from = cut;
    init_page(r->data, type, link);
    if (type == LEAF) {
        init_page(l->data, LEAF, r->no);
        sep = rd64(cells[cut - 1]);
    } else {
        /* The middle cell moves up; its child becomes the left page's last child. */
        init_page(l->data, INTERIOR, rd32(cells[cut]));
        sep = rd64(cells[cut] + 4);
        from = cut + 1;
    }
    for (int i = 0; i < cut; i++) put_cell(l->data, i, cells[i], sizes[i]);
    for (int i = from; i < total; i++) put_cell(r->data, i - from, cells[i], sizes[i]);
    return sep;
}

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

    /* Appending at the very end: leave full pages behind. */
    bool append = type == LEAF && pos == n && link_of(old) == 0;
    int cut = append ? n : middle(sizes, total, bytes);
    sp->sep = fill_pair(f, rf, type, link_of(old), cells, sizes, total, cut);
    sp->happened = true;
    sp->right = rf->no;
    pager_unpin(rf);
    return BT_OK;
}

static int insert_into(Pager *p, uint32_t no, int64_t key, const uint8_t *c, int size, int depth,
                       Split *sp) {
    if (depth > MAX_DEPTH) return pager_fail(p, "corrupt database: tree too deep");
    Frame *f = get_unshared(p, no);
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
            set_child(d, pos, below.right);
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

/* Merges or evens out the children i and i + 1 of an interior page. */
static int rebalance(Pager *p, Frame *f, int i) {
    uint8_t *d = f->data;
    int rc = BT_ERR;
    Frame *l = get_unshared(p, child_at(d, i)), *r = l ? get_unshared(p, child_at(d, i + 1)) : NULL;
    if (!r) goto done;
    int type = l->data[0];
    if (r->data[0] != type) {
        pager_fail(p, "corrupt database: mismatched children in page %u", f->no);
        goto done;
    }
    if (pager_touch(p, f) != 0 || pager_touch(p, l) != 0 || pager_touch(p, r) != 0) goto done;

    uint8_t oldl[PAGE_SIZE], oldr[PAGE_SIZE], down[INTERIOR_CELL];
    memcpy(oldl, l->data, PAGE_SIZE);
    memcpy(oldr, r->data, PAGE_SIZE);
    const uint8_t *cells[2 * MAX_CELLS + 1];
    int sizes[2 * MAX_CELLS + 1], total = 0, bytes = 0;
    for (int k = 0; k < ncells(oldl); k++) cells[total++] = cell(oldl, k);
    if (type == INTERIOR) { /* the separator comes down between the two halves */
        wr32(down, link_of(oldl));
        wr64(down + 4, key_at(d, i));
        cells[total++] = down;
    }
    for (int k = 0; k < ncells(oldr); k++) cells[total++] = cell(oldr, k);
    for (int k = 0; k < total; k++) bytes += (sizes[k] = cell_size(type, cells[k])) + 2;

    if (bytes <= PAGE_SIZE - PAGE_HDR) {
        init_page(l->data, type, link_of(oldr));
        for (int k = 0; k < total; k++) put_cell(l->data, k, cells[k], sizes[k]);
        set_child(d, i + 1, l->no);
        remove_cell(d, i);
        rc = pager_free(p, r);
    } else {
        int64_t sep = fill_pair(l, r, type, link_of(oldr), cells, sizes, total, middle(sizes, total, bytes));
        wr64(d + rd16(d + PAGE_HDR + 2 * i) + 4, sep);
        rc = BT_OK;
    }
done:
    if (l) pager_unpin(l);
    if (r) pager_unpin(r);
    return rc;
}

/* *sparse tells the caller that the page needs rebalancing. */
static int delete_from(Pager *p, uint32_t no, int64_t key, int depth, bool *sparse) {
    if (depth > MAX_DEPTH) return pager_fail(p, "corrupt database: tree too deep");
    Frame *f = get_unshared(p, no);
    if (!f) return BT_ERR;
    uint8_t *d = f->data;
    int pos = lower_bound(d, key), rc;

    if (d[0] == LEAF) {
        if (pos == ncells(d) || key_at(d, pos) != key) rc = BT_MISSING;
        else if ((rc = pager_touch(p, f)) == BT_OK) remove_cell(d, pos);
    } else {
        /* Separators stay as they are: they only have to divide the keys. */
        bool below = false;
        rc = delete_from(p, child_at(d, pos), key, depth + 1, &below);
        if (rc == BT_OK && below) rc = rebalance(p, f, pos < ncells(d) ? pos : pos - 1);
    }
    *sparse = free_space(d) > (PAGE_SIZE - PAGE_HDR) * 3 / 4;
    pager_unpin(f);
    return rc;
}

int bt_delete(Pager *p, uint32_t root, int64_t key) {
    bool sparse;
    int rc = delete_from(p, root, key, 1, &sparse);
    if (rc != BT_OK) return rc;

    /* rebalance can leave the root with a single child: the tree gets flatter.
     * Look at the page directly, because without cells it is not a valid one. */
    Frame *rf = pager_get(p, root);
    if (!rf) return BT_ERR;
    if (rf->data[0] == INTERIOR && ncells(rf->data) == 0) {
        Frame *cf = get_unshared(p, link_of(rf->data));
        if (!cf) rc = BT_ERR;
        else {
            rc = pager_touch(p, rf);
            if (rc == BT_OK) {
                memcpy(rf->data, cf->data, PAGE_SIZE);
                rc = pager_free(p, cf);
            }
            pager_unpin(cf);
        }
    }
    pager_unpin(rf);
    return rc;
}

int bt_update(Pager *p, uint32_t root, int64_t key, const uint8_t *data, size_t len) {
    Cursor c;
    if (bt_seek(&c, p, root, key) != BT_OK) return BT_ERR;
    if (!bt_valid(&c) || key_at(c.f->data, c.idx) != key) {
        bt_close(&c);
        return BT_MISSING;
    }
    uint8_t *d = c.f->data;
    int off = rd16(d + PAGE_HDR + 2 * c.idx), rc = BT_OK;
    bool same_size = rd16(d + off + 8) == len;
    if (same_size) {
        rc = pager_touch(p, c.f);
        if (rc == BT_OK && len) memcpy(d + off + LEAF_CELL, data, len);
    }
    bt_close(&c);
    if (same_size) return rc;
    rc = bt_delete(p, root, key);
    return rc == BT_OK ? bt_insert(p, root, key, data, len) : rc;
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
