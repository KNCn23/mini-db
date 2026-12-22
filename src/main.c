/* Command line shell: minidb FILE [SQL]. Reads statements from stdin without SQL. */
#define _POSIX_C_SOURCE 200809L

#include "minidb.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#define is_terminal(f) _isatty(_fileno(f))
#else
#include <unistd.h>
#define is_terminal(f) isatty(fileno(f))
#endif

static void print_row(void *ctx, const Value *v, int n) {
    FILE *out = ctx;
    for (int i = 0; i < n; i++) {
        if (i) fputc('|', out);
        if (v[i].type == T_INT) fprintf(out, "%lld", (long long)v[i].i);
        else fwrite(v[i].s, 1, v[i].len, out);
    }
    fputc('\n', out);
}

static int report(const Db *db) {
    fflush(stdout);
    fprintf(stderr, "error: %s\n", db_error(db));
    return 1;
}

static void print_schema(const Table *t) {
    printf("CREATE TABLE %s (", t->name);
    for (int i = 0; i < t->ncols; i++)
        printf("%s%s %s%s", i ? ", " : "", t->cols[i].name, t->cols[i].type == T_INT ? "INT" : "TEXT",
               i == t->pk ? " PRIMARY KEY" : "");
    printf(");\n");
}

static int check_all(Db *db) {
    TreeStats st;
    if (bt_check(&db->pager, db->pager.catalog_root, &st) != 0) return report(db);
    for (int i = 0; i < db->ntables; i++) {
        if (bt_check(&db->pager, db->tables[i].root, &st) != 0) return report(db);
        printf("%s: ok, %llu rows, depth %d, %u leaf + %u interior pages\n", db->tables[i].name,
               (unsigned long long)st.rows, st.depth, st.leaves, st.interiors);
    }
    return 0;
}

/* Runs a dot command; returns 1 on error. */
static int meta(Db *db, char *line, bool *quit) {
    char *cmd = strtok(line, " \t\r\n"), *arg = strtok(NULL, " \t\r\n");
    if (!strcmp(cmd, ".exit") || !strcmp(cmd, ".quit")) {
        *quit = true;
    } else if (!strcmp(cmd, ".tables")) {
        for (int i = 0; i < db->ntables; i++) puts(db->tables[i].name);
    } else if (!strcmp(cmd, ".schema")) {
        for (int i = 0; i < db->ntables; i++) print_schema(&db->tables[i]);
    } else if (!strcmp(cmd, ".check")) {
        return check_all(db);
    } else if (!strcmp(cmd, ".btree") && arg) {
        for (char *c = arg; *c; c++) *c = (char)tolower((unsigned char)*c);
        const Table *t = db_table(db, arg);
        if (!t) {
            fprintf(stderr, "error: no such table '%s'\n", arg);
            return 1;
        }
        if (bt_dump(&db->pager, t->root, stdout) != 0) return report(db);
    } else if (!strcmp(cmd, ".stats")) {
        printf("%u pages, %zu cached, %llu reads, %llu writes, %lld bytes in the log\n", db->pager.page_count,
               db->pager.nframes, (unsigned long long)db->pager.reads,
               (unsigned long long)db->pager.writes, (long long)db->pager.wal.size);
    } else if (!strcmp(cmd, ".help")) {
        puts(".tables        list tables\n"
             ".schema        show CREATE statements\n"
             ".btree TABLE   show the pages of a table's B+tree\n"
             ".check         verify every B+tree\n"
             ".stats         page cache counters\n"
             ".exit          leave");
    } else {
        fprintf(stderr, "error: unknown command '%s', try .help\n", cmd);
        return 1;
    }
    return 0;
}

typedef struct { char *s; size_t len, cap; } Buf;

static void append(Buf *b, const char *s, size_t n) {
    if (b->len + n + 1 > b->cap) {
        b->cap = (b->len + n + 1) * 2;
        b->s = realloc(b->s, b->cap);
        if (!b->s) {
            fprintf(stderr, "out of memory\n");
            exit(1);
        }
    }
    memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = '\0';
}

/* Runs every complete statement and dot command in the buffer and keeps the
 * rest. At end of input the last statement may omit its ';'. */
static int drain(Db *db, Buf *b, bool at_end, bool *quit) {
    int failed = 0;
    char *s = b->s;
    while (!*quit) {
        while (isspace((unsigned char)*s)) s++;
        if (!*s) break;
        char *end;
        if (*s == '.') {
            end = s + strcspn(s, "\n");
            char saved = *end;
            *end = '\0';
            failed |= meta(db, s, quit);
            *end = saved;
        } else {
            end = (char *)sql_stmt_end(s);
            if (!end && !at_end) break;
            if (!end) end = s + strlen(s);
            char saved = *end;
            *end = '\0';
            if (db_exec(db, s, print_row, stdout) != 0) failed |= report(db);
            *end = saved;
        }
        s = end;
    }
    b->len = strlen(s);
    memmove(b->s, s, b->len + 1);
    return failed;
}

static int shell(Db *db) {
    bool tty = is_terminal(stdin), quit = false;
    int failed = 0;
    Buf b = {0};
    char chunk[65536];
    append(&b, "", 0);
    if (tty) puts("mini-db - .help for commands, .exit to leave");
    for (;;) {
        if (tty) {
            fputs(b.len ? "   ...> " : db->in_txn ? "minidb*> " : "minidb> ", stdout);
            fflush(stdout);
        }
        if (!fgets(chunk, sizeof chunk, stdin)) break;
        append(&b, chunk, strlen(chunk));
        if (!tty) continue; /* scripts are read whole, then run */
        drain(db, &b, false, &quit);
        if (quit) break;
    }
    if (!quit) failed = drain(db, &b, true, &quit);
    free(b.s);
    return tty ? 0 : failed;
}

int main(int argc, char **argv) {
    if (argc < 2 || argc > 3) {
        fprintf(stderr, "usage: minidb FILE [SQL]\n");
        return 2;
    }
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    Db db;
    if (db_open(&db, argv[1], DEFAULT_CACHE) != 0) return report(&db);
    if (db.pager.recovered)
        fprintf(stderr, "note: recovered %u transactions after a crash\n", db.pager.recovered);
    int failed = argc == 3 ? (db_exec(&db, argv[2], print_row, stdout) != 0 ? report(&db) : 0) : shell(&db);
    if (db.in_txn) fprintf(stderr, "note: rolled back the open transaction\n");
    db_close(&db);
    return failed;
}
