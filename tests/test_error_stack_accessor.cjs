const assert = require('node:assert');

const desc = Object.getOwnPropertyDescriptor(Error.prototype, 'stack');
assert.strictEqual(typeof desc.get, 'function');
assert.strictEqual(typeof desc.set, 'function');
assert.deepStrictEqual([desc.enumerable, desc.configurable], [false, true]);
assert.deepStrictEqual([desc.get.name, desc.set.name], ['get stack', 'set stack']);

const error = new TypeError('boom');
assert.strictEqual(desc.get.call(error), error.stack);
assert.match(desc.get.call(error), /^TypeError: boom\n {4}at /);
assert.strictEqual(desc.get.call({}), undefined);
assert.strictEqual(desc.get.call(Error.prototype), undefined);
assert.strictEqual(desc.get.call({ __proto__: error }), undefined);
assert.throws(() => desc.get.call(1), TypeError);

// errors without a captured stack still describe themselves
function overflow() { return overflow() + 1; }
try { overflow(); } catch (e) { assert.strictEqual(typeof e.stack, 'string'); }

// the setter defines an own property, except on Error.prototype
const plain = {};
desc.set.call(plain, 'text');
assert.deepStrictEqual(Object.getOwnPropertyDescriptor(plain, 'stack'), { value: 'text', writable: true, enumerable: true, configurable: true });
assert.throws(() => desc.set.call(Error.prototype, 'text'), TypeError);
assert.throws(() => desc.set.call(plain, 5), TypeError);
assert.throws(() => desc.set.call(plain), TypeError);
assert.throws(() => desc.set.call(Object.preventExtensions({}), 'text'), TypeError);
assert.throws(() => desc.set.call(null, 'text'), TypeError);

// own stacks keep working as before
error.stack = 'replaced';
assert.strictEqual(error.stack, 'replaced');
const target = {};
Error.captureStackTrace(target);
assert.match(target.stack, /\n {4}at /);
function Legacy() { this.stack = new Error('inner').stack; }
Legacy.prototype = Object.create(Error.prototype);
assert.match(new Legacy().stack, /^Error: inner/);

// Error.prototype.toString
assert.throws(() => Error.prototype.toString.call('text'), TypeError);
assert.throws(() => Error.prototype.toString.call({ message: Symbol('s') }), TypeError);
assert.throws(() => Error.prototype.toString.call({ name: { toString: undefined, valueOf: undefined } }), TypeError);
assert.strictEqual(Error.prototype.toString.call({ name: 'A', message: { toString: () => 'b' } }), 'A: b');
assert.strictEqual(SuppressedError.prototype.message, '');

console.log('error stack accessor ok');
