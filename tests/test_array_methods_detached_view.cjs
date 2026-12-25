const assert = require('node:assert');

const detached = () => {
  const buffer = new ArrayBuffer(4);
  const view = new Uint8Array(buffer);
  buffer.transfer();
  return view;
};
const count = fn => {
  let calls = 0;
  fn(() => { calls++; });
  return calls;
};
const A = Array.prototype;

assert.strictEqual(A.join.call(detached()), '');
assert.strictEqual(A.indexOf.call(detached(), undefined), -1);
assert.strictEqual(A.lastIndexOf.call(detached(), undefined), -1);
assert.strictEqual(A.includes.call(detached(), undefined), false);
assert.strictEqual(A.toSorted.call(detached()).length, 0);
assert.strictEqual(A.flat.call(detached()).length, 0);
for (const name of ['forEach', 'map', 'find', 'some'])
  assert.strictEqual(count(fn => A[name].call(detached(), fn)), 0, name);

function argumentCount() { return arguments.length; }
assert.strictEqual(argumentCount.apply(null, detached()), 0);
assert.strictEqual(Reflect.apply(argumentCount, null, detached()), 0);

// detaching while a method runs leaves holes behind, not elements
const view = new Uint8Array(4);
assert.strictEqual(count(fn => A.forEach.call(view, () => {
  fn();
  if (view.length) view.buffer.transfer();
})), 1);

console.log('array methods on detached views ok');
