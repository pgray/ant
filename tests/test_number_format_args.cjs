const assert = require('node:assert');

const digits = value => ({ valueOf: () => value });
assert.strictEqual((1.255).toFixed('1'), '1.3');
assert.strictEqual((1.255).toFixed(digits(2)), '1.25');
assert.strictEqual((1.5).toFixed(NaN), '2');
assert.strictEqual((1.5).toFixed(-0.5), '2');
assert.strictEqual((123.456).toPrecision('4'), '123.5');
assert.strictEqual((123.456).toExponential(digits(2)), '1.23e+2');
assert.strictEqual((123.456).toExponential(undefined), '1.23456e+2');

for (const method of ['toFixed', 'toPrecision', 'toExponential']) {
  const boom = { valueOf() { throw new SyntaxError('digits'); } };
  assert.throws(() => (1)[method](boom), SyntaxError, method);
  assert.throws(() => NaN[method](boom), SyntaxError, method);
  assert.throws(() => (1)[method](Symbol()), TypeError, method);
  assert.throws(() => (1)[method](101), RangeError, method);
  assert.throws(() => (1)[method](2 ** 32 + 1), RangeError, method);
}
assert.throws(() => NaN.toFixed(101), RangeError);
assert.strictEqual(NaN.toPrecision(1000), 'NaN');
assert.strictEqual((-Infinity).toExponential(1000), '-Infinity');

assert.throws(() => parseFloat(Symbol()), TypeError);
assert.throws(() => parseFloat({ toString() { throw new RangeError('s'); } }), RangeError);

console.log('number format arguments ok');
