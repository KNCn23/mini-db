/* B+tree tests against a simple in-memory model, with a tiny page cache so that
 * eviction and re-reading from disk are exercised all the time. */
#include "../src/minidb.h"

#include <stdlib.h>
#include <string.h>

#define CHECK(c) \
    do { \
        if (!(c)) { \
            fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
            exit(1); \
        } \
    } while (0)

enum { N = 20000 };
static const char *path;

static uint32_t rng = 12345;
static uint32_t rnd(void) {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

/* The payload is derived from the key, so any mix-up is noticed. */
static size_t payload(int64_t key, uint8_t *out) {
    uint32_t h = (uint32_t)((uint64_t)key * 2654435761u >> 7);
    size_t len = h % 10 == 0 ? h % (MAX_PAYLOAD + 1) : h % (MAX_PAYLOAD < 60 ? MAX_PAYLOAD : 60);
    for (size_t i = 0; i < len; i++) out[i] = (uint8_t)(h + i);
    return len;
}

static void verify(Pager *p, uint32_t root, const int64_t *sorted, int n) {
    TreeStats st;
    CHECK(bt_check(p, root, &st) == BT_OK);
    CHECK(st.rows == (uint64_t)n);
    Cursor c;
    CHECK(bt_seek(&c, p, root, INT64_MIN) == BT_OK);
    for (int i = 0; i < n; i++) {
        uint8_t want[MAX_PAYLOAD];
        const uint8_t *got;
        size_t len;
        int64_t key;
        CHECK(bt_valid(&c));
        bt_entry(&c, &key, &got, &len);
        CHECK(key == sorted[i]);
        CHECK(len == payload(key, want) && memcmp(got, want, len) == 0);
        CHECK(bt_next(&c) == BT_OK);
    }
    CHECK(!bt_valid(&c));
}

static void run(const char *name, int step) {
    static int64_t keys[N], sorted[N];
    for (int i = 0; i < N; i++) keys[i] = sorted[i] = ((int64_t)i - N / 2) * 3;
    if (step < 0) for (int i = 0; i < N; i++) keys[i] = sorted[N - 1 - i];
    if (step == 0) for (int i = N - 1; i > 0; i--) {
        int j = (int)(rnd() % (uint32_t)(i + 1));
        int64_t t = keys[i];
        keys[i] = keys[j];
        keys[j] = t;
    }

    remove(path);
    Pager p;
    bool created;
    uint8_t buf[MAX_PAYLOAD];
    CHECK(pager_open(&p, path, 8, &created) == 0 && created);
    CHECK(bt_create(&p, &p.catalog_root) == BT_OK);
    uint32_t root = p.catalog_root;
    for (int i = 0; i < N; i++) {
        CHECK(bt_insert(&p, root, keys[i], buf, payload(keys[i], buf)) == BT_OK);
        if (i % 64 == 0) CHECK(pager_commit(&p) == 0);
    }
    CHECK(bt_insert(&p, root, keys[7], buf, 0) == BT_DUP);
    CHECK(bt_insert(&p, root, 1, buf, MAX_PAYLOAD + 1) == BT_ERR);
    CHECK(pager_commit(&p) == 0);
    CHECK(p.nframes <= 8);
    verify(&p, root, sorted, N);

    /* Rolled back work leaves no trace, even when it splits pages. */
    uint32_t pages = p.page_count;
    for (int i = 0; i < 2000; i++) CHECK(bt_insert(&p, root, sorted[i] + 1, buf, MAX_PAYLOAD / 2) == BT_OK);
    CHECK(p.page_count > pages);
    pager_rollback(&p);
    CHECK(p.page_count == pages);
    verify(&p, root, sorted, N);
    pager_close(&p);

    /* Everything is still there after reopening. */
    CHECK(pager_open(&p, path, 8, &created) == 0 && !created);
    verify(&p, p.catalog_root, sorted, N);
    for (int i = 0; i < 2000; i++) { /* seek lands on the next larger key */
        int k = (int)(rnd() % N);
        Cursor c;
        CHECK(bt_seek(&c, &p, root, sorted[k] - (int64_t)(rnd() % 3)) == BT_OK && bt_valid(&c));
        int64_t key;
        const uint8_t *d;
        size_t len;
        bt_entry(&c, &key, &d, &len);
        CHECK(key == sorted[k]);
        bt_close(&c);
    }
    TreeStats st;
    CHECK(bt_check(&p, root, &st) == BT_OK);
    pager_close(&p);
    remove(path);
    printf("ok  btree %s: %d rows, depth %d, %u pages\n", name, N, st.depth, st.leaves + st.interiors);
}

/* Every page is either in the tree, free, or the file header. */
static TreeStats account(Pager *p, uint32_t root) {
    TreeStats st;
    uint32_t unused;
    CHECK(bt_check(p, root, &st) == BT_OK);
    CHECK(pager_count_free(p, &unused) == 0);
    CHECK(1 + st.leaves + st.interiors + unused == p->page_count);
    return st;
}

/* Grows and shrinks a tree at random, then empties it in the given order. */
static void churn(const char *name, int order) {
    enum { M = 30000 };
    static bool there[M];
    memset(there, 0, sizeof there);
    remove(path);
    Pager p;
    bool created;
    uint8_t buf[MAX_PAYLOAD];
    CHECK(pager_open(&p, path, 8, &created) == 0 && created);
    CHECK(bt_create(&p, &p.catalog_root) == BT_OK);
    uint32_t root = p.catalog_root, n = 0;
    int depth = 0;
    for (int i = 0; i < 120000; i++) {
        int k = (int)(rnd() % M);
        bool grow = rnd() % 10 < (i / 30000 % 2 ? 2u : 8u);
        if (grow) {
            CHECK(bt_insert(&p, root, k, buf, payload(k, buf)) == (there[k] ? BT_DUP : BT_OK));
            n += !there[k];
            there[k] = true;
        } else {
            CHECK(bt_delete(&p, root, k) == (there[k] ? BT_OK : BT_MISSING));
            n -= there[k];
            there[k] = false;
        }
        if (i % 500 == 0) {
            TreeStats st = account(&p, root);
            CHECK(st.rows == n);
            if (st.depth > depth) depth = st.depth;
            CHECK(pager_commit(&p) == 0);
        }
    }
    CHECK(depth >= 3);
    static int64_t left[M];
    int m = 0;
    for (int k = 0; k < M; k++) if (there[k]) left[m++] = k;
    verify(&p, root, left, m);
    if (order < 0) for (int i = 0; i < m / 2; i++) {
        int64_t t = left[i];
        left[i] = left[m - 1 - i];
        left[m - 1 - i] = t;
    }
    if (order == 0) for (int i = m - 1; i > 0; i--) {
        int j = (int)(rnd() % (uint32_t)(i + 1));
        int64_t t = left[i];
        left[i] = left[j];
        left[j] = t;
    }
    for (int i = 0; i < m; i++) {
        CHECK(bt_delete(&p, root, left[i]) == BT_OK);
        if (i % 200 == 0) CHECK(account(&p, root).rows == (uint64_t)(m - 1 - i));
    }
    TreeStats st = account(&p, root);
    CHECK(st.rows == 0 && st.leaves == 1 && st.interiors == 0);

    /* Free pages are used again before the file grows. */
    uint32_t pages = p.page_count;
    CHECK(pager_commit(&p) == 0);
    for (int k = 0; k < m / 2; k++) CHECK(bt_insert(&p, root, k, buf, payload(k, buf)) == BT_OK);
    account(&p, root);
    CHECK(p.page_count == pages);
    CHECK(pager_commit(&p) == 0);
    pager_close(&p);
    CHECK(pager_open(&p, path, 8, &created) == 0);
    account(&p, p.catalog_root);
    pager_close(&p);
    remove(path);
    printf("ok  btree delete %s: %d rows, depth %d, %u pages\n", name, m, depth, pages);
}

int main(int argc, char **argv) {
    path = argc > 1 ? argv[1] : "test_btree.db";
    run("ascending", 1);
    run("descending", -1);
    run("shuffled", 0);
    churn("ascending", 1);
    churn("descending", -1);
    churn("shuffled", 0);
    return 0;
}
