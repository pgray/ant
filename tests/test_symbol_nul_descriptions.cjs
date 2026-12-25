const assert = require('node:assert');

const symbol = Symbol('a\0b');
assert.strictEqual(symbol.description, 'a\0b');
assert.strictEqual(symbol.toString(), 'Symbol(a\0b)');
assert.strictEqual(String(symbol), 'Symbol(a\0b)');

assert.notStrictEqual(Symbol.for('k\0one'), Symbol.for('k\0two'));
assert.notStrictEqual(Symbol.for('k\0one'), Symbol.for('k'));
assert.strictEqual(Symbol.for('k\0one'), Symbol.for('k\0one'));
assert.strictEqual(Symbol.keyFor(Symbol.for('k\0one')), 'k\0one');
assert.strictEqual(Symbol.keyFor(Symbol.for('')), '');
assert.strictEqual(Symbol.keyFor(Symbol.iterator), undefined);

// only a plain String() call converts symbols
assert.throws(() => new String(symbol), TypeError);
assert.throws(() => String({ [Symbol.toPrimitive]: () => symbol }), TypeError);

console.log('symbol nul descriptions ok');
