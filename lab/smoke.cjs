// Run with node lab/smoke.cjs build-web/kestrel-lab.js
const assert = require('node:assert/strict');
const path = require('node:path');
const createKestrel = require(path.resolve(process.argv[2]));

async function main() {
  const db = await createKestrel();
  function run(op, id = 420, value = '', snapshot = false) {
    const state = db.run(op, id, value, snapshot);
    assert.equal(state.error, undefined, op);
    assert.equal(state.writes.length, state.entries);
    for (const level of [1, 2]) {
      const files = state.files.filter(f => f.level === level);
      for (let i = 1; i < files.length; ++i) assert.ok(files[i - 1].hi < files[i].lo);
    }
    return state;
  }
  const seed = run('reset');
  assert.equal(seed.found, true);
  assert.equal(seed.probes.at(-1).block, 'file');
  assert.equal(seed.probes.filter(p => p.result === 'bloom-reject').length, 3);
  assert.equal(run('get').probes.at(-1).block, 'cache');
  assert.equal(run('get', 421).found, false);
  assert.equal(run('get', 612).probes.at(-1).result, 'tombstone');
  assert.equal(run('get', 612, '', true).found, true);
  assert.notEqual(run('get', 202).value, run('get', 202, '', true).value);
  assert.equal(run('put', 420, '试验').value, '试验');
  assert.equal(run('flush').entries, 0);
  assert.equal(run('compact').value, '试验');
  assert.equal(run('get', 420, '', true).value, seed.value);
  assert.equal(run('delete').found, false);
  assert.equal(run('release').pinned, 0);
  run('batch');
  run('flush');
  for (let i = 0; i < 8; ++i) run('compact');

  const full = db.recover(-1);
  assert.equal(full.mode, 'active');
  assert.equal(full.payload, 80000);
  assert.equal(full.commit, 'yes');
  assert.equal(full.sequence, 4);
  const cuts = [full.prefix, full.prefix + 1, full.prefix + 7, 48000, full.total - 1];
  for (const boundary of [32768, 65536]) {
    for (let delta = -8; delta <= 8; ++delta) cuts.push(boundary + delta);
  }
  for (const cut of cuts) {
    const partial = db.recover(cut);
    assert.equal(partial.error, undefined, 'WAL cut at ' + cut);
    assert.equal(partial.sequence, 1);
    assert.equal(partial.mode, 'standby');
    assert.equal(partial.payload, 0);
    assert.equal(partial.commit, '');
  }
  console.log('Wasm lookup, MVCC, compaction and ' + cuts.length + ' torn WAL cuts passed.');
}
main().catch(error => {
  console.error(error);
  process.exitCode = 1;
});
