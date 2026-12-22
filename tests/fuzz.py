#!/usr/bin/env python3
"""Randomised tests. Usage: fuzz.py MINIDB {sqlite|corrupt|kill} [ROUNDS] [SEED]

sqlite   runs random statements in mini-db and in SQLite and compares the results
corrupt  damages database files; mini-db may report an error but must never crash
kill     kills the process while it is writing; no statement may be lost halfway
"""
import os
import random
import sqlite3
import subprocess
import sys
import tempfile
import time

TEXTS = ["", "a", "ab", "b", "it's", "Zed", "çay", "x" * 40, "y" * 700]
BOUNDARY = [0, 1, -1, 2**63 - 1, -(2**63)]


def quote(v):
    return str(v) if isinstance(v, int) else "'" + v.replace("'", "''") + "'"


def run(binary, db, script):
    return subprocess.run([binary, db], input=script.encode(), capture_output=True, timeout=60)


def condition(r, depth=0):
    if depth < 3 and r.random() < 0.5:
        kind = r.choice(["AND", "AND", "OR", "NOT"])
        if kind == "NOT":
            return f"NOT ({condition(r, depth + 1)})"
        return f"({condition(r, depth + 1)} {kind} {condition(r, depth + 1)})"
    op = r.choice(["=", "<>", "!=", "<", "<=", ">", ">="])
    if r.random() < 0.25:
        pair = ["s", quote(r.choice(TEXTS))]
    else:
        value = r.choice(BOUNDARY) if r.random() < 0.1 else r.randint(-600, 600)
        pair = [r.choice(["id", "id", "n"]), r.choice([str(value), str(value), "n"])]
    if r.random() < 0.3:
        pair.reverse()
    return f"{pair[0]} {op} {pair[1]}"


def statement(r):
    kind = r.random()
    if kind < 0.2:  # change or delete rows, mostly in a narrow range
        where = condition(r)
        if r.random() < 0.8:
            low = r.randint(-3000, 3000)
            where = f"id >= {low} AND id < {low + r.randint(1, 300)} AND ({where})"
        if kind < 0.07:
            return f"DELETE FROM t WHERE {where}"
        if kind < 0.1:
            return f"UPDATE t SET id = {r.randint(-3000, 3000)} WHERE id = {r.randint(-3000, 3000)} OR {where}"
        what = r.choice([f"n = {r.randint(-600, 600)}", f"s = {quote(r.choice(TEXTS))}",
                         f"n = id, s = {quote(r.choice(TEXTS))}"])
        return f"UPDATE t SET {what} WHERE {where}"
    if kind < 0.6:
        rows = []
        for _ in range(r.choice([1, 1, 5, 40])):
            key = r.choice(BOUNDARY) if r.random() < 0.002 else r.randint(-3000, 3000)
            rows.append((key, r.randint(-600, 600), r.choice(TEXTS)))
        return "INSERT INTO t VALUES " + ", ".join(
            "(" + ", ".join(map(quote, row)) + ")" for row in rows)
    what = r.choice(["*", "id", "s, n", "COUNT(*)"])
    sql = f"SELECT {what} FROM t"
    if r.random() < 0.9:
        sql += " WHERE " + condition(r)
    if what != "COUNT(*)":
        if r.random() < 0.3:
            sql += f" LIMIT {r.randint(0, 20)}"
    return sql


def sqlite_round(binary, r, tmp):
    create = "CREATE TABLE t (id INTEGER PRIMARY KEY, n INT, s TEXT)"
    path = os.path.join(tmp, "a.db")
    reference = sqlite3.connect(":memory:", isolation_level=None)
    reference.execute(create)
    script, first = [], True
    if os.path.exists(path):
        os.remove(path)
    for _ in range(3):  # reopen the file between batches
        batch, want, errors, in_txn = ([create] if first else []), [], 0, False
        first = False
        for _ in range(120):
            if r.random() < 0.12:
                sql = r.choice(["COMMIT", "COMMIT", "ROLLBACK"]) if in_txn else "BEGIN"
                in_txn = not in_txn
            else:
                sql = statement(r)
            batch.append(sql)
            try:
                # mini-db always returns rows in key order; tell SQLite to do the same
                ordered = sql
                if sql.startswith("SELECT") and "COUNT" not in sql:
                    head, limit, tail = sql.partition(" LIMIT ")
                    ordered = head + " ORDER BY id" + limit + tail
                for row in reference.execute(ordered):
                    want.append("|".join(map(str, row)))
            except sqlite3.IntegrityError:
                errors += 1
        script += batch
        res = run(binary, path, ";\n".join(batch) + ";\n.check\n")
        got = res.stdout.decode().splitlines()
        if got and got[-1].startswith("free: "):  # .check adds this line if there are any
            got.pop()
        count = reference.execute("SELECT COUNT(*) FROM t").fetchone()[0]
        if in_txn:  # mini-db rolls back when it exits
            reference.execute("ROLLBACK")
        ok = (got[:-1] == want and got[-1].startswith(f"t: ok, {count} rows")
              and res.stderr.count(b"error:") == errors == res.stderr.count(b"duplicate primary key")
              and in_txn == (b"rolled back the open transaction" in res.stderr))
        if not ok:
            with open("fuzz-failure.sql", "w", encoding="utf-8") as f:
                f.write(";\n".join(script) + ";\n")
            sys.exit(f"MISMATCH (exit {res.returncode}), statements saved to fuzz-failure.sql\n"
                     + res.stderr.decode()[-500:])
    return reference.execute("SELECT COUNT(*) FROM t").fetchone()[0]


def corrupt_round(binary, r, tmp, clean):
    data = bytearray(clean)
    for _ in range(r.choice([1, 3, 20])):
        page = r.randrange(len(data) // 4096) * 4096
        # headers and slot arrays are the interesting part of a page
        at = page + r.randrange(64 if r.random() < 0.7 else 4096)
        data[at] = r.choice([0, 1, 255, r.randrange(256)])
    if r.random() < 0.1:
        del data[r.randrange(len(data)):]
    path = os.path.join(tmp, "bad.db")
    with open(path, "wb") as f:
        f.write(data)
    res = run(binary, path, ".check\nSELECT * FROM t;\nSELECT * FROM t WHERE id > 100;\n.btree t\n"
                            "INSERT INTO t VALUES (5001, 1, 'x');\nUPDATE t SET s = 'z' WHERE id < 900;\n"
                            "DELETE FROM t WHERE id > 700;\nINSERT INTO t VALUES (5002, 1, 'x');\nSELECT COUNT(*) FROM t;\n")
    if res.returncode not in (0, 1):
        with open("fuzz-failure.db", "wb") as f:
            f.write(data)
        sys.exit(f"CRASH (exit {res.returncode}), file saved to fuzz-failure.db\n"
                 + res.stderr.decode(errors="replace")[-2000:])
    return res.returncode


def kill_test(binary, r, tmp, rounds):
    path = os.path.join(tmp, "kill.db")
    script = os.path.join(tmp, "script.sql")
    run(binary, path, "CREATE TABLE log (n INT, s TEXT);")

    holder = subprocess.Popen([binary, path], stdin=subprocess.PIPE)
    time.sleep(0.5)
    second = run(binary, path, "SELECT COUNT(*) FROM log;")
    holder.communicate(b"")
    if second.returncode != 1 or b"in use" not in second.stderr:
        sys.exit("a second process could open a database that is in use")

    count = killed = recovered = 0
    for _ in range(rounds):
        with open(script, "w") as f:
            for n in range(count, count + 9000, 3):
                f.write("INSERT INTO log VALUES " + ", ".join(f"({n + i}, '{'x' * 200}')" for i in range(3)) + ";\n")
        with open(script) as f:
            p = subprocess.Popen([binary, path], stdin=f)
            time.sleep(r.uniform(0.03, 0.4))
            killed += p.poll() is None
            p.kill()
            p.wait()
        res = run(binary, path, ".check\nSELECT n FROM log;\n")
        got = res.stdout.decode().splitlines()[1:]
        recovered += b"recovered" in res.stderr
        if res.returncode or len(got) % 3 or len(got) < count or got != [str(n) for n in range(len(got))]:
            sys.exit(f"DAMAGED after kill: {len(got)} rows, {res.stderr.decode()}")
        count = len(got)
    if not recovered:
        sys.exit("the kill test never hit a database with a log; nothing was tested")
    print(f"ok  kill: {killed} of {rounds} processes killed, {recovered} recoveries, {count} rows intact")


def main():
    if len(sys.argv) < 3 or sys.argv[2] not in ("sqlite", "corrupt", "kill"):
        sys.exit(__doc__)
    binary, mode = os.path.abspath(sys.argv[1]), sys.argv[2]
    rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 50
    r = random.Random(int(sys.argv[4]) if len(sys.argv) > 4 else 1)
    with tempfile.TemporaryDirectory() as tmp:
        if mode == "sqlite":
            rows = sum(sqlite_round(binary, r, tmp) for _ in range(rounds))
            print(f"ok  sqlite: {rounds} rounds, {rounds * 360} statements, {rows} rows stored")
            return
        if mode == "kill":
            kill_test(binary, r, tmp, rounds)
            return
        path = os.path.join(tmp, "clean.db")
        keys = r.sample(range(5000), 1500)
        rows = ", ".join(f"({k}, {k * 7}, {quote(r.choice(TEXTS))})" for k in keys)
        run(binary, path, f"CREATE TABLE t (id INT PRIMARY KEY, n INT, s TEXT); INSERT INTO t VALUES {rows};"
                          "DELETE FROM t WHERE id > 1000 AND id < 2000;")
        with open(path, "rb") as f:
            clean = f.read()
        found = sum(corrupt_round(binary, r, tmp, clean) for _ in range(rounds))
        print(f"ok  corrupt: {rounds} damaged files, no crash, {found} reported as damaged")


main()
