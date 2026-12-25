const assert = require('node:assert');
const { spawnSync } = require('node:child_process');

function wideArguments(DatabaseSync) {
  const db = new DatabaseSync(':memory:');
  const expected = Array.from({ length: 12 }, (_, i) => String(i % 10).repeat(2000));
  const marks = expected.map((_, i) => `?${i + 1}`).join(',');
  let bad = 0;
  const check = (values) => {
    for (let i = 0; i < expected.length; i++) if (values[i] !== expected[i]) bad++;
  };
  db.function('f', { varargs: true }, (...values) => (check(values), 0));
  db.aggregate('g', { varargs: true, start: 0, step: (total, ...values) => (check(values), total + 1) });
  const scalar = db.prepare(`select f(${marks}) as r`);
  const aggregate = db.prepare(`select g(${marks}) as r`);
  for (let i = 0; i < 1000; i++) {
    scalar.get(...expected);
    if (aggregate.get(...expected).r !== 1) bad++;
  }
  db.close();
  console.log('bad', bad);
}

function collectedStatements(DatabaseSync) {
  let results = 0;
  let next = 0;
  const churn = (count) => {
    let items = [];
    for (let i = 0; i < count; i++) {
      items.push({ i });
      if (items.length > 1e4) items = [];
    }
  };
  const abandon = (db) => {
    const windows = 'over (order by a rows between 1 preceding and current row)';
    next += db.prepare(`select ag(a) ${windows} r from t`).iterate().next().value.r;
  };
  const open = () => {
    const db = new DatabaseSync(':memory:');
    db.exec('create table t(a); insert into t values(1),(2),(3),(4)');
    db.aggregate('ag', {
      start: () => ({ total: 0 }),
      step: (acc, value) => ((acc.total += value), acc),
      inverse: (acc, value) => ((acc.total -= value), acc),
      result: (acc) => (results++, churn(200), acc.total),
    });
    return db;
  };
  const shared = open();
  for (let i = 0; i < 200; i++) {
    abandon(open());
    abandon(shared);
  }
  churn(5e5);
  shared.close();
  console.log('results', results, 'rows', next);
}

function openAtExit(DatabaseSync) {
  const db = new DatabaseSync(':memory:');
  db.aggregate('ag', { start: () => ({}), step: (acc, value) => acc, result: () => 0, inverse: (acc, value) => acc });
  db.exec('create table t(a); insert into t values(1),(2)');
  db.function('wide', { varargs: true }, (...values) => values.map((_, i) => String(i).repeat(2000)).length);
  const text = Array.from({ length: 8 }, (_, i) => String(i).repeat(2000));
  const wide = db.prepare('select wide(?, ?, ?, ?, ?, ?, ?, ?)');
  for (let i = 0; i < 1000; i++) wide.get(...text);
  globalThis.kept = [db, wide, db.prepare('select ag(a) over (order by a rows 1 preceding) from t').iterate()];
  globalThis.kept[2].next();
  console.log('open');
}

function openInWorker() {
  const { Worker } = require('node:worker_threads');
  const source = `const { DatabaseSync } = require('node:sqlite');(${openAtExit})(DatabaseSync)`;
  let left = 3;
  for (let i = 0; i < 3; i++) new Worker(source, { eval: true }).on('exit', (code) => {
    if (code) throw new Error(`worker exited with ${code}`);
    if (--left === 0) console.log('workers');
  });
}

function run(scenario) {
  const source = `const { DatabaseSync } = require('node:sqlite');${openAtExit};(${scenario})(DatabaseSync)`;
  const child = spawnSync(process.execPath, ['-e', source], {
    encoding: 'utf8',
    timeout: 10000,
    env: { ...process.env, DO_NOT_TRACK: '1' },
  });
  assert.strictEqual(child.status, 0, `${scenario.name}: ${child.signal} ${child.stderr}`);
  return child.stdout.trim().split('\n').pop();
}

assert.strictEqual(run(wideArguments), 'bad 0');
assert.strictEqual(run(collectedStatements), 'results 400 rows 400');
assert.strictEqual(run(openAtExit), 'open');
assert.strictEqual(run(openInWorker), 'workers');

console.log('sqlite:gc-lifetime:ok');
