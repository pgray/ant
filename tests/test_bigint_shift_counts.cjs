const assert = require('node:assert');

// a negative count shifts the other way
assert.strictEqual(8n >> -2n, 32n);
assert.strictEqual(8n << -2n, 2n);
assert.strictEqual(-5n << -1n, -3n);
assert.strictEqual(-5n >> 1n, -3n);
assert.strictEqual(5n >> 64n, 0n);
assert.strictEqual(-1n >> 1000n, -1n);
assert.strictEqual((1n << 100n) >> 99n, 2n);

// counts beyond 64 bits
const huge = 2n ** 65n;
assert.strictEqual((2n ** 64n) >> huge, 0n);
assert.strictEqual(-(2n ** 64n) >> huge, -1n);
assert.strictEqual(-7n << -huge, -1n);
assert.strictEqual(0n << huge, 0n);
assert.throws(() => 1n << huge, RangeError);
assert.throws(() => 1n >> -huge, RangeError);
assert.throws(() => 1n >>> 0n, TypeError);
assert.throws(() => 1n << 1, TypeError);

function hot(value, count) { return (value << count) >> count; }
for (let i = 0; i < 3000; i++) assert.strictEqual(hot(3n, BigInt(i % 70) - 1n), i % 70 === 0 ? 2n : 3n);

// asIntN and asUintN take any index, then any BigInt-coercible value
assert.strictEqual(BigInt.asIntN(8, 255n), -1n);
assert.strictEqual(BigInt.asUintN(8, -1n), 255n);
assert.strictEqual(BigInt.asIntN('3', '7'), -1n);
assert.strictEqual(BigInt.asUintN({ valueOf: () => 2 }, true), 1n);
assert.strictEqual(BigInt.asIntN(2 ** 53 - 1, -5n), -5n);
assert.strictEqual(BigInt.asUintN(2 ** 53 - 1, 5n), 5n);
assert.strictEqual(BigInt.asIntN(undefined, 5n), 0n);
assert.strictEqual(BigInt.asUintN(64, -(2n ** 70n) - 1n), 2n ** 64n - 1n);
for (const bits of [-1, 2 ** 53]) assert.throws(() => BigInt.asIntN(bits, 0n), RangeError);
assert.throws(() => BigInt.asIntN(1n, 0n), TypeError);
assert.throws(() => BigInt.asUintN(1, 1), TypeError);

console.log('bigint shift counts ok');
