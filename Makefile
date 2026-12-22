CC      ?= cc
CFLAGS  ?= -O2 -std=c11 -Wall -Wextra -Wpedantic
SRC     := src/pager.c src/btree.c src/sql.c src/exec.c src/main.c
BIN     := minidb

$(BIN): $(SRC) src/minidb.h
	$(CC) $(CFLAGS) -o $@ $(SRC)

test_btree: tests/test_btree.c src/pager.c src/btree.c src/minidb.h
	$(CC) $(CFLAGS) -o $@ tests/test_btree.c src/pager.c src/btree.c

.PHONY: test fuzz clean
test: $(BIN) test_btree
	./test_btree
	./tests/run_tests.sh

fuzz: $(BIN)
	python3 tests/fuzz.py ./$(BIN) sqlite 50
	python3 tests/fuzz.py ./$(BIN) corrupt 500

clean:
	rm -f $(BIN) test_btree test_btree.db
