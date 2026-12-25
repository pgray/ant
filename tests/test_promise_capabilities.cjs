const assert = require('node:assert');

async function main() {
  // resolving functions only have the properties of anonymous built-ins
  let executor;
  const promise = new Promise((resolve, reject) => {
    for (const fn of [resolve, reject]) {
      assert.deepStrictEqual(Reflect.ownKeys(fn), ['length', 'name']);
      assert.strictEqual(fn.length, 1);
      assert.strictEqual(fn.name, '');
    }
    resolve(1);
  });
  assert.strictEqual(await promise, 1);

  // capability executors accept undefined arguments once
  function Capability(fn) {
    executor = fn;
    fn(undefined, undefined);
    fn(() => {}, () => {});
  }
  Capability.resolve = v => v;
  Promise.all.call(Capability, []);
  assert.strictEqual(executor.length, 2);
  assert.throws(() => executor(() => {}, () => {}), TypeError);

  // the result of a combinator belongs to the receiver
  class Sub extends Promise {}
  for (const method of ['all', 'allSettled', 'race', 'any']) {
    const result = Promise[method].call(Sub, []);
    assert(result instanceof Sub, method);
    result.catch(() => {});
    assert.throws(() => Promise[method].call(undefined, []), TypeError, method);
  }
  assert(Promise.withResolvers.call(Sub).promise instanceof Sub);
  assert(Promise.try.call(Sub, () => 1) instanceof Sub);
  
  // rejections settle through the capability
  assert.strictEqual(await Promise.try(() => { throw 5; }).catch(e => e), 5);
  assert((await Promise.try().catch(e => e)) instanceof TypeError);
  const inner = Promise.resolve(1);
  assert.strictEqual(Promise.try(() => inner), inner);
  assert((await Promise.all(5).catch(e => e)) instanceof TypeError);

  // then uses the species constructor
  let created = 0;
  class Counted extends Promise {
    static get [Symbol.species]() {
      return function (fn) { created++; return new Promise(fn); };
    }
  }
  const counted = new Counted(r => r(2));
  assert.strictEqual(await counted.then(v => v + 1), 3);
  assert.strictEqual(created, 1);
  const odd = Promise.resolve(1);
  odd.constructor = 5;
  assert.throws(() => odd.then(() => {}), TypeError);
  odd.constructor = { [Symbol.species]: {} };
  assert.throws(() => odd.then(() => {}), TypeError);
  odd.constructor = undefined;
  assert(odd.then(() => {}) instanceof Promise);

  // catch and finally go through "then"
  const calls = [];
  const thenable = { then(...args) { calls.push(args); return 'then result'; }, constructor: Promise };
  const handler = () => {};
  assert.strictEqual(Promise.prototype.catch.call(thenable, handler), 'then result');
  assert.deepStrictEqual(calls[0], [undefined, handler]);
  assert.strictEqual(Promise.prototype.finally.call(thenable, 1), 'then result');
  assert.deepStrictEqual(calls[1], [1, 1]);
  Promise.prototype.finally.call(thenable, handler);
  assert.strictEqual(calls[2].length, 2);
  for (const wrapped of calls[2]) assert.deepStrictEqual([wrapped.length, wrapped.name], [1, '']);
  assert.throws(() => Promise.prototype.finally.call(1), TypeError);

  assert.strictEqual(await Promise.resolve('v').finally(() => 'ignored'), 'v');
  assert.strictEqual(await Promise.reject('r').finally(() => 'ignored').catch(e => e), 'r');
  assert.strictEqual(await Promise.resolve('v').finally(() => { throw 'thrown'; }).catch(e => e), 'thrown');

  // element functions run once
  let settle;
  const twice = { then(resolve) { settle = resolve; } };
  function Direct(fn) { return new Promise(fn); }
  Direct.resolve = v => v;
  const all = Promise.all.call(Direct, [twice, { then(r) { r('b'); } }]);
  settle('a'); settle('again');
  assert.deepStrictEqual(await all, ['a', 'b']);

  const any = await Promise.any([Promise.reject(1), Promise.reject(2)]).catch(e => e);
  assert(any instanceof AggregateError);
  assert.deepStrictEqual(any.errors, [1, 2]);
  
  assert.deepStrictEqual(await Promise.allSettled([Promise.resolve(1), Promise.reject(2), 3]), [
    { status: 'fulfilled', value: 1 }, { status: 'rejected', reason: 2 }, { status: 'fulfilled', value: 3 }
  ]);
}

main().then(() => console.log('promise capabilities ok'), error => { console.error(error); process.exit(1); });
