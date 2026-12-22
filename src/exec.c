/* Catalog and statement execution.
 *
 * The catalog is itself a B+tree: table id -> root page, primary key, name and
 * columns. A row's payload holds its columns in order (INT: i64, TEXT: u16
 * length + bytes); an INT PRIMARY KEY lives only in the B+tree key.
 */
#include "minidb.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

const char *db_error(const Db *db) { return db->pager.err; }

const Table *db_table(const Db *db, const char *name) {
    for (int i = 0; i < db->ntables; i++)
        if (!strcmp(db->tables[i].name, name)) return &db->tables[i];
    return NULL;
}

/* ---- catalog ---- */

/* Reserves space for one more table, so that adding it cannot fail later. */
static int reserve_table(Db *db) {
    Table *t = realloc(db->tables, sizeof *t * (size_t)(db->ntables + 1));
    if (!t) return pager_fail(&db->pager, "out of memory");
    db->tables = t;
    return 0;
}

static size_t put_name(uint8_t *out, const char *name) {
    size_t n = strlen(name);
    out[0] = (uint8_t)n;
    memcpy(out + 1, name, n);
    return n + 1;
}

/* Reads a length-prefixed name; false when it is malformed. */
static bool take_name(const uint8_t **p, const uint8_t *end, char *name) {
    if (*p == end || **p == 0 || **p > MAX_NAME || end - *p < 1 + **p) return false;
    size_t n = **p;
    memcpy(name, *p + 1, n);
    name[n] = '\0';
    *p += 1 + n;
    return true;
}

static bool decode_table(Table *t, const uint8_t *p, size_t len) {
    const uint8_t *end = p + len;
    memset(t, 0, sizeof *t);
    if (len < 6) return false;
    t->root = rd32(p);
    t->pk = (int)p[4] - 1;
    t->ncols = p[5];
    p += 6;
    if (t->ncols < 1 || t->ncols > MAX_COLS || t->pk >= t->ncols) return false;
    if (!take_name(&p, end, t->name)) return false;
    for (int i = 0; i < t->ncols; i++) {
        if (p == end || (*p != T_INT && *p != T_TEXT)) return false;
        t->cols[i].type = (Type)*p++;
        if (!take_name(&p, end, t->cols[i].name)) return false;
    }
    return p == end && (t->pk < 0 || t->cols[t->pk].type == T_INT);
}

static int load_catalog(Db *db) {
    Cursor c;
    int rc = bt_seek(&c, &db->pager, db->pager.catalog_root, INT64_MIN);
    while (rc == BT_OK && bt_valid(&c)) {
        int64_t id;
        const uint8_t *data;
        size_t len;
        bt_entry(&c, &id, &data, &len);
        if (reserve_table(db) != 0) rc = BT_ERR;
        else if (!decode_table(&db->tables[db->ntables], data, len))
            rc = pager_fail(&db->pager, "corrupt database: bad catalog entry %" PRId64, id);
        else {
            db->ntables++;
            rc = bt_next(&c);
        }
    }
    bt_close(&c);
    return rc;
}

int db_open(Db *db, const char *path, size_t cache_limit) {
    memset(db, 0, sizeof *db);
    bool created;
    if (pager_open(&db->pager, path, cache_limit, &created) != 0) return -1;
    int rc = created ? bt_create(&db->pager, &db->pager.catalog_root) : load_catalog(db);
    if (rc == 0 && created) {
        /* A database that exists always has a durable header: an empty file next
         * to a log can only be an unfinished creation. */
        rc = pager_commit(&db->pager);
        if (rc == 0) rc = pager_checkpoint(&db->pager);
    }
    db->committed_tables = db->ntables;
    if (rc != 0) db_close(db);
    return rc;
}

void db_close(Db *db) {
    pager_close(&db->pager);
    free(db->tables);
    db->tables = NULL;
    db->ntables = 0;
}

/* ---- rows ---- */

static const char *type_name(Type t) { return t == T_INT ? "INT" : "TEXT"; }

/* Fills v[] from a stored row; TEXT values point into the page. */
static bool decode_row(const Table *t, int64_t key, const uint8_t *p, size_t len, Value *v) {
    const uint8_t *end = p + len;
    for (int i = 0; i < t->ncols; i++) {
        v[i] = (Value){.type = t->cols[i].type};
        if (i == t->pk) {
            v[i].i = key;
        } else if (v[i].type == T_INT) {
            if (end - p < 8) return false;
            v[i].i = rd64(p);
            p += 8;
        } else {
            if (end - p < 2 || end - p - 2 < rd16(p)) return false;
            v[i].len = rd16(p);
            v[i].s = (const char *)p + 2;
            p += 2 + v[i].len;
        }
    }
    return p == end;
}

/* Checks the types of a row and packs it into buf[MAX_PAYLOAD]. *key is only set
 * if the table has a primary key. */
static int encode_row(Db *db, const Table *t, const Value *row, int64_t *key, uint8_t *buf, size_t *len) {
    Pager *p = &db->pager;
    *len = 0;
    for (int i = 0; i < t->ncols; i++) {
        const Value *v = &row[i];
        if (v->type != t->cols[i].type)
            return pager_fail(p, "column '%s' is %s, got %s", t->cols[i].name,
                              type_name(t->cols[i].type), type_name(v->type));
        if (i == t->pk) {
            *key = v->i;
            continue;
        }
        size_t need = v->type == T_INT ? 8 : 2 + v->len;
        if (need > MAX_PAYLOAD - *len)
            return pager_fail(p, "row too large, the limit is %d bytes", MAX_PAYLOAD);
        if (v->type == T_INT) {
            wr64(buf + *len, v->i);
        } else {
            wr16(buf + *len, (uint32_t)v->len);
            if (v->len) memcpy(buf + *len + 2, v->s, v->len);
        }
        *len += need;
    }
    return 0;
}

static int insert_new(Db *db, const Table *t, int64_t key, const uint8_t *data, size_t len) {
    int rc = bt_insert(&db->pager, t->root, key, data, len);
    if (rc == BT_DUP)
        return pager_fail(&db->pager, "duplicate primary key %" PRId64 " in table '%s'", key, t->name);
    return rc;
}

static int insert_row(Db *db, const Table *t, const Row *r) {
    Pager *p = &db->pager;
    if (r->n != t->ncols)
        return pager_fail(p, "table '%s' has %d columns but %d values were given", t->name, t->ncols, r->n);
    uint8_t buf[MAX_PAYLOAD];
    size_t len;
    int64_t key = 0;
    if (encode_row(db, t, r->v, &key, buf, &len) != 0) return -1;
    if (t->pk < 0) {
        bool empty;
        if (bt_last_key(p, t->root, &key, &empty) != BT_OK) return -1;
        if (!empty && key == INT64_MAX) return pager_fail(p, "table '%s' is full", t->name);
        key = empty ? 1 : key + 1;
    }
    return insert_new(db, t, key, buf, len);
}

/* ---- WHERE ---- */

static int find_column(Db *db, const Table *t, const char *name) {
    for (int i = 0; i < t->ncols; i++)
        if (!strcmp(t->cols[i].name, name)) return i;
    return pager_fail(&db->pager, "no column '%s' in table '%s'", name, t->name);
}

/* Resolves column names and rejects comparisons between different types. */
static int bind(Db *db, const Table *t, Expr *e) {
    if (e->op == E_LIT) return 0;
    if (e->op == E_COL) return (e->col = find_column(db, t, e->name)) < 0 ? -1 : 0;
    if (bind(db, t, e->l) != 0 || (e->r && bind(db, t, e->r) != 0)) return -1;
    if (e->op >= E_EQ && e->op <= E_GE) {
        Type a = e->l->op == E_COL ? t->cols[e->l->col].type : e->l->lit.type;
        Type b = e->r->op == E_COL ? t->cols[e->r->col].type : e->r->lit.type;
        if (a != b) return pager_fail(&db->pager, "cannot compare %s with %s", type_name(a), type_name(b));
    }
    return 0;
}

static int compare(const Value *a, const Value *b) {
    if (a->type == T_INT) return (a->i > b->i) - (a->i < b->i);
    size_t n = a->len < b->len ? a->len : b->len;
    int c = n ? memcmp(a->s, b->s, n) : 0;
    return c ? c : (a->len > b->len) - (a->len < b->len);
}

static bool matches(const Expr *e, const Value *row) {
    switch (e->op) {
    case E_AND: return matches(e->l, row) && matches(e->r, row);
    case E_OR: return matches(e->l, row) || matches(e->r, row);
    case E_NOT: return !matches(e->l, row);
    default: break;
    }
    int c = compare(e->l->op == E_COL ? &row[e->l->col] : &e->l->lit,
                    e->r->op == E_COL ? &row[e->r->col] : &e->r->lit);
    switch (e->op) {
    case E_EQ: return c == 0;
    case E_NE: return c != 0;
    case E_LT: return c < 0;
    case E_LE: return c <= 0;
    case E_GT: return c > 0;
    default: return c >= 0;
    }
}

/* ---- scanning ---- */

typedef struct { int64_t lo, hi; bool none; } Range;

/* Narrows the key range using "pk op literal" terms that must all hold (joined
 * by AND). The full WHERE clause still runs on every row that is read. */
static void narrow(const Expr *e, int pk, Range *r) {
    if (e->op == E_AND) {
        narrow(e->l, pk, r);
        narrow(e->r, pk, r);
        return;
    }
    if (e->op < E_EQ || e->op > E_GE || e->op == E_NE) return;
    ExprOp op = e->op;
    int64_t k;
    if (e->l->op == E_COL && e->l->col == pk && e->r->op == E_LIT) {
        k = e->r->lit.i;
    } else if (e->r->op == E_COL && e->r->col == pk && e->l->op == E_LIT) {
        k = e->l->lit.i;
        op = op == E_LT ? E_GT : op == E_GT ? E_LT : op == E_LE ? E_GE : op == E_GE ? E_LE : op;
    } else {
        return;
    }
    if ((op == E_GT && k == INT64_MAX) || (op == E_LT && k == INT64_MIN)) {
        r->none = true;
        return;
    }
    if (op == E_GT) k++;
    if (op == E_LT) k--;
    if ((op == E_EQ || op == E_GT || op == E_GE) && k > r->lo) r->lo = k;
    if ((op == E_EQ || op == E_LT || op == E_LE) && k < r->hi) r->hi = k;
}

static void explain(const Table *t, const Range *r, RowFn fn, void *ctx) {
    char s[256];
    const char *pk = t->pk >= 0 ? t->cols[t->pk].name : "";
    if (r->none || r->lo > r->hi)
        snprintf(s, sizeof s, "EMPTY RANGE on %s", t->name);
    else if (r->lo == INT64_MIN && r->hi == INT64_MAX)
        snprintf(s, sizeof s, "SCAN %s", t->name);
    else if (r->lo == r->hi)
        snprintf(s, sizeof s, "SEARCH %s USING PRIMARY KEY (%s = %" PRId64 ")", t->name, pk, r->lo);
    else if (r->hi == INT64_MAX)
        snprintf(s, sizeof s, "SEARCH %s USING PRIMARY KEY (%s >= %" PRId64 ")", t->name, pk, r->lo);
    else if (r->lo == INT64_MIN)
        snprintf(s, sizeof s, "SEARCH %s USING PRIMARY KEY (%s <= %" PRId64 ")", t->name, pk, r->hi);
    else
        snprintf(s, sizeof s, "SEARCH %s USING PRIMARY KEY (%" PRId64 " <= %s <= %" PRId64 ")", t->name,
                 r->lo, pk, r->hi);
    fn(ctx, &(Value){.type = T_TEXT, .s = s, .len = strlen(s)}, 1);
}

/* Walks over the rows that match a WHERE clause. */
typedef struct {
    Db *db;
    const Table *t;
    const Expr *where;
    Range range;
    Cursor c;
    bool started;
} Scan;

static int scan_init(Scan *s, Db *db, const Table *t, Expr *where) {
    *s = (Scan){.db = db, .t = t, .where = where, .range = {INT64_MIN, INT64_MAX, false}};
    if (where && bind(db, t, where) != 0) return -1;
    if (where && t->pk >= 0) narrow(where, t->pk, &s->range);
    return 0;
}

/* Returns 1 with the next row, 0 at the end, -1 on error. TEXT values stay valid
 * until the next call. The table must not change while a scan is open. */
static int scan_next(Scan *s, int64_t *key, Value *row) {
    Pager *p = &s->db->pager;
    if (s->range.none || s->range.lo > s->range.hi) return 0;
    for (;;) {
        int rc = s->started ? bt_next(&s->c) : bt_seek(&s->c, p, s->t->root, s->range.lo);
        s->started = true;
        if (rc != BT_OK) return -1;
        if (!bt_valid(&s->c)) return 0;
        const uint8_t *data;
        size_t len;
        bt_entry(&s->c, key, &data, &len);
        if (*key > s->range.hi) return 0;
        if (!decode_row(s->t, *key, data, len, row))
            return pager_fail(p, "corrupt database: bad row %" PRId64 " in '%s'", *key, s->t->name);
        if (!s->where || matches(s->where, row)) return 1;
    }
}

static void scan_close(Scan *s) { bt_close(&s->c); }

static int run_select(Db *db, const Table *t, Stmt *st, RowFn fn, void *ctx) {
    int cols[MAX_COLS], n = st->nsel;
    if (st->star) {
        n = t->ncols;
        for (int i = 0; i < n; i++) cols[i] = i;
    } else {
        for (int i = 0; i < n; i++)
            if ((cols[i] = find_column(db, t, st->sel[i])) < 0) return -1;
    }
    Scan s;
    if (scan_init(&s, db, t, st->where) != 0) return -1;
    if (st->explain) {
        explain(t, &s.range, fn, ctx);
        return 0;
    }
    if (st->limit == 0) return 0;

    int64_t key, found = 0;
    Value row[MAX_COLS], out[MAX_COLS];
    int rc;
    while ((rc = scan_next(&s, &key, row)) == 1) {
        found++;
        if (st->count) continue;
        for (int i = 0; i < n; i++) out[i] = row[cols[i]];
        fn(ctx, out, n);
        if (found == st->limit) break;
    }
    scan_close(&s);
    if (rc >= 0 && st->count) fn(ctx, &(Value){.type = T_INT, .i = found}, 1);
    return rc < 0 ? -1 : 0;
}

/* ---- DELETE and UPDATE: first find every row, then change the tree ---- */

typedef struct { uint8_t *d; size_t len, cap; } Bytes;

static int push(Db *db, Bytes *b, const void *d, size_t n) {
    if (n > b->cap - b->len) {
        size_t cap = (b->len + n) * 2;
        uint8_t *bigger = realloc(b->d, cap);
        if (!bigger) return pager_fail(&db->pager, "out of memory");
        b->d = bigger;
        b->cap = cap;
    }
    if (n) memcpy(b->d + b->len, d, n);
    b->len += n;
    return 0;
}

/* The scan has just seen this row, so it can only be missing in a damaged tree. */
static int must_exist(Db *db, int rc, int64_t key) {
    if (rc != BT_MISSING) return rc;
    return pager_fail(&db->pager, "corrupt database: row %" PRId64 " cannot be found again", key);
}

static int run_delete(Db *db, const Table *t, Stmt *st, RowFn fn, void *ctx) {
    Scan s;
    if (scan_init(&s, db, t, st->where) != 0) return -1;
    if (st->explain) {
        explain(t, &s.range, fn, ctx);
        return 0;
    }
    Bytes keys = {0};
    int64_t key;
    Value row[MAX_COLS];
    int rc;
    while ((rc = scan_next(&s, &key, row)) == 1)
        if ((rc = push(db, &keys, &key, sizeof key)) != 0) break;
    scan_close(&s);
    for (size_t at = 0; rc == 0 && at < keys.len; at += sizeof key) {
        memcpy(&key, keys.d + at, sizeof key);
        rc = must_exist(db, bt_delete(&db->pager, t->root, key), key);
    }
    free(keys.d);
    return rc;
}

typedef struct { int64_t from, to; size_t len; } Change; /* followed by the new payload */

/* All rows that move to another key are taken out before any is put back, so
 * "SET id = other" does not depend on the order of the rows. */
static int apply_changes(Db *db, const Table *t, const Bytes *b) {
    Change c;
    for (size_t at = 0; at < b->len; at += sizeof c + c.len) {
        memcpy(&c, b->d + at, sizeof c);
        if (c.from != c.to && must_exist(db, bt_delete(&db->pager, t->root, c.from), c.from) != 0) return -1;
    }
    for (size_t at = 0; at < b->len; at += sizeof c + c.len) {
        memcpy(&c, b->d + at, sizeof c);
        const uint8_t *data = b->d + at + sizeof c;
        int rc = c.from != c.to ? insert_new(db, t, c.to, data, c.len)
                                : must_exist(db, bt_update(&db->pager, t->root, c.to, data, c.len), c.to);
        if (rc != 0) return -1;
    }
    return 0;
}

static int run_update(Db *db, const Table *t, Stmt *st, RowFn fn, void *ctx) {
    int cols[MAX_COLS];
    for (int i = 0; i < st->nsel; i++) {
        if ((cols[i] = find_column(db, t, st->sel[i])) < 0 || bind(db, t, st->set[i]) != 0) return -1;
        Type want = t->cols[cols[i]].type;
        Type got = st->set[i]->op == E_COL ? t->cols[st->set[i]->col].type : st->set[i]->lit.type;
        if (want != got)
            return pager_fail(&db->pager, "column '%s' is %s, got %s", st->sel[i], type_name(want), type_name(got));
    }
    Scan s;
    if (scan_init(&s, db, t, st->where) != 0) return -1;
    if (st->explain) {
        explain(t, &s.range, fn, ctx);
        return 0;
    }
    Bytes changes = {0};
    int64_t key;
    Value row[MAX_COLS], new[MAX_COLS];
    int rc;
    while ((rc = scan_next(&s, &key, row)) == 1) {
        memcpy(new, row, sizeof(Value) * (size_t)t->ncols);
        for (int i = 0; i < st->nsel; i++)
            new[cols[i]] = st->set[i]->op == E_COL ? row[st->set[i]->col] : st->set[i]->lit;
        uint8_t buf[MAX_PAYLOAD];
        Change c = {.from = key, .to = key};
        if ((rc = encode_row(db, t, new, &c.to, buf, &c.len)) != 0) break;
        if ((rc = push(db, &changes, &c, sizeof c)) != 0 || (rc = push(db, &changes, buf, c.len)) != 0) break;
    }
    scan_close(&s);
    if (rc == 0) rc = apply_changes(db, t, &changes);
    free(changes.d);
    return rc;
}

/* ---- integrity ---- */

int db_check(Db *db, FILE *out) {
    TreeStats st;
    if (bt_check(&db->pager, db->pager.catalog_root, &st) != 0) return -1;
    uint64_t pages = 1 + (uint64_t)st.leaves + st.interiors;
    for (int i = 0; i < db->ntables; i++) {
        if (bt_check(&db->pager, db->tables[i].root, &st) != 0) return -1;
        pages += (uint64_t)st.leaves + st.interiors;
        if (out)
            fprintf(out, "%s: ok, %" PRIu64 " rows, depth %d, %u leaf + %u interior pages\n",
                    db->tables[i].name, st.rows, st.depth, st.leaves, st.interiors);
    }
    uint32_t unused;
    if (pager_count_free(&db->pager, &unused) != 0) return -1;
    if (out && unused) fprintf(out, "free: %u pages\n", unused);
    if (pages + unused != db->pager.page_count)
        return pager_fail(&db->pager, "corrupt database: %" PRIu64 " pages in use or free, but the file has %u",
                          pages + unused, db->pager.page_count);
    return 0;
}

/* ---- statements ---- */

static int run_create(Db *db, const Stmt *st) {
    Pager *p = &db->pager;
    if (db_table(db, st->table)) return pager_fail(p, "table '%s' already exists", st->table);
    if (reserve_table(db) != 0) return -1;

    Table *t = &db->tables[db->ntables];
    memset(t, 0, sizeof *t);
    memcpy(t->name, st->table, strlen(st->table) + 1);
    memcpy(t->cols, st->cols, sizeof t->cols);
    t->ncols = st->ncols;
    t->pk = st->pk;
    if (bt_create(p, &t->root) != 0) return -1;

    uint8_t buf[6 + (MAX_NAME + 1) + MAX_COLS * (MAX_NAME + 2)];
    wr32(buf, t->root);
    buf[4] = (uint8_t)(t->pk + 1);
    buf[5] = (uint8_t)t->ncols;
    size_t len = 6 + put_name(buf + 6, t->name);
    for (int i = 0; i < t->ncols; i++) {
        buf[len++] = (uint8_t)t->cols[i].type;
        len += put_name(buf + len, t->cols[i].name);
    }
    if (len > MAX_PAYLOAD) return pager_fail(p, "table definition is too large");
    if (bt_insert(p, p->catalog_root, db->ntables + 1, buf, len) != 0) return -1;
    db->ntables++;
    return 0;
}

static int run(Db *db, Stmt *st, RowFn fn, void *ctx) {
    if (st->kind == S_CREATE) return run_create(db, st);
    const Table *t = db_table(db, st->table);
    if (!t) return pager_fail(&db->pager, "no such table '%s'", st->table);
    if (st->kind == S_SELECT) return run_select(db, t, st, fn, ctx);
    if (st->kind == S_DELETE) return run_delete(db, t, st, fn, ctx);
    if (st->kind == S_UPDATE) return run_update(db, t, st, fn, ctx);
    for (const Row *r = st->rows; r; r = r->next)
        if (insert_row(db, t, r) != 0) return -1;
    return 0;
}

static void rollback(Db *db) {
    pager_rollback(&db->pager);
    db->ntables = db->committed_tables;
    db->in_txn = false;
}

static int commit(Db *db) {
    if (pager_commit(&db->pager) != 0) {
        rollback(db);
        return -1;
    }
    db->committed_tables = db->ntables;
    db->in_txn = false;
    return 0;
}

/* Outside BEGIN ... COMMIT every statement is a transaction of its own. A failing
 * statement leaves nothing behind, but does not end the transaction around it. */
static int run_in_txn(Db *db, Stmt *st, RowFn fn, void *ctx) {
    switch (st->kind) {
    case S_BEGIN:
        if (db->in_txn) return pager_fail(&db->pager, "a transaction is already open");
        db->in_txn = true;
        return 0;
    case S_COMMIT:
    case S_ROLLBACK:
        if (!db->in_txn) return pager_fail(&db->pager, "no transaction is open");
        if (st->kind == S_COMMIT) return commit(db);
        rollback(db);
        return 0;
    default: break;
    }
    if (run(db, st, fn, ctx) != 0) {
        pager_undo_stmt(&db->pager);
        return -1;
    }
    pager_end_stmt(&db->pager);
    return db->in_txn ? 0 : commit(db);
}

int db_exec(Db *db, const char *sql, RowFn fn, void *ctx) {
    for (;;) {
        Arena a = {0};
        Stmt st;
        int rc = sql_parse(&a, &sql, &st, db->pager.err, sizeof db->pager.err);
        if (rc == 1 && run_in_txn(db, &st, fn, ctx) != 0) rc = -1;
        arena_free(&a);
        if (rc <= 0) return rc;
    }
}
