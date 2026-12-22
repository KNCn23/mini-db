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
    size_t len = h % 10 == 0 ? h % (MAX_PAYLOAD + 1) : h % 60;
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
        if (i % 16 == 0) CHECK(pager_commit(&p) == 0);
    }
    CHECK(bt_insert(&p, root, keys[7], buf, 0) == BT_DUP);
    CHECK(bt_insert(&p, root, 1, buf, MAX_PAYLOAD + 1) == BT_ERR);
    CHECK(pager_commit(&p) == 0);
    CHECK(p.nframes <= 8);
    verify(&p, root, sorted, N);

    /* Rolled back work leaves no trace, even when it splits pages. */
    uint32_t pages = p.page_count;
    for (int i = 0; i < 2000; i++) CHECK(bt_insert(&p, root, sorted[i] + 1, buf, 500) == BT_OK);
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

int main(int argc, char **argv) {
    path = argc > 1 ? argv[1] : "test_btree.db";
    run("ascending", 1);
    run("descending", -1);
    run("shuffled", 0);
    return 0;
}
