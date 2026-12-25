// Order and meaning of TypedArray method arguments.
const assert = require('assert');

const throwsAs = (Type, fn, label) => {
  let error;
  try { fn(); } catch (e) { error = e; }
  assert(error instanceof Type, `${label}: expected ${Type.name}, got ${error}`);
};
const log = [];
const logged = (name, value) => ({ valueOf() { log.push(name); return value; } });
const takeLog = () => log.splice(0).join();

const bytes = () => new Uint8Array([1, 2, 3, 4]);

bytes().fill(logged('value', 1), logged('start', 0), logged('end', 2));
assert.strictEqual(takeLog(), 'value,start,end');
bytes().slice(logged('start', 0), logged('end', 2));
assert.strictEqual(takeLog(), 'start,end');
bytes().with(logged('index', 0), logged('value', 2));
assert.strictEqual(takeLog(), 'index,value');
throwsAs(RangeError, () => bytes().with(9, logged('value', 2)), 'with out of range');
assert.strictEqual(takeLog(), 'value');

assert.deepStrictEqual([...bytes().slice('1', { valueOf: () => 3 })], [2, 3]);
assert.deepStrictEqual([...bytes().slice(null, undefined)], [1, 2, 3, 4]);
assert.deepStrictEqual([...bytes().subarray(-3, -1)], [2, 3]);
assert.strictEqual(bytes().at('1'), 2);
assert.strictEqual(bytes().at(-Infinity), undefined);
throwsAs(TypeError, () => bytes().fill(1n), 'BigInt fill');
throwsAs(TypeError, () => bytes().slice(Symbol()), 'Symbol index');
throwsAs(TypeError, () => bytes().join(Symbol()), 'Symbol separator');

// from and of
throwsAs(TypeError, () => Uint8Array.from(), 'from nothing');
throwsAs(TypeError, () => Uint8Array.from(null), 'from null');
throwsAs(TypeError, () => Uint8Array.from.call({}, []), 'from without a constructor');
throwsAs(TypeError, () => Uint8Array.of.call(undefined, 1), 'of without a constructor');
const order = [];
const target = Uint8Array.from.call(function C(n) { order.push('new ' + n); return new Uint8Array(n); }, {
  *[Symbol.iterator]() { order.push('a'); yield 1; order.push('b'); yield 2; },
}, (x) => { order.push('map ' + x); return x * 2; });
assert.deepStrictEqual(order, ['a', 'b', 'new 2', 'map 1', 'map 2']);
assert.deepStrictEqual([...target], [2, 4]);
throwsAs(TypeError, () => Uint8Array.from.call(function () { return new Uint8Array(1); }, [1, 2]), 'from, short target');

// set
const set = (source, offset) => { const array = bytes(); array.set(source, offset); return [...array]; };
assert.deepStrictEqual(set([7, 8], 1), [1, 7, 8, 4]);
assert.deepStrictEqual(set('56', 2), [1, 2, 5, 6]);
assert.deepStrictEqual(set(5, 0), [1, 2, 3, 4]);
assert.deepStrictEqual(set({ length: 1, 0: '9' }, 3), [1, 2, 3, 9]);
throwsAs(RangeError, () => set([1], -1), 'negative offset');
throwsAs(RangeError, () => set([1], 4), 'offset at the end');
throwsAs(RangeError, () => set({ length: 2 ** 53 }, 0), 'huge length');
throwsAs(TypeError, () => set(null), 'null source');
throwsAs(TypeError, () => set(new BigInt64Array(1)), 'BigInt source');
const overlap = new Uint8Array([1, 2, 3, 4, 0, 0, 0, 0]);
new Uint16Array(overlap.buffer).set(overlap.subarray(0, 4));
assert.deepStrictEqual([...overlap], [1, 0, 2, 0, 3, 0, 4, 0]);

// iterators
const TypedArray = Object.getPrototypeOf(Uint8Array);
const ArrayIterator = Object.getPrototypeOf([][Symbol.iterator]());
assert.strictEqual(Object.getPrototypeOf(bytes().values()), ArrayIterator);
assert.strictEqual(TypedArray.prototype[Symbol.iterator], TypedArray.prototype.values);
assert.strictEqual(TypedArray.prototype.toString, Array.prototype.toString);
const iterated = bytes();
const iterator = iterated.values();
iterator.next();
iterated.buffer.transfer();
throwsAs(TypeError, () => iterator.next(), 'detached during iteration');
throwsAs(TypeError, () => iterated.values(), 'values of a detached array');
const finished = new Uint8Array(1).keys();
finished.next();
assert.strictEqual(finished.next().done, true);
assert.strictEqual(finished.next().done, true);

// views are checked again after the length is converted
const buffer = new ArrayBuffer(8);
throwsAs(TypeError, () => new DataView(buffer, 0, { valueOf() { buffer.transfer(); return 4; } }), 'DataView over a detached buffer');
const { get: detached } = Object.getOwnPropertyDescriptor(ArrayBuffer.prototype, 'detached');
throwsAs(TypeError, () => detached.call(new SharedArrayBuffer(1)), 'detached receiver');
const { get: byteLength } = Object.getOwnPropertyDescriptor(ArrayBuffer.prototype, 'byteLength');
throwsAs(TypeError, () => byteLength.call(new SharedArrayBuffer(1)), 'byteLength receiver');
throwsAs(RangeError, () => new ArrayBuffer(2 ** 53 - 1), 'impossible allocation');

// a length no array has used to loop for 2 ** 64 steps
assert.deepStrictEqual(set({ length: -1 }, 1), [1, 2, 3, 4]);

console.log('ok');
