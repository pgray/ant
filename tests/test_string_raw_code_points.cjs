const assert = require('node:assert');

assert.strictEqual(String.fromCodePoint(), '');
assert.strictEqual(String.fromCodePoint('65', { valueOf: () => 0x1f600 }), 'A\u{1f600}');
assert.strictEqual(String.fromCodePoint(0xd83d, 0xde00), '\u{1f600}');
for (const bad of [-1, 1.5, 0x110000, NaN, Infinity, undefined, 'x']) assert.throws(() => String.fromCodePoint(bad), RangeError, String(bad));
assert.throws(() => String.fromCodePoint(Symbol()), TypeError);

assert.strictEqual(String.raw({ raw: 'test' }, 0, 1, 2), 't0e1s2t');
assert.strictEqual(String.raw({ raw: { length: 2, 0: 'a', 1: 'b' } }, '-', 'unused'), 'a-b');
assert.strictEqual(String.raw({ raw: [] }), '');
assert.strictEqual(String.raw({ raw: { length: -1, 0: 'a' } }), '');
assert.strictEqual(String.raw`a\n${1}b`, 'a\\n1b');
assert.throws(() => String.raw({ raw: ['a', 'b'] }, Symbol()), TypeError);
assert.throws(() => String.raw({ raw: { length: 1, get 0() { throw new RangeError('raw'); } } }), RangeError);
assert.throws(() => String.raw({}), TypeError);

// a failing index conversion throws right away
{
  const boom = { valueOf() { throw new RangeError('index'); } };
  let length = 0;
  assert.throws(() => 'text'.substr(boom, { valueOf() { length++; } }), RangeError);
  assert.strictEqual(length, 0);
}

console.log('string raw and code points ok');
