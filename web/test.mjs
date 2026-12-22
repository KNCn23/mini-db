// Checks the WebAssembly build: SQL works, and a power cut loses no committed row.
import { readFile } from "node:fs/promises";
import assert from "node:assert/strict";

const env = new Proxy({}, { get: () => () => 52 });
const bytes = await readFile(new URL("minidb.wasm", import.meta.url));
const { instance } = await WebAssembly.instantiate(bytes, { wasi_snapshot_preview1: env });
const db = instance.exports;
db._initialize?.();

const pass = (text) => {
  const data = new TextEncoder().encode(text + "\0");
  const at = db.demo_alloc(data.length);
  new Uint8Array(db.memory.buffer).set(data, at);
  return at;
};
const take = (at) => {
  const memory = new Uint8Array(db.memory.buffer);
  return JSON.parse(new TextDecoder().decode(memory.subarray(at, memory.indexOf(0, at))));
};
const run = (sql) => take(db.demo_run(pass(sql)));
const count = () => Number(run("SELECT COUNT(*) FROM t").rows[0][0]);

assert.equal(db.demo_start(), 0);
assert.equal(run("CREATE TABLE t (id INT PRIMARY KEY, s TEXT)").error, "");
let recovered = 0;
for (let i = 1; i <= 500; i++) {
  assert.equal(run(`INSERT INTO t VALUES (${(i * 7919) % 10007}, 'row "${i}"')`).error, "");
  if (i % 37 === 0) {
    recovered += db.demo_power_cut();
    assert.equal(count(), i);
  }
}
assert.ok(recovered > 0, "no power cut needed the log");
run("BEGIN");
run("DELETE FROM t");
assert.equal(count(), 0);
db.demo_power_cut();
assert.equal(count(), 500);

const state = take(db.demo_state(pass("t")));
assert.equal(state.rows, 500);
assert.ok(state.depth >= 3);
assert.match(run("SELEC").error, /syntax error/);
console.log(`ok  web: 500 rows, depth ${state.depth}, ${recovered} transactions recovered`);
