const assert = require('node:assert');

function throwsType(fn, Ctor, label) {
  let error;
  try { fn(); } catch (e) { error = e; }
  assert(error instanceof Ctor, `${label}: expected ${Ctor.name}, got ${error}`);
}

function source(values) {
  let i = 0;
  return {
    __proto__: Iterator.prototype,
    closed: 0,
    next() { return i < values.length ? { value: values[i++], done: false } : { value: undefined, done: true }; },
    return() { this.closed++; return {}; }
  };
}

// take and drop
assert.deepStrictEqual([1, 2, 3].values().take(Infinity).toArray(), [1, 2, 3]);
assert.deepStrictEqual([1, 2, 3].values().take('2').toArray(), [1, 2]);
assert.deepStrictEqual([1, 2, 3].values().take(1.9).toArray(), [1]);
assert.deepStrictEqual([1, 2, 3].values().drop('1').toArray(), [2, 3]);
assert.deepStrictEqual([1, 2, 3].values().drop(Infinity).toArray(), []);
assert.deepStrictEqual([1, 2, 3].values().take(2 ** 32 + 2).toArray(), [1, 2, 3]);

for (const method of ['take', 'drop']) {
  for (const limit of [NaN, -1, undefined, 'x', 2 ** 53]) {
    const it = source([1]);
    throwsType(() => it[method](limit), RangeError, `${method}(${limit})`);
    assert.strictEqual(it.closed, 1, `${method}(${limit}) closes`);
  }
}

// a bad callback closes the receiver before "next" is read
for (const method of ['map', 'filter', 'flatMap', 'every', 'some', 'find', 'forEach', 'reduce']) {
  const log = [];
  const it = {
    __proto__: Iterator.prototype,
    get next() { log.push('next'); return () => ({ done: true }); },
    get return() { log.push('return'); return () => ({}); }
  };
  throwsType(() => it[method](null), TypeError, method);
  assert.deepStrictEqual(log, ['return'], method);
  throwsType(() => Iterator.prototype[method].call(1, x => x), TypeError, `${method} receiver`);
}

// receivers are used directly, without [Symbol.iterator]
const plain = { n: 0, next() { return { done: this.n >= 3, value: this.n++ }; } };
assert.deepStrictEqual(Iterator.prototype.toArray.call(plain), [0, 1, 2]);

// step results must be objects
for (const method of ['map', 'filter', 'take', 'drop', 'flatMap']) {
  const helper = { __proto__: Iterator.prototype, next: () => 1 }[method](method === 'take' || method === 'drop' ? 1 : x => [x]);
  throwsType(() => helper.next(), TypeError, `${method} step`);
}

// flatMap only flattens objects
throwsType(() => [1].values().flatMap(() => 'str').next(), TypeError, 'flatMap string');
throwsType(() => [1].values().flatMap(() => 1).next(), TypeError, 'flatMap number');
assert.deepStrictEqual([1, 2].values().flatMap(x => [x, x * 2]).toArray(), [1, 2, 2, 4]);
assert.deepStrictEqual([1].values().flatMap(() => source([5, 6])).toArray(), [5, 6]);

// helpers are branded by the object, not by its prototype
const moved = [1].values().map(x => x + 1);
const { next } = Object.getPrototypeOf(moved);
Object.setPrototypeOf(moved, null);
assert.strictEqual(next.call(moved).value, 2);
throwsType(() => next.call(Object.setPrototypeOf([1].values(), Object.getPrototypeOf([].values().map(x => x)))), TypeError, 'foreign receiver');

// return() is rejected while the helper is closing
{
  let helper;
  let error;
  helper = source([1, 2]);
  helper.return = () => { try { helper2.return(); } catch (e) { error = e; } return {}; };
  const helper2 = helper.map(x => x);
  helper2.next();
  helper2.return();
  assert(error instanceof TypeError);
}

// the constructor and its accessors
throwsType(() => new Iterator(), TypeError, 'new Iterator');
throwsType(() => Iterator(), TypeError, 'Iterator()');
assert(new (class extends Iterator {})() instanceof Iterator);
const ctorDesc = Object.getOwnPropertyDescriptor(Iterator.prototype, 'constructor');
assert.strictEqual(ctorDesc.get.call(undefined), Iterator);
assert.strictEqual(ctorDesc.enumerable, false);
throwsType(() => { 'use strict'; Iterator.prototype.constructor = 1; }, TypeError, 'constructor on home');
const inherited = Object.create(Iterator.prototype);
inherited.constructor = 5;
assert.deepStrictEqual(Object.getOwnPropertyDescriptor(inherited, 'constructor'), { value: 5, writable: true, enumerable: true, configurable: true });

console.log('iterator helpers spec ok');
