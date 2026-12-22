CC      ?= cc
CFLAGS  ?= -O2 -std=c11 -Wall -Wextra -Wpedantic
LIB     := src/wal.c src/pager.c src/btree.c src/sql.c src/exec.c
SRC     := src/file.c $(LIB) src/main.c
BIN     := minidb

$(BIN): $(SRC) src/minidb.h
	$(CC) $(CFLAGS) -o $@ $(SRC)

test_btree: tests/test_btree.c src/file.c $(LIB) src/minidb.h
	$(CC) $(CFLAGS) -o $@ tests/test_btree.c src/file.c $(LIB)

# A simulated disk replaces src/file.c; the small limit makes checkpoints frequent.
test_crash: tests/test_crash.c tests/fake_file.c tests/fake_file.h $(LIB) src/minidb.h
	$(CC) $(CFLAGS) -DWAL_LIMIT=60000 -o $@ tests/test_crash.c tests/fake_file.c $(LIB)

# The page size of the browser demo: many small pages and deep trees.
SMALL := -DPAGE_SIZE=256 -DMAX_PAYLOAD=49
test_small: tests/test_btree.c src/file.c $(LIB) src/minidb.h
	$(CC) $(CFLAGS) $(SMALL) -o $@ tests/test_btree.c src/file.c $(LIB)

# Browser demo; needs Zig as a WebAssembly compiler: pip install ziglang==0.17.1
ZIGCC ?= python3 -m ziglang cc
EXPORTS := demo_alloc demo_start demo_statement_end demo_run demo_state demo_power_cut
web: web/minidb.wasm
web/minidb.wasm: web/wasm.c web/mem_file.c $(LIB) src/minidb.h
	$(ZIGCC) -target wasm32-wasi -mexec-model=reactor -Os -std=c11 -Wall -Wextra $(SMALL) -DWAL_LIMIT=13000 \
		-o $@ web/wasm.c web/mem_file.c $(LIB) $(foreach f,$(EXPORTS),-Wl,--export=$(f))

test_web: web/minidb.wasm
	node web/test.mjs

.PHONY: test fuzz web test_web clean
test: $(BIN) test_btree test_small test_crash
	./test_btree
	./test_small
	./test_crash
	./tests/run_tests.sh

fuzz: $(BIN)
	python3 tests/fuzz.py ./$(BIN) sqlite 50
	python3 tests/fuzz.py ./$(BIN) corrupt 500
	python3 tests/fuzz.py ./$(BIN) kill 30

clean:
	rm -f $(BIN) test_btree test_small test_crash test_btree.db test_btree.db-wal web/minidb.wasm
