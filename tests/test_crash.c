/* Crash tests: runs INSERTs on a simulated disk, cuts the power or fails one
 * operation at a random moment (also while creating or recovering the database)
 * and checks after reopening that
 *   - every transaction whose commit reported success is there, completely
 *   - rolled back, unfinished and failed work is not there at all
 *   - a commit that was interrupted is there completely or not at all
 */
#include "../src/minidb.h"
#include "fake_file.h"

#include <stdlib.h>
#include <string.h>

enum { LIVES = 8, PER_LIFE = 40, MAX_STMTS = LIVES * PER_LIFE, MAX_ROWS = 30 };
typedef enum { ABSENT, PRESENT, UNKNOWN, PENDING } Status; /* PENDING: in an open transaction */

static uint32_t seed;
static Db db;
static Status table, status[MAX_STMTS];
static int rows[MAX_STMTS], seen[MAX_STMTS], nstmts;
static int txn[MAX_STMTS], ntxns; /* which transaction a statement belongs to */
static long crashes, errors, recoveries;

static void die(const char *what) {
    fprintf(stderr, "FAILED seed %u: %s (last error: %s)\n", seed, what, db_error(&db));
    exit(1);
}

/* Unique, scattered keys, so that pages split all over the tree. */
static int64_t key_of(int stmt, int row) { return (stmt * MAX_ROWS + row) * 40503 % 1048576; }
static int text_len(int64_t key) { return (int)(key % 8 ? key % 50 : key % 700); }

static void see(void *ctx, const Value *v, int n) {
    (void)ctx;
    int stmt = (int)v[1].i, row = (int)v[2].i;
    if (n != 4 || stmt < 0 || stmt >= nstmts || row < 0 || row >= rows[stmt] ||
        v[0].i != key_of(stmt, row) || v[3].len != (size_t)text_len(v[0].i))
        die("row with wrong content");
    seen[stmt]++;
}

static void verify(void) {
    TreeStats st;
    bool exists = db_table(&db, "t") != NULL;
    if (table != UNKNOWN && exists != (table == PRESENT)) die("table lost or resurrected");
    table = exists ? PRESENT : ABSENT;
    if (bt_check(&db.pager, db.pager.catalog_root, &st) != BT_OK) die("damaged catalog");
    memset(seen, 0, sizeof seen);
    if (exists) {
        if (bt_check(&db.pager, db_table(&db, "t")->root, &st) != BT_OK) die("damaged table");
        if (db_exec(&db, "SELECT * FROM t", see, NULL) != 0) die("cannot read the table");
    }
    static int fate[MAX_STMTS + LIVES * PER_LIFE + 1]; /* 0: not met, 1: absent, 2: present */
    memset(fate, 0, sizeof fate);
    for (int i = 0; i < nstmts; i++) {
        if (seen[i] != 0 && seen[i] != rows[i]) die("half a statement");
        if (status[i] == PRESENT && !seen[i]) die("successful statement lost");
        if (status[i] == ABSENT && seen[i]) die("failed statement resurrected");
        if (status[i] == PENDING) {
            if (!seen[i]) die("transaction does not see its own rows");
            continue;
        }
        if (status[i] == UNKNOWN) {
            int now = seen[i] ? 2 : 1;
            if (fate[txn[i]] && fate[txn[i]] != now) die("half a transaction");
            fate[txn[i]] = now;
        }
        status[i] = seen[i] ? PRESENT : ABSENT;
    }
}

static Status outcome(int rc) {
    if (rc == 0) return PRESENT;
    errors++;
    return db.pager.broken ? UNKNOWN : ABSENT;
}

/* Settles every statement of the open transaction. */
static void settle(Status s) {
    for (int i = 0; i < nstmts; i++)
        if (status[i] == PENDING) status[i] = s;
}

static void insert(void) {
    static char sql[MAX_ROWS * 800];
    static char text[701];
    memset(text, 'x', sizeof text - 1);
    int s = nstmts++, n = 0;
    rows[s] = 1 + (int)(fake_random() % MAX_ROWS);
    for (int r = 0; r < rows[s]; r++) {
        int64_t k = key_of(s, r);
        n += snprintf(sql + n, sizeof sql - (size_t)n, "%s(%lld, %d, %d, '%.*s')",
                      r ? ", " : "INSERT INTO t VALUES ", (long long)k, s, r, text_len(k), text);
    }
    bool duplicate = fake_random() % 8 == 0;
    if (duplicate) snprintf(sql + n, sizeof sql - (size_t)n, ", (%lld, 0, 0, '')", (long long)key_of(s, 0));
    int rc = db_exec(&db, sql, see, NULL);
    if (rc == 0 && duplicate) die("duplicate key accepted");
    status[s] = rc == 0 && db.in_txn ? PENDING : outcome(rc);
    txn[s] = ntxns;
}

static void step(void) {
    if (!db.in_txn) {
        ntxns++;
        if (fake_random() % 4 == 0 && db_exec(&db, "BEGIN", see, NULL) != 0) die("BEGIN failed");
    } else if (fake_random() % 8 == 0) {
        bool keep = fake_random() % 3 != 0;
        int rc = db_exec(&db, keep ? "COMMIT" : "ROLLBACK", see, NULL);
        if (!keep && rc != 0) die("ROLLBACK failed");
        settle(keep ? outcome(rc) : ABSENT);
        return;
    }
    insert();
}

static void arm(void) {
    static const Fault kinds[] = {FAULT_POWER, FAULT_POWER, FAULT_POWER, FAULT_ONCE, FAULT_ONCE, FAULT_NONE};
    static const uint32_t spans[] = {25, 400, 3000};
    /* One call per line: the order inside an expression is up to the compiler. */
    Fault kind = kinds[fake_random() % 6];
    uint32_t span = spans[fake_random() % 3];
    fake_arm(kind, 1 + (int)(fake_random() % span));
}

static void run(void) {
    fake_reset(seed);
    table = ABSENT;
    nstmts = ntxns = 0;
    for (int life = 0; life < LIVES; life++) {
        bool early = fake_random() % 2;
        if (early) arm();
        if (db_open(&db, "db", 8) == 0) {
            recoveries += db.pager.recovered > 0;
            if (!early) {
                verify();
                arm();
            }
            if (!db_table(&db, "t")) {
                if (table == PRESENT) die("table lost");
                table = outcome(db_exec(&db, "CREATE TABLE t (id INT PRIMARY KEY, stmt INT, r INT, s TEXT)", see, NULL));
            }
            if (db_table(&db, "t"))
                for (int i = 0; i < PER_LIFE && !db.pager.broken; i++) step();
            if (!db.pager.broken && !fake_power_is_off()) {
                fake_arm(FAULT_NONE, 0);
                verify(); /* the running session agrees as well */
            }
            settle(ABSENT); /* closing rolls back */
            db_close(&db);
        } else if (!fake_struck()) {
            die("cannot reopen");
        }
        crashes += fake_struck() != 0;
        fake_power_cycle();
    }
    if (db_open(&db, "db", 8) != 0) die("cannot reopen at the end");
    verify();
    db_close(&db);
}

int main(int argc, char **argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 1000;
    uint32_t first = argc > 2 ? (uint32_t)atoi(argv[2]) : 1;
    for (seed = first; seed < first + (uint32_t)rounds; seed++) run();
    fake_reset(1);
    printf("ok  crash: %d databases, %ld faults, %ld failed statements, %ld recoveries\n", rounds,
           crashes, errors, recoveries);
    return 0;
}
