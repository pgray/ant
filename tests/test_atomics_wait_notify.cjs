// Atomics.wait, notify and waitAsync: argument checks, order, counts and wake-ups.
const assert = require('assert');
const { Worker } = require('worker_threads');

const throwsAs = (Type, fn, label) => {
  let error;
  try { fn(); } catch (e) { error = e; }
  assert(error instanceof Type, `${label}: expected ${Type.name}, got ${error}`);
};
const never = { valueOf() { throw new Error('converted too early'); } };
const shared = (Kind = Int32Array) => new Kind(new SharedArrayBuffer(32));
const i32 = shared();
const i64 = shared(BigInt64Array);

for (const method of ['wait', 'waitAsync']) {
  const fn = Atomics[method];
  throwsAs(TypeError, () => fn(shared(Uint32Array), never, never, never), method + ' Uint32Array');
  throwsAs(TypeError, () => fn(shared(BigUint64Array), never, never, never), method + ' BigUint64Array');
  throwsAs(TypeError, () => fn(new Int32Array(4), never, never, never), method + ' unshared');
  throwsAs(RangeError, () => fn(i32, 8, never, never), method + ' index');
  throwsAs(TypeError, () => fn(i32, 0, 0n, never), method + ' BigInt value');
  throwsAs(TypeError, () => fn(i64, 0, 0, never), method + ' Number value');
  throwsAs(TypeError, () => fn(i32, 0, 0, Symbol()), method + ' Symbol timeout');
}
const detached = new Int32Array(4);
detached.buffer.transfer();
throwsAs(TypeError, () => Atomics.notify(detached, never), 'notify detached');
throwsAs(TypeError, () => Atomics.notify(shared(Uint8Array), never), 'notify Uint8Array');
assert.strictEqual(Atomics.notify(new Int32Array(4), 0, 1), 0);
throwsAs(TypeError, () => Atomics.notify(new Int32Array(4), 0, Symbol()), 'notify count');

assert.strictEqual(Atomics.wait(i32, 0, 1), 'not-equal');
assert.strictEqual(Atomics.wait(i32, 0, 2 ** 32, 0), 'timed-out');
assert.strictEqual(Atomics.wait(i32, '0', false, -5), 'timed-out');
assert.strictEqual(Atomics.wait(i64, 0, 1n), 'not-equal');
assert.strictEqual(Atomics.wait(i64, 0, 2n ** 64n, 1), 'timed-out');
i64[1] = 1n << 32n;
assert.strictEqual(Atomics.wait(i64, 1, 0n), 'not-equal');

throwsAs(TypeError, () => Atomics.pause(1.5), 'pause');
throwsAs(TypeError, () => Atomics.pause('1'), 'pause');
assert.strictEqual(Atomics.pause(3), undefined);
assert.strictEqual(Atomics.isLockFree({ valueOf: () => 4.9 }), true);
assert.strictEqual(Atomics.isLockFree(3), false);

const later = (view, timeout) => Atomics.waitAsync(view, 0, view === i64 ? 0n : 0, timeout);

(async () => {
  assert.deepStrictEqual(Object.getOwnPropertyNames(later(i32, 0)), ['async', 'value']);
  assert.strictEqual(Object.getPrototypeOf(later(i32, 0)), Object.prototype);
  assert.deepStrictEqual([later(i32, 0).async, later(i32, 0).value], [false, 'timed-out']);
  assert.strictEqual(Atomics.waitAsync(i32, 0, 5).value, 'not-equal');

  // oldest first, each waiter counted once, and a count of zero wakes nobody
  const woken = [];
  const waits = [0, 1, 2, 3].map((id) => later(i32).value.then((result) => woken.push(id + result)));
  assert.strictEqual(Atomics.notify(i32, 0, 0), 0);
  assert.strictEqual(Atomics.notify(i32, 0, -3), 0);
  assert.strictEqual(Atomics.notify(i32, 1), 0);
  assert.strictEqual(Atomics.notify(i32, 0, 1), 1);
  assert.strictEqual(Atomics.notify(i32, 0, 2.9), 2);
  assert.strictEqual(Atomics.notify(i32, 0), 1);
  assert.strictEqual(Atomics.notify(i32, 0), 0);
  await Promise.all(waits);
  assert.deepStrictEqual(woken, ['0ok', '1ok', '2ok', '3ok']);

  const big = later(i64, NaN);
  assert.strictEqual(Atomics.notify(i64, 0, Infinity), 1);
  assert.strictEqual(await big.value, 'ok');
  assert.strictEqual(await later(i64, 0.5).value, 'timed-out');

  // Two blocked threads and two quick notifies: both must wake, every time.
  const ROUNDS = 400;
  const cells = new Int32Array(new SharedArrayBuffer(16));
  const [WAIT, WAITING, ROUND] = [0, 1, 2];
  const source = `
    const cells = new Int32Array(require('worker_threads').workerData);
    for (let round = 1; round <= ${ROUNDS}; round++) {
      for (let seen; (seen = Atomics.load(cells, ${ROUND})) < round;) Atomics.wait(cells, ${ROUND}, seen);
      Atomics.add(cells, ${WAITING}, 1);
      Atomics.wait(cells, ${WAIT}, 0);
      Atomics.sub(cells, ${WAITING}, 1);
    }`;
  const workers = [0, 1].map(() => new Worker(source, { eval: true, workerData: cells.buffer }));
  const exits = workers.map((worker) => new Promise((resolve, reject) => {
    worker.on('error', reject);
    worker.on('exit', resolve);
  }));
  const spin = (count, label) => {
    const limit = performance.now() + 20000;
    while (Atomics.load(cells, WAITING) !== count) {
      if (performance.now() > limit) {
        console.error(label);
        process.exit(1);
      }
    }
  };
  for (let round = 1; round <= ROUNDS; round++) {
    Atomics.store(cells, ROUND, round);
    Atomics.notify(cells, ROUND);
    spin(2, 'the threads did not start');
    for (let left = 2; left > 0;) left -= Atomics.notify(cells, WAIT, 1) + Atomics.notify(cells, WAIT, 1);
    spin(0, `round ${round}: a thread that notify counted is still asleep`);
  }
  await Promise.all(exits);
  console.log('ok');
})().catch((error) => { console.error(error); process.exit(1); });
