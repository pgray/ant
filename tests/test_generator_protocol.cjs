const assert = require('node:assert');

const GeneratorProto = Object.getPrototypeOf(function* () {}).prototype;
const AsyncGeneratorProto = Object.getPrototypeOf(async function* () {}).prototype;

// every generator function, methods included, has a prototype without a constructor
{
  const o = { *m() { yield this; }, async *am() {} };
  class K { *m() {} static async *#p() {} static p() { return this.#p; } }
  for (const [fn, proto] of [
    [function* () {}, GeneratorProto], [o.m, GeneratorProto], [K.prototype.m, GeneratorProto],
    [async function* () {}, AsyncGeneratorProto], [o.am, AsyncGeneratorProto], [K.p(), AsyncGeneratorProto],
  ]) {
    assert.deepStrictEqual(Reflect.ownKeys(fn.prototype), []);
    assert.strictEqual(Object.getPrototypeOf(fn.prototype), proto);
    const desc = Object.getOwnPropertyDescriptor(fn, 'prototype');
    assert.deepStrictEqual([desc.writable, desc.enumerable, desc.configurable], [true, false, false]);
    assert.ok(fn() instanceof fn);
  }
  o.m.prototype.extra = 1;
  assert.strictEqual(o.m().extra, 1);
}

// yield* passes the received value along, and undefined to the first next()
{
  const calls = [];
  const it = {
    [Symbol.iterator]() { return this; },
    next(...args) { calls.push(['next', ...args]); return { done: false, value: calls.length }; },
    return(...args) { calls.push(['return', ...args]); return { done: args.length === 1 }; },
  };
  const g = (function* () { yield* it; })();
  g.next('dropped');
  g.next('sent');
  assert.throws(() => g.throw(1), (e) => e instanceof TypeError);
  assert.deepStrictEqual(calls, [['next', undefined], ['next', 'sent'], ['return']]);
}

// an unfinished result of a delegated return() is passed through unread
{
  let reads = 0;
  const result = { done: false, get value() { return ++reads; } };
  const it = { [Symbol.iterator]: () => ({ next: () => ({ done: false }), return: () => result }) };
  const g = (function* () { yield* it; })();
  g.next();
  assert.strictEqual(g.return(), result);
  assert.strictEqual(reads, 0);
  result.done = true;
  assert.deepStrictEqual(g.return(), { value: 1, done: true });
}

(async () => {
  const sync = (function* () { yield 1; })();
  const async = (async function* () { yield 1; })();
  for (const name of ['next', 'return', 'throw']) {
    for (const receiver of [async, {}, undefined])
      assert.throws(() => GeneratorProto[name].call(receiver), (e) => e instanceof TypeError);
    for (const receiver of [sync, {}, undefined]) {
      let reason;
      await AsyncGeneratorProto[name].call(receiver).catch((e) => { reason = e; });
      assert.ok(reason instanceof TypeError, name);
    }
  }
  assert.deepStrictEqual(sync.next(), { value: 1, done: false });
  assert.deepStrictEqual(await async.next(), { value: 1, done: false });
  console.log('ok');
})().catch((e) => { console.error(e); process.exitCode = 1; });
