// Object.freeze, seal and preventExtensions on TypedArrays, whose elements are always
// configurable and, over a resizable buffer, may come and go (ECMA-262 10.4.5).
const assert = require('assert');
const throwsType = (fn) => { let error; try { fn(); } catch (e) { error = e; } return error instanceof TypeError; };

const resizable = new ArrayBuffer(8, { maxByteLength: 16 });
const growable = new SharedArrayBuffer(8, { maxByteLength: 16 });
const variable = {
  tracking: new Uint8Array(resizable),
  fixed: new Uint8Array(resizable, 0, 4),
  sharedTracking: new Uint8Array(growable),
};
for (const [name, view] of Object.entries(variable)) {
  assert.strictEqual(Reflect.preventExtensions(view), false, name);
  for (const method of ['preventExtensions', 'seal', 'freeze']) assert(throwsType(() => Object[method](view)), name + method);
  assert.strictEqual(Reflect.preventExtensions(new Proxy(view, {})), false, name);
  assert.strictEqual(Object.isExtensible(view), true, name);
}

const settled = new Uint8Array(growable, 0, 4);
assert.strictEqual(Reflect.preventExtensions(settled), true);
assert.strictEqual(Object.isExtensible(settled), false);

const plain = new Uint8Array(4);
Object.preventExtensions(plain);
assert.strictEqual(Object.isSealed(plain), false);
assert.strictEqual(Object.isFrozen(plain), false);
const empty = Object.preventExtensions(new Uint8Array(0));
assert.strictEqual(Object.isSealed(empty), true);
assert.strictEqual(Object.isFrozen(empty), true);

console.log('ok');
