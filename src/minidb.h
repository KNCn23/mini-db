/* mini-db: a small SQL database on a disk-backed B+tree. */
#ifndef MINIDB_H
#define MINIDB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifndef PAGE_SIZE
#define PAGE_SIZE 4096
#endif
#define PAGE_HDR 12       /* b-tree page header size */
#ifndef MAX_PAYLOAD
#define MAX_PAYLOAD 1000  /* keeps at least four cells per leaf, so a split always fits */
#endif
_Static_assert(4 * (MAX_PAYLOAD + 12) <= PAGE_SIZE - PAGE_HDR, "MAX_PAYLOAD is too large");
#define MAX_COLS 32
#define MAX_NAME 63
#define DEFAULT_CACHE 256 /* pages */
#ifndef WAL_LIMIT
#define WAL_LIMIT (4 * 1024 * 1024) /* checkpoint once the log is this large */
#endif

/* ---- on-disk integers are little-endian regardless of the host ---- */

static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static inline int64_t rd64(const uint8_t *p) {
    return (int64_t)((uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32);
}
static inline void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void wr32(uint8_t *p, uint32_t v) { wr16(p, v); wr16(p + 2, v >> 16); }
static inline void wr64(uint8_t *p, int64_t v) {
    wr32(p, (uint32_t)(uint64_t)v);
    wr32(p + 4, (uint32_t)((uint64_t)v >> 32));
}

/* ---- file.c: the operating system. int results: 0 is success ---- */

typedef struct File File;
File *file_open(const char *path, bool create, bool *created); /* NULL and errno on failure */
void file_close(File *f);
int file_lock(File *f);                 /* exclusive, released when the file is closed */
int64_t file_size(File *f);
int file_read(File *f, int64_t off, void *buf, size_t n); /* 1: end of file, -1: error */
int file_write(File *f, int64_t off, const void *buf, size_t n);
int file_truncate(File *f, int64_t size);
int file_sync(File *f);
int file_remove(const char *path);
int file_sync_dir(const char *path);    /* makes creation of the file at path durable */

/* ---- pager.c: page cache over one file ---- */

typedef struct {
    char *path;
    File *file;         /* NULL until this session writes something */
    int64_t size;
    uint64_t sum;       /* checksum of the log so far */
} Wal;

typedef struct Frame {
    uint32_t no;
    int pins;           /* a pinned frame is never evicted */
    bool dirty;         /* changed since the last commit */
    bool touched;       /* changed by the current statement */
    uint8_t *undo;      /* page before this statement, if it was dirty already */
    bool checked;       /* b-tree layout validated since it was read from disk */
    uint64_t used;      /* LRU clock */
    struct Frame *hnext, *tnext;
    uint8_t data[PAGE_SIZE];
} Frame;

#define PAGER_BUCKETS 1024

typedef struct {
    File *file;
    Wal wal;
    uint32_t page_count, stmt_count, committed_count; /* now, before the statement, on disk */
    uint32_t free_head, stmt_free, committed_free;    /* first unused page, 0 = none; same */
    uint32_t catalog_root;
    Frame *buckets[PAGER_BUCKETS];
    Frame *touched;     /* pages changed by the current statement */
    size_t nframes, cache_limit;
    uint64_t clock;
    uint64_t reads, writes;
    uint32_t recovered; /* transactions restored from the log on opening */
    bool broken;        /* a write failed half way; only reopening helps */
    char err[256];
} Pager;

int pager_open(Pager *p, const char *path, size_t cache_limit, bool *created);
void pager_close(Pager *p);
Frame *pager_get(Pager *p, uint32_t no);    /* pinned; NULL on error */
Frame *pager_alloc(Pager *p);               /* pinned, zeroed, dirty; reuses free pages */
int pager_free(Pager *p, Frame *f);         /* still pinned afterwards */
int pager_count_free(Pager *p, uint32_t *n);
void pager_unpin(Frame *f);
int pager_touch(Pager *p, Frame *f);        /* call before changing a page */
void pager_end_stmt(Pager *p);              /* keeps the statement's changes */
void pager_undo_stmt(Pager *p);             /* forgets them, but not earlier ones */
int pager_commit(Pager *p);                 /* 0: durable */
int pager_checkpoint(Pager *p);
void pager_rollback(Pager *p);              /* back to the last commit */
int pager_fail(Pager *p, const char *fmt, ...); /* records the message, returns -1 */

/* ---- wal.c: write-ahead log ---- */

int wal_append(Pager *p, uint32_t no, const uint8_t *data, bool commit);
int wal_sync(Pager *p);
int wal_truncate(Pager *p, int64_t size, uint64_t sum); /* durable when it returns */
void wal_close(Pager *p, bool discard);
int wal_recover(Pager *p);

/* ---- btree.c: B+tree, int64 key -> up to MAX_PAYLOAD bytes ---- */

typedef struct {
    Pager *p;
    Frame *f;           /* current leaf, pinned; NULL at the end */
    int idx;
} Cursor;

typedef struct {
    uint64_t rows;
    uint32_t leaves, interiors;
    int depth;
} TreeStats;

enum { BT_OK = 0, BT_ERR = -1, BT_DUP = 1, BT_MISSING = 2 };

int bt_create(Pager *p, uint32_t *root);
int bt_insert(Pager *p, uint32_t root, int64_t key, const uint8_t *data, size_t len);
int bt_delete(Pager *p, uint32_t root, int64_t key);
int bt_update(Pager *p, uint32_t root, int64_t key, const uint8_t *data, size_t len);
int bt_last_key(Pager *p, uint32_t root, int64_t *key, bool *empty);
int bt_seek(Cursor *c, Pager *p, uint32_t root, int64_t key); /* first entry >= key */
static inline bool bt_valid(const Cursor *c) { return c->f != NULL; }
void bt_entry(const Cursor *c, int64_t *key, const uint8_t **data, size_t *len);
int bt_next(Cursor *c);
void bt_close(Cursor *c);
int bt_check(Pager *p, uint32_t root, TreeStats *st);
int bt_dump(Pager *p, uint32_t root, FILE *out);

/* ---- sql.c: text -> statement ---- */

typedef enum { T_INT = 1, T_TEXT = 2 } Type;

typedef struct {
    Type type;
    int64_t i;
    const char *s;      /* not NUL-terminated */
    size_t len;
} Value;

typedef enum { E_LIT, E_COL, E_EQ, E_NE, E_LT, E_LE, E_GT, E_GE, E_AND, E_OR, E_NOT } ExprOp;

typedef struct Expr {
    ExprOp op;
    struct Expr *l, *r;
    Value lit;
    const char *name;   /* E_COL */
    int col;            /* E_COL, filled in by the executor */
} Expr;

typedef struct {
    char name[MAX_NAME + 1];
    Type type;
} Column;

typedef struct Row {
    struct Row *next;
    int n;
    Value v[MAX_COLS];
} Row;

typedef enum {
    S_CREATE, S_INSERT, S_SELECT, S_DELETE, S_UPDATE, S_BEGIN, S_COMMIT, S_ROLLBACK
} StmtKind;

typedef struct {
    StmtKind kind;
    const char *table;
    Column cols[MAX_COLS];          /* CREATE */
    int ncols, pk;                  /* pk = -1: hidden rowid */
    Row *rows;                      /* INSERT */
    bool explain, star, count;      /* SELECT */
    const char *sel[MAX_COLS];      /* columns to SELECT or to SET */
    Expr *set[MAX_COLS];            /* UPDATE: a column or a literal each */
    int nsel;
    Expr *where;
    int64_t limit;                  /* -1: none */
} Stmt;

typedef struct ArenaBlock ArenaBlock;
typedef struct { ArenaBlock *head; } Arena;
void *arena_alloc(Arena *a, size_t n);  /* zeroed; aborts when out of memory */
void arena_free(Arena *a);

/* Parses one statement and moves *sql past its ';'.
 * Returns 1 (parsed), 0 (nothing but blanks left) or -1 (error in err). */
int sql_parse(Arena *a, const char **sql, Stmt *out, char *err, size_t errlen);

/* Position after the first ';' outside quotes and comments, or NULL. */
const char *sql_stmt_end(const char *s);

/* ---- exec.c: catalog and execution ---- */

typedef struct {
    char name[MAX_NAME + 1];
    uint32_t root;
    int ncols, pk;
    Column cols[MAX_COLS];
} Table;

typedef struct {
    Pager pager;
    Table *tables;
    int ntables, committed_tables;
    bool in_txn;        /* between BEGIN and COMMIT or ROLLBACK */
} Db;

typedef void (*RowFn)(void *ctx, const Value *v, int n);

int db_open(Db *db, const char *path, size_t cache_limit); /* on failure read db_error, no close */
void db_close(Db *db);
int db_exec(Db *db, const char *sql, RowFn fn, void *ctx); /* stops at the first error */
int db_check(Db *db, FILE *out); /* verifies everything; reports to out unless NULL */
const char *db_error(const Db *db);
const Table *db_table(const Db *db, const char *name);

#endif
