const assert = require('node:assert');

assert.strictEqual(Math.sumPrecise([0.1, 0.2, 0.3]), 0.6);
assert.strictEqual(Math.sumPrecise([1e20, 0.1, -1e20]), 0.1);
assert.strictEqual(Math.sumPrecise([1e308, 1e308, -1e308]), 1e308);
assert.strictEqual(Math.sumPrecise([1e308, 1e308]), Infinity);
assert.strictEqual(Math.sumPrecise([Number.MIN_VALUE, Number.MIN_VALUE]), 1e-323);
assert.strictEqual(Math.sumPrecise([Number.MAX_VALUE, 2 ** 969]), Number.MAX_VALUE);
assert.strictEqual(Math.sumPrecise([Number.MAX_VALUE, 2 ** 970]), Infinity);
assert.strictEqual(Math.sumPrecise([1, 2 ** -53]), 1);
assert.strictEqual(Math.sumPrecise([1, 2 ** -53, 2 ** -1000]), 1 + 2 ** -52);
assert(Object.is(Math.sumPrecise([]), -0));
assert(Object.is(Math.sumPrecise([-0, -0]), -0));
assert(Object.is(Math.sumPrecise([-0, 0]), 0));
assert(Object.is(Math.sumPrecise([1, -1]), 0));
assert.strictEqual(Math.sumPrecise([Infinity, 1]), Infinity);
assert(Number.isNaN(Math.sumPrecise([Infinity, -Infinity])));
assert.strictEqual(Math.sumPrecise(new Set([1, 2, 3])), 6);
assert.strictEqual(Math.sumPrecise(Array.from({ length: 100000 }, () => 0.1)), 10000);

// non-numbers throw and close the iterator
let closed = 0;
const items = { [Symbol.iterator]: () => ({ next: () => ({ value: '1' }), return() { closed++; return {}; } }) };
assert.throws(() => Math.sumPrecise(items), TypeError);
assert.strictEqual(closed, 1);
assert.throws(() => Math.sumPrecise(5), TypeError);

console.log('math sumPrecise ok');
