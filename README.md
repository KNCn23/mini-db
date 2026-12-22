# mini-db

A small SQL database written from scratch in ~1,700 lines of dependency-free C11: a page cache,
an on-disk **B+tree**, a hand-written SQL parser and an executor that turns primary-key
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
SQL text ──▶ lexer + parser ──▶ executor ──▶ B+tree ──▶ pager ──▶ file
  sql.c       statement tree     exec.c      btree.c    pager.c   4 KiB pages
```

- **Pager** - an LRU cache of 4 KiB pages. Dirty pages are never evicted, so nothing reaches the
  file before a statement succeeds. A failed statement is undone by forgetting its dirty pages:
  in `INSERT INTO t VALUES (7), (8), (7)` either all rows arrive or none.
- **B+tree** - 64-bit integer keys and variable-length rows in slotted pages, leaves linked for
  range scans. A root never moves when it splits, so the catalog never has to be updated.
  Appending in key order leaves full pages behind instead of half-empty ones.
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
[EXPLAIN] SELECT *|cols|COUNT(*) FROM name [WHERE condition] [LIMIT n];
```

Conditions combine `= <> != < <= > >=` with `AND`, `OR`, `NOT` and parentheses. The primary key
must be an `INT`; a table without one keeps insertion order. Rows come back in key order.

Shell commands: `.tables` `.schema` `.btree TABLE` `.check` `.stats` `.help` `.exit`

## Build and test

```bash
make            # any C11 compiler, no dependencies
make test       # B+tree tests and golden-file SQL tests
make fuzz       # randomised tests, needs Python 3
```

- **B+tree tests** compare 20,000 rows per insertion order with a model, using a cache of only
  8 pages so that eviction happens constantly.
- **`fuzz.py sqlite`** runs random statements in both mini-db and SQLite and compares every row.
- **`fuzz.py corrupt`** flips bytes in database files and checks that mini-db never crashes.

## Limits

- **Not crash-safe yet.** A power cut or a killed process in the middle of a write can damage the
  file. This is what the write-ahead log below is for.
- One process at a time; there is no file locking.
- No `UPDATE`, `DELETE`, `NULL`, `JOIN`, `ORDER BY` or secondary indexes.
- A row holds at most 1,000 bytes and 32 columns.

## Roadmap

1. Write-ahead log with crash recovery, then `BEGIN` / `COMMIT` / `ROLLBACK`
2. `DELETE` and `UPDATE` with page merging
3. Secondary indexes
4. A WebAssembly build that shows the B+tree splitting live in the browser

## License

MIT
