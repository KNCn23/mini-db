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

.PHONY: test fuzz clean
test: $(BIN) test_btree test_crash
	./test_btree
	./test_crash
	./tests/run_tests.sh

fuzz: $(BIN)
	python3 tests/fuzz.py ./$(BIN) sqlite 50
	python3 tests/fuzz.py ./$(BIN) corrupt 500
	python3 tests/fuzz.py ./$(BIN) kill 30

clean:
	rm -f $(BIN) test_btree test_crash test_btree.db test_btree.db-wal
