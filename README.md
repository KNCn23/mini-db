# mini-db

**[Try it in your browser](https://kncn23.github.io/mini-db/)**: insert rows, watch the B+tree split and merge, then cut the
power.

A small SQL database written from scratch in ~2,600 lines of dependency-free C11: an
on-disk **B+tree**, a **write-ahead log** with crash recovery, a hand-written SQL parser and an executor that turns primary-key
conditions into index range scans.

```
$ ./minidb shop.db
minidb> CREATE TABLE users (id INT PRIMARY KEY, name TEXT, age INT);
minidb> INSERT INTO users VALUES (1, 'Ada', 36), (2, 'Deniz', 31), (3, 'Linus', 54);
minidb> SELECT name, age FROM users WHERE id >= 2 AND NOT age > 50;
Deniz|31
minidb> EXPLAIN SELECT * FROM users WHERE id > 1 AND id < 3;
SEARCH users USING PRIMARY KEY (id = 2)
```

## How it works

```
SQL text ──▶ lexer + parser ──▶ executor ──▶ B+tree ──▶ pager ──▶ log ──▶ database file
  sql.c       statement tree     exec.c      btree.c    pager.c   wal.c     4 KiB pages
```

- **Pager** - an LRU cache of 4 KiB pages. Dirty pages are never evicted, so nothing reaches the
  file before a commit, and `ROLLBACK` just forgets them. A page that a transaction changes
  again is copied first, so a failing statement can be undone on its own: in
  `INSERT INTO t VALUES (7), (8), (7)` either all rows arrive or none, and the transaction around
  it goes on.
- **Write-ahead log** - a transaction's pages go to `FILE-wal` and are synced there before the
  database file is touched. After a crash, opening the database replays every complete transaction
  from the log; checksums show where it ends. Once the log reaches 4 MiB a checkpoint syncs the
  database and empties it.
- **B+tree** - 64-bit integer keys and variable-length rows in slotted pages, leaves linked for
  range scans. A root never moves when it splits, so the catalog never has to be updated.
  Appending in key order leaves full pages behind instead of half-empty ones. After a delete, a
  page less than a quarter full is merged or evened out with a neighbour. Emptied pages go to a
  free list and are used again before the file grows.
- **Catalog** - the list of tables is itself a B+tree in the same file.
- **Executor** - `id > 10 AND 20 >= id` becomes one seek plus a walk along the leaves; any other
  condition is a full scan. `EXPLAIN` shows which one you get.
- **File format** - little-endian on every machine. Pages read from disk are validated before
  use, so a damaged file gives an error message rather than a crash.

Look inside a table with `.btree`:

```
minidb> .btree t
interior 2: 3 children, 1% full
  leaf 4: 177 rows, keys 1..177, 100% full
  leaf 3: 177 rows, keys 178..354, 100% full
  leaf 5: 46 rows, keys 355..400, 26% full
```

## SQL

```sql
CREATE TABLE name (col INT|TEXT [PRIMARY KEY], ...);
INSERT INTO name VALUES (...), (...);
SELECT *|cols|COUNT(*) FROM name [WHERE condition] [LIMIT n];
UPDATE name SET col = value|other_col, ... [WHERE condition];
DELETE FROM name [WHERE condition];
BEGIN; ... COMMIT;      -- or ROLLBACK;
```

`EXPLAIN` works in front of `SELECT`, `UPDATE` and `DELETE`. Conditions combine `= <> != < <= > >=` with `AND`, `OR`, `NOT` and parentheses. The primary key
must be an `INT`; a table without one keeps insertion order. Rows come back in key order. An `UPDATE` may change primary keys, and the
result never depends on the order in which rows are processed.

Without `BEGIN` every statement is its own transaction and waits for the disk; grouping them makes
loading data much faster. `CREATE TABLE` can be rolled back too. A transaction still open when the
shell exits is rolled back. If `COMMIT` itself fails, so is the whole transaction.

Shell commands: `.tables` `.schema` `.btree TABLE` `.check` `.stats` `.help` `.exit`

## Build and test

```bash
make            # any C11 compiler, no dependencies
make test       # B+tree, crash and golden-file SQL tests
make fuzz       # randomised tests, needs Python 3
make web        # browser demo in web/, needs Zig: pip install ziglang==0.17.1
```

- **B+tree tests** compare 20,000 rows per insertion order with a model, using a cache of only
  8 pages so that eviction happens constantly. Trees also grow and shrink at random until they
  are empty, and every page must be accounted for: in a tree or in the free list.
- **Crash tests** swap the file layer for a simulated disk on which every unsynced 512-byte
  sector may or may not survive a power cut. They cut the power or fail a single operation at
  random moments, also during creation and recovery, then compare the whole table with a model:
  every committed transaction is there, and none is there halfway.
- The B+tree tests also run with 256-byte pages, which gives trees of five levels.
- **`fuzz.py sqlite`** runs random statements and transactions in both mini-db and SQLite and compares every row.
- **`fuzz.py corrupt`** flips bytes in database files and checks that mini-db never crashes.
- **`fuzz.py kill`** kills the real process while it is writing and checks what is left.

## Browser demo

`web/` compiles the same C code to WebAssembly (about 55 KB) and draws what the pager and the
B+tree report. Only the file layer is different: it keeps every file twice, as written and as
synced, and *Cut the power* throws away the first. Pages are 256 bytes there to make splits
visible.

```bash
make web && python3 -m http.server --directory web
```

## Limits

- One process at a time: the file is locked while it is open.
- The pages changed by a transaction stay in memory until it ends.
- After a crash, keep `FILE` and `FILE-wal` together until the database has been opened again.
- No `NULL`, `JOIN`, `ORDER BY`, `DROP TABLE`, arithmetic or secondary indexes.
- The file never shrinks; space from deleted rows is used again.
- A row holds at most 1,000 bytes and 32 columns.

## Roadmap

1. Secondary indexes
2. `ORDER BY` and arithmetic

## License

MIT
