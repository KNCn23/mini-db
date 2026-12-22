/* Crash tests: runs random statements and transactions on a simulated disk, cuts
 * the power or fails one operation at a random moment (also while creating or
 * recovering the database) and compares the whole table with a model:
 *   - after reopening, it holds exactly the transactions whose commit succeeded
 *   - only a commit that was interrupted may be there or not, but never halfway
 *   - a failed statement changes nothing
 */
#include "../src/minidb.h"
#include "fake_file.h"

#include <stdlib.h>
#include <string.h>

enum { LIVES = 8, PER_LIFE = 40, KEYS = 2500, MAX_ROWS = 40, TEXT = 400 };

/* A row is (id, version, text); the text depends on the version only. */
typedef struct {
    bool table;
    int version[KEYS]; /* 0: no such row */
} State;

static uint32_t seed;
static Db db;
static State committed, working, maybe, seen;
static bool in_doubt; /* a commit was interrupted: the disk has committed or maybe */
static int versions;
static char text[TEXT + 1], sql[MAX_ROWS * (TEXT + 60)];
static long faults, failures, recoveries;

static void die(const char *what) {
    fprintf(stderr, "FAILED seed %u: %s (last error: %s)\n", seed, what, db_error(&db));
    exit(1);
}

static uint32_t below(uint32_t n) { return fake_random() % n; }
static int text_len(int version) { return version % 5 ? version * 7 % 60 : version * 7 % TEXT; }
static bool same(const State *a, const State *b) { return memcmp(a, b, sizeof *a) == 0; }

static void see(void *ctx, const Value *v, int n) {
    (void)ctx;
    if (n != 3 || v[0].i < 0 || v[0].i >= KEYS || v[1].i < 1 || v[1].i > versions ||
        v[2].len != (size_t)text_len((int)v[1].i) || memcmp(v[2].s, text, v[2].len) != 0)
        die("row with wrong content");
    seen.version[v[0].i] = (int)v[1].i;
}

/* Reads the database into seen; false if an injected fault got in the way. */
static bool look(void) {
    memset(&seen, 0, sizeof seen);
    seen.table = db_table(&db, "t") != NULL;
    if (db_check(&db, NULL) == 0 && (!seen.table || db_exec(&db, "SELECT * FROM t", see, NULL) == 0))
        return true;
    if (!fake_struck()) die("damaged database");
    return false;
}

static void write_sql(State *next) {
    int v = ++versions, n = 0;
    uint32_t kind = below(10), from = below(KEYS), to = from + below(below(4) ? 60 : 900);
    *next = working;
    if (!working.table) {
        strcpy(sql, "CREATE TABLE t (id INT PRIMARY KEY, version INT, s TEXT)");
        next->table = true;
    } else if (kind < 5) {
        for (int rows = 1 + (int)below(MAX_ROWS), r = 0; r < rows; r++) {
            uint32_t id = below(KEYS);
            /* mostly free keys; now and then a duplicate, which must undo the statement */
            for (int tries = 0; tries < 40 && next->version[id]; tries++) id = below(KEYS);
            n += snprintf(sql + n, sizeof sql - (size_t)n, "%s(%u, %d, '%.*s')",
                          r ? ", " : "INSERT INTO t VALUES ", id, v, text_len(v), text);
            if (next->version[id]) {
                *next = working;
                next->version[0] = -1; /* must fail */
                return;
            }
            next->version[id] = v;
        }
    } else if (kind < 7) {
        snprintf(sql, sizeof sql, "DELETE FROM t WHERE id >= %u AND id < %u", from, to);
        for (uint32_t k = from; k < to && k < KEYS; k++) next->version[k] = 0;
    } else if (kind < 9) {
        snprintf(sql, sizeof sql, "UPDATE t SET version = %d, s = '%.*s' WHERE id >= %u AND id < %u", v,
                 text_len(v), text, from, to);
        for (uint32_t k = from; k < to && k < KEYS; k++)
            if (next->version[k]) next->version[k] = v;
    } else {
        to %= KEYS;
        snprintf(sql, sizeof sql, "UPDATE t SET id = %u WHERE id = %u", to, from);
        if (from != to && working.version[from]) {
            next->version[to] = working.version[to] ? 0 : working.version[from];
            next->version[from] = 0;
            if (working.version[to]) next->version[0] = -1; /* duplicate */
        }
    }
}

/* Takes note of what a commit of next has led to. */
static void settle(int rc, const State *next) {
    if (rc == 0) {
        committed = working = *next;
        return;
    }
    if (!fake_struck()) die("commit failed for no reason");
    failures++;
    working = committed;
    if (db.pager.broken) {
        maybe = *next;
        in_doubt = true;
    }
}

static void step(void) {
    static State next;
    if (!db.in_txn && below(4) == 0) {
        if (db_exec(&db, "BEGIN", see, NULL) != 0) die("BEGIN failed");
    } else if (db.in_txn && below(8) == 0) {
        if (below(3)) {
            next = working;
            settle(db_exec(&db, "COMMIT", see, NULL), &next);
        } else {
            if (db_exec(&db, "ROLLBACK", see, NULL) != 0) die("ROLLBACK failed");
            working = committed;
        }
        return;
    }
    write_sql(&next);
    int rc = db_exec(&db, sql, see, NULL);
    if (next.version[0] == -1) {
        if (rc == 0) die("duplicate key accepted");
    } else if (!db.in_txn) {
        settle(rc, &next);
    } else if (rc == 0) {
        working = next;
    } else {
        if (!fake_struck()) die("statement failed for no reason");
        failures++;
    }
}

static void arm(void) {
    static const Fault kinds[] = {FAULT_POWER, FAULT_POWER, FAULT_POWER, FAULT_ONCE, FAULT_ONCE, FAULT_NONE};
    static const uint32_t spans[] = {25, 400, 3000};
    /* One call per line: the order inside an expression is up to the compiler. */
    Fault kind = kinds[below(6)];
    uint32_t span = spans[below(3)];
    fake_arm(kind, 1 + (int)below(span));
}

/* After opening: settles what was in doubt and compares with the model. */
static bool verify_opened(void) {
    if (!look()) return false;
    if (in_doubt && same(&seen, &maybe)) committed = maybe;
    if (!same(&seen, &committed)) die("wrong content after reopening");
    in_doubt = false;
    working = committed;
    return true;
}

static void run(void) {
    fake_reset(seed);
    memset(&committed, 0, sizeof committed);
    working = committed;
    in_doubt = false;
    versions = 0;
    for (int life = 0; life < LIVES; life++) {
        bool early = below(2);
        if (early) arm();
        if (db_open(&db, "db", 8) == 0) {
            recoveries += db.pager.recovered > 0;
            if (verify_opened()) {
                if (!early) arm();
                for (int i = 0; i < PER_LIFE && !db.pager.broken && !fake_power_is_off(); i++) step();
                if (!db.pager.broken && !fake_power_is_off()) {
                    fake_arm(FAULT_NONE, 0);
                    look();
                    if (!same(&seen, &working)) die("wrong content in the running session");
                }
            }
            db_close(&db); /* rolls back an open transaction */
        } else if (!fake_struck()) {
            die("cannot reopen");
        }
        faults += fake_struck() != 0;
        fake_power_cycle();
    }
    if (db_open(&db, "db", 8) != 0) die("cannot reopen at the end");
    verify_opened();
    db_close(&db);
}

int main(int argc, char **argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 1000;
    uint32_t first = argc > 2 ? (uint32_t)atoi(argv[2]) : 1;
    for (int i = 0; i < TEXT; i++) text[i] = (char)('a' + i % 26);
    for (seed = first; seed < first + (uint32_t)rounds; seed++) run();
    fake_reset(1);
    printf("ok  crash: %d databases, %ld faults, %ld failed statements, %ld recoveries\n", rounds, faults,
           failures, recoveries);
    return 0;
}
