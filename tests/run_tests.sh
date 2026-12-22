#!/bin/sh
# Golden-file tests: NAME.sql -> stdout must equal NAME.expect; stderr must equal
# NAME.expect_err, or be empty when there is no such file.
cd "$(dirname "$0")" || exit 1
bin=${MINIDB:-../minidb}
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT
pass=0 fail=0

check() { # name expected actual
    if diff "$2" "$3" >"$tmp/diff" 2>&1; then
        pass=$((pass + 1))
    else
        fail=$((fail + 1)); echo "FAIL $1"; cat "$tmp/diff"
    fi
}

: >"$tmp/empty"
for sql in [0-9]*.sql; do
    n=${sql%.sql}
    "$bin" "$tmp/$n.db" <"$sql" >"$tmp/out" 2>"$tmp/err"
    tr -d '\r' <"$tmp/err" >"$tmp/err2"
    check "$n" "$n.expect" "$tmp/out"
    want=$tmp/empty
    [ -f "$n.expect_err" ] && want=$n.expect_err
    check "$n (stderr)" "$want" "$tmp/err2"
done

# Data survives a restart.
"$bin" "$tmp/01_basics.db" "SELECT name FROM users WHERE id = 3" >"$tmp/out" 2>&1
echo Deniz >"$tmp/want"
check "reopen" "$tmp/want" "$tmp/out"

# A foreign file is refused and left alone.
echo "precious notes" >"$tmp/notes.txt"
cp "$tmp/notes.txt" "$tmp/copy.txt"
if "$bin" "$tmp/notes.txt" "CREATE TABLE t (x INT)" 2>/dev/null; then
    fail=$((fail + 1)); echo "FAIL foreign file was accepted"
fi
check "foreign file" "$tmp/copy.txt" "$tmp/notes.txt"

echo "$pass passed, $fail failed"
[ "$fail" -eq 0 ]
