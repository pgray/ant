const assert = require('node:assert');

// Object.assign returns the wrapped target
const wrapped = Object.assign(1, { a: 2 });
assert.strictEqual(typeof wrapped, 'object');
assert.strictEqual(wrapped.a, 2);
assert.strictEqual(wrapped.valueOf(), 1);
assert.throws(() => Object.assign(null, {}), TypeError);
assert.throws(() => Object.assign('ab', [1]), TypeError);

assert.strictEqual(Object.is(), true);
assert.strictEqual(Object.is(undefined), true);
assert.strictEqual(Object.getPrototypeOf(Symbol()), Symbol.prototype);

// fromEntries reads "0" and "1" of any object
assert.deepStrictEqual(Object.fromEntries([{ 0: 'k', 1: 'v' }, Object.assign(() => {}, { 0: 'f', 1: 1 })]), { k: 'v', f: 1 });
{
  const log = [];
  const boom = new Error('entry');
  const entries = {
    [Symbol.iterator]() {
      return {
        next: () => ({ value: { get 0() { log.push(0); return 'a'; }, get 1() { log.push(1); throw boom; } } }),
        return() { log.push('return'); return {}; }
      };
    }
  };
  assert.throws(() => Object.fromEntries(entries), error => error === boom);
  assert.deepStrictEqual(log, [0, 1, 'return']);
}
assert.throws(() => Object.fromEntries([1]), TypeError);

// Symbol.keyFor rejects other values
assert.throws(() => Symbol.keyFor('x'), TypeError);

// disposable stacks are tagged
assert.strictEqual(String(new DisposableStack()), '[object DisposableStack]');
assert.strictEqual(String(new AsyncDisposableStack()), '[object AsyncDisposableStack]');

console.log('object builtin coercion ok');
