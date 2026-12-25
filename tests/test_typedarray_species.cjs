// Species constructors of TypedArray, ArrayBuffer and SharedArrayBuffer methods, and
// what turns off the fast path that skips the lookup while nobody has changed it.
const assert = require('assert');

const throwsType = (fn, label) => {
  let error;
  try { fn(); } catch (e) { error = e; }
  assert(error instanceof TypeError, `${label}: expected a TypeError, got ${error}`);
};

const warm = new Int32Array([5, 6, 7, 8]);
for (let i = 0; i < 2000; i++) assert.strictEqual(warm.subarray(1, 3).constructor, Int32Array);

class Sub extends Uint8Array {}
const sub = Sub.from([1, 2, 3, 4]);
assert(sub instanceof Sub);
for (const [name, result] of Object.entries({
  slice: sub.slice(1), subarray: sub.subarray(1), map: sub.map((x) => x), filter: sub.filter(() => true),
})) assert.strictEqual(Object.getPrototypeOf(result), Sub.prototype, name);
for (const [name, result] of Object.entries({
  toReversed: sub.toReversed(), toSorted: sub.toSorted(), with: sub.with(0, 1),
})) assert.strictEqual(Object.getPrototypeOf(result), Uint8Array.prototype, name);

class Wide extends Uint8Array { static get [Symbol.species]() { return Uint16Array; } }
const wide = new Wide([1, 2, 255]);
assert.strictEqual(wide.slice(1).constructor, Uint16Array);
assert.deepStrictEqual([...wide.map((x) => x * 2)], [2, 4, 510]);

// an own constructor on one array
const own = new Uint8Array([1, 2, 3]);
const seen = [];
own.constructor = { [Symbol.species]: function (...args) { seen.push(args); return new Uint8Array(...args); } };
own.slice(1);
own.filter((x) => x > 2);
assert.deepStrictEqual(seen, [[2], [1]]);
seen.length = 0;
own.subarray(1);
assert.strictEqual(seen[0][0], own.buffer);
assert.deepStrictEqual(seen[0].slice(1), [1, 2]);

assert.deepStrictEqual([...new Buffer(3)], [0, 0, 0]); // what a species lookup on Buffer calls

const speciesOf = (ctor) => {
  const array = new Uint8Array([1, 2, 3, 4]);
  array.constructor = { [Symbol.species]: ctor };
  return array;
};
throwsType(() => speciesOf(function () { return new Uint8Array(1); }).slice(), 'too short');
throwsType(() => speciesOf(function () { return new BigInt64Array(8); }).slice(), 'content type');
throwsType(() => speciesOf(function () { return {}; }).map((x) => x), 'not a TypedArray');
throwsType(() => speciesOf(() => {}).slice(), 'not a constructor');
throwsType(() => { const a = new Uint8Array(1); a.constructor = 1; a.slice(); }, 'constructor is a primitive');

// a result over the same buffer is written in ascending order
const shared = new Uint8Array([1, 2, 3, 4, 5, 0]);
shared.constructor = { [Symbol.species]: function () { return new Uint8Array(shared.buffer, 1); } };
shared.slice(0, 5);
assert.deepStrictEqual([...shared], [1, 1, 1, 1, 1, 1]);

for (const Buffer of [ArrayBuffer, SharedArrayBuffer]) {
  class Derived extends Buffer {}
  assert(new Derived(8).slice(2) instanceof Derived, 'derived buffer');
  assert.strictEqual(new Derived(8).slice(2).byteLength, 6);

  const sliceWith = (make) => {
    const buffer = new Buffer(8);
    buffer.constructor = { [Symbol.species]: make(buffer) };
    return () => buffer.slice(0, 4);
  };
  throwsType(sliceWith((buffer) => function () { return buffer; }), 'same buffer');
  throwsType(sliceWith(() => function () { return new Buffer(2); }), 'small buffer');
  throwsType(sliceWith(() => function () { return {}; }), 'no buffer');
  const Other = Buffer === ArrayBuffer ? SharedArrayBuffer : ArrayBuffer;
  throwsType(sliceWith(() => function () { return new Other(8); }), 'other kind');
}
throwsType(() => ArrayBuffer.prototype.slice.call(new SharedArrayBuffer(8)), 'ArrayBuffer slice receiver');
throwsType(() => SharedArrayBuffer.prototype.slice.call(new ArrayBuffer(8)), 'SharedArrayBuffer slice receiver');

// Changes on the prototypes and constructors, each made by a store that ran hot on other objects first.
function store(object, value) { object.constructor = value; }
const plain = Array.from({ length: 16 }, () => ({ constructor: 0 }));
for (let i = 0; i < 100000; i++) store(plain[i & 15], i);

const slices = (array) => [array.slice(1), array.subarray(1), array.map((x) => x), array.filter(() => true)];
const check = (array, proto, label) => {
  for (const result of slices(array)) assert.strictEqual(Object.getPrototypeOf(result), proto, label);
};

const bytes = new Uint8Array([1, 2, 3]);
class Replaced extends Uint8Array {}
check(bytes, Uint8Array.prototype, 'before');
store(Uint8Array.prototype, Replaced);
check(bytes, Replaced.prototype, 'constructor on the prototype');
store(Uint8Array.prototype, Uint8Array);
check(bytes, Uint8Array.prototype, 'constructor restored');

const TypedArray = Object.getPrototypeOf(Uint8Array);
const species = Object.getOwnPropertyDescriptor(TypedArray, Symbol.species);
Object.defineProperty(TypedArray, Symbol.species, { configurable: true, get() { return Int8Array; } });
check(bytes, Int8Array.prototype, 'species on %TypedArray%');
Object.defineProperty(TypedArray, Symbol.species, species);
check(bytes, Uint8Array.prototype, 'species restored');

delete Uint8Array.prototype.constructor;
throwsType(() => bytes.slice(), 'abstract constructor');
Uint8Array.prototype.constructor = Uint8Array;

class DerivedBuffer extends ArrayBuffer {}
store(ArrayBuffer.prototype, DerivedBuffer);
assert(new ArrayBuffer(4).slice(1) instanceof DerivedBuffer);
store(ArrayBuffer.prototype, ArrayBuffer);

// a prototype in between that supplies its own constructor and length
const between = Object.create(TypedArray.prototype, {
  constructor: { value: Uint16Array, configurable: true, writable: true },
});
const floats = new Float64Array([1, 2]);
delete Float64Array.prototype.constructor;
Object.setPrototypeOf(Float64Array.prototype, between);
check(floats, Uint16Array.prototype, 'constructor from a replaced prototype');

console.log('ok');
