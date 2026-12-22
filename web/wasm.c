/* The interface between the demo page and mini-db. Results are JSON text in a
 * buffer that stays valid until the next call. */
#include "mem_file.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

enum { MAX_ROWS = 200, FREE_PAGE = 3 };
enum { WAL_HDR = 16, WAL_FRAME = 16 + PAGE_SIZE }; /* see wal.c */
enum { READ = 1, CHANGED = 2, ADDED = 4 };

static Db db;

/* What each page looked like after the previous call, and what happened since. */
static uint8_t *before, *flags;
static uint32_t npages;
static int nread, nchanged, nadded, nfreed;

/* ---- JSON ---- */

static char *out;
static size_t len, cap;

static void need(size_t n) {
    if (len + n + 1 <= cap) return;
    cap = (len + n + 1) * 2;
    out = realloc(out, cap);
    if (!out) abort();
}

static void add(const char *fmt, ...) {
    char s[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(s, sizeof s, fmt, ap);
    va_end(ap);
    need((size_t)n);
    memcpy(out + len, s, (size_t)n + 1);
    len += (size_t)n;
}

static void add_text(const char *s, size_t n) {
    need(n * 6 + 2);
    out[len++] = '"';
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') out[len++] = '\\', out[len++] = (char)c;
        else if (c < 32) len += (size_t)snprintf(out + len, 7, "\\u%04x", c);
        else out[len++] = (char)c;
    }
    out[len++] = '"';
    out[len] = '\0';
}

static void add_value(const Value *v) {
    if (v->type == T_TEXT) add_text(v->s, v->len);
    else add("\"%lld\"", (long long)v->i); /* text, because JavaScript would round it */
}

/* ---- observing pages ---- */

static void observe(uint64_t clock) {
    Pager *p = &db.pager;
    uint32_t n = p->page_count;
    before = realloc(before, (size_t)n * PAGE_SIZE);
    flags = realloc(flags, n);
    if (!before || !flags) abort();
    nread = nchanged = nadded = nfreed = 0;
    memset(flags, 0, n);
    /* The cache never evicts here, so its LRU clock tells what was just used. */
    for (int b = 0; b < PAGER_BUCKETS; b++)
        for (Frame *f = p->buckets[b]; f; f = f->hnext)
            if (f->used > clock) flags[f->no] |= READ;
    for (uint32_t no = 1; no < n; no++) {
        Frame *f = pager_get(p, no);
        if (!f) continue;
        uint8_t *old = before + (size_t)no * PAGE_SIZE;
        bool was_used = no < npages && old[0] != FREE_PAGE, is_used = f->data[0] != FREE_PAGE;
        if (!was_used && is_used) flags[no] |= ADDED;
        else if (is_used && memcmp(old, f->data, PAGE_SIZE) != 0) flags[no] |= CHANGED;
        nfreed += was_used && !is_used;
        nadded += (flags[no] & ADDED) != 0;
        nchanged += (flags[no] & CHANGED) != 0;
        nread += (flags[no] & READ) && was_used;
        memcpy(old, f->data, PAGE_SIZE);
        pager_unpin(f);
    }
    npages = n;
}

static void add_page(uint32_t no) {
    const uint8_t *d = before + (size_t)no * PAGE_SIZE;
    int n = rd16(d + 2);
    bool leaf = d[0] == 1;
    add("{\"no\":%u,\"flags\":%d,\"leaf\":%s,\"free\":%d,\"cells\":[", no, flags[no], leaf ? "true" : "false",
        rd16(d + 4) - PAGE_HDR - 2 * n);
    for (int i = 0; i < n; i++) {
        const uint8_t *c = d + rd16(d + PAGE_HDR + 2 * i);
        add("%s[\"%lld\",%d]", i ? "," : "", (long long)rd64(c + (leaf ? 0 : 4)), 2 + (leaf ? 10 + rd16(c + 8) : 12));
    }
    add("],\"children\":[");
    for (int i = 0; !leaf && i <= n; i++) {
        if (i) add(",");
        add_page(i == n ? rd32(d + 8) : rd32(d + rd16(d + PAGE_HDR + 2 * i)));
    }
    add("]}");
}

/* ---- calls from the page ---- */

void *demo_alloc(size_t n) {
    static void *p;
    free(p);
    return p = malloc(n);
}

static int open_db(void) {
    int rc = db_open(&db, "db", SIZE_MAX);
    npages = 0;
    if (rc == 0) observe(db.pager.clock);
    return rc;
}

int demo_start(void) {
    if (db.pager.file) db_close(&db);
    mem_format();
    return open_db();
}

/* Length of the first statement in sql, 0 if it has no ';' yet. */
size_t demo_statement_end(const char *sql) {
    const char *end = sql_stmt_end(sql);
    return end ? (size_t)(end - sql) : 0;
}

static int rows;

static void add_row(void *ctx, const Value *v, int n) {
    (void)ctx;
    if (rows++ >= MAX_ROWS) return;
    add(rows > 1 ? ",[" : "[");
    for (int i = 0; i < n; i++) {
        if (i) add(",");
        add_value(&v[i]);
    }
    add("]");
}

static void add_columns(const Stmt *st) {
    const Table *t = db_table(&db, st->table);
    if (st->explain) add("\"plan\"");
    else if (st->kind == S_SELECT && st->count) add("\"count\"");
    else if (st->kind == S_SELECT && st->star)
        for (int i = 0; t && i < t->ncols; i++) add("%s\"%s\"", i ? "," : "", t->cols[i].name);
    else if (st->kind == S_SELECT)
        for (int i = 0; i < st->nsel; i++) add("%s\"%s\"", i ? "," : "", st->sel[i]);
}

/* Runs one statement. */
const char *demo_run(const char *sql) {
    len = 0;
    rows = 0;
    Arena a = {0};
    Stmt st;
    char err[256];
    const char *rest = sql;
    int parsed = sql_parse(&a, &rest, &st, err, sizeof err);
    add("{\"columns\":[");
    if (parsed == 1) add_columns(&st);
    add("],\"table\":");
    const char *table = parsed == 1 && st.table ? st.table : "";
    add_text(table, strlen(table));
    arena_free(&a);

    uint64_t clock = db.pager.clock;
    add(",\"rows\":[");
    int rc = db_exec(&db, sql, add_row, NULL);
    add("],\"count\":%d,\"error\":", rows);
    const char *why = rc ? db_error(&db) : "";
    add_text(why, strlen(why));
    observe(clock);
    add(",\"read\":%d,\"changed\":%d,\"added\":%d,\"freed\":%d}", nread, nchanged, nadded, nfreed);
    return out;
}

/* Everything the page draws. */
const char *demo_state(const char *table) {
    len = 0;
    add("{\"pageSize\":%d,\"inTransaction\":%s,\"tables\":[", PAGE_SIZE, db.in_txn ? "true" : "false");
    for (int i = 0; i < db.ntables; i++) add("%s\"%s\"", i ? "," : "", db.tables[i].name);
    add("],\"tree\":");
    const Table *t = db_table(&db, table);
    TreeStats st = {0};
    if (t && bt_check(&db.pager, t->root, &st) == BT_OK) add_page(t->root);
    else add("null");
    uint32_t unused = 0;
    pager_count_free(&db.pager, &unused);
    int64_t log = db.pager.wal.size;
    add(",\"rows\":%llu,\"depth\":%d,\"free\":%u,\"log\":%lld,\"file\":\"", (unsigned long long)st.rows, st.depth,
        unused, (long long)(log ? (log - WAL_HDR) / WAL_FRAME : 0));
    /* one letter per page of the database file: safe on disk, or only written */
    for (uint32_t no = 0; no < db.pager.committed_count; no++)
        add(mem_synced("db", (int64_t)no * PAGE_SIZE, PAGE_SIZE) ? "s" : "w");
    add("\"}");
    return out;
}

/* Loses everything that is not synced and opens the database again. */
int demo_power_cut(void) {
    mem_power_cut();
    db.pager.broken = true; /* keeps db_close from tidying up */
    db_close(&db);
    return open_db() == 0 ? (int)db.pager.recovered : -1;
}
