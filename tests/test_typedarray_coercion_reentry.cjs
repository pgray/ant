// Argument coercion, species constructors, comparators and iterators that detach,
// shrink, grow or transfer the buffer while a TypedArray method is running.
const assert = require('assert');

const kinds = [Uint8Array, Int16Array, Float32Array, Float64Array, BigInt64Array];
const attacks = {
  detach(buffer) { if (!buffer.detached) buffer.transfer(1); },
  empty(buffer) { if (!buffer.detached) buffer.resize(0); },
  shrink(buffer) { if (!buffer.detached) buffer.resize(16); },
  grow(buffer) { if (!buffer.detached) buffer.resize(buffer.maxByteLength); },
};

const LENGTH = 128;
let litter = [];
let owned = [];

function run(Kind, attack, tracking, action) {
  const size = Kind.BYTES_PER_ELEMENT;
  const buffer = owned.pop();
  const array = tracking ? new Kind(buffer) : new Kind(buffer, 0, LENGTH);
  const one = Kind === BigInt64Array ? 1n : 1;
  array.fill(one);
  const fire = (value) => {
    attacks[attack](buffer);
    // reuse whatever memory was just released
    litter = Array.from({ length: 4 }, () => new Uint8Array(LENGTH * size).fill(0xa5));
    return value;
  };
  const late = (value) => ({ valueOf() { return fire(value); } });
  let result;
  try {
    result = action({ Kind, array, buffer, one, fire, late });
  } catch (error) {
    assert(error instanceof TypeError || error instanceof RangeError, String(error));
  }
  for (const other of litter) assert(Buffer.from(other.buffer).equals(Buffer.alloc(other.length, 0xa5)), 'wrote to released memory');
  return result;
}

const species = (array, ctor) => { array.constructor = { [Symbol.species]: ctor }; };
const actions = {
  fillValue: ({ array, late, one }) => array.fill(late(one)),
  fillStart: ({ array, late, one }) => array.fill(one, late(1)),
  fillEnd: ({ array, late, one }) => array.fill(one, 1, late(120)),
  copyWithinTarget: ({ array, late }) => array.copyWithin(late(1), 3),
  copyWithinStart: ({ array, late }) => array.copyWithin(1, late(3)),
  copyWithinEnd: ({ array, late }) => array.copyWithin(1, 3, late(120)),
  sliceStart: ({ array, late }) => array.slice(late(1)),
  sliceEnd: ({ array, late }) => array.slice(1, late(120)),
  subarrayStart: ({ array, late }) => array.subarray(late(1)),
  subarrayEnd: ({ array, late }) => array.subarray(1, late(120)),
  at: ({ array, late }) => array.at(late(100)),
  withIndex: ({ array, late, one }) => array.with(late(100), one),
  withValue: ({ array, late, one }) => array.with(2, late(one)),
  indexOf: ({ array, late, one }) => array.indexOf(one, late(100)),
  lastIndexOf: ({ array, late, one }) => array.lastIndexOf(one, late(100)),
  includes: ({ array, late }) => array.includes(undefined, late(100)),
  join: ({ array, fire }) => array.join({ toString() { return fire('-'); } }),
  setOffset: ({ array, late, Kind }) => array.set(new Kind(4), late(120)),
  setElement: ({ array, fire, one }) => array.set({ length: 100, get 3() { return fire(one); }, 99: one }, 0),
  setValue: ({ array, late, one }) => array.set([one, late(one), one]),
  setLength: ({ array, fire, one }) => array.set({ get length() { return fire(3); }, 0: one, 1: one, 2: one }, 120),
  sort: ({ array, fire }) => array.sort((a, b) => fire(a < b ? 1 : -1)),
  toSorted: ({ array, fire }) => array.toSorted((a, b) => fire(a < b ? 1 : -1)),
  map: ({ array, fire, one }) => array.map(() => fire(one)),
  filter: ({ array, fire }) => array.filter(() => fire(true)),
  forEach: ({ array, fire }) => array.forEach(() => fire()),
  every: ({ array, fire }) => array.every(() => fire(true)),
  findLast: ({ array, fire }) => array.findLast(() => fire(false)),
  reduce: ({ array, fire }) => array.reduce((a) => fire(a)),
  reduceRight: ({ array, fire }) => array.reduceRight((a) => fire(a)),
  toLocaleString: ({ array, fire }) => {
    const proto = Object.getPrototypeOf(Object(array[0]));
    const saved = proto.toLocaleString;
    proto.toLocaleString = () => fire('x');
    try { return array.toLocaleString(); } finally { proto.toLocaleString = saved; }
  },
  sliceSpecies: ({ array, fire, Kind }) => {
    species(array, function (n) { return fire(new Kind(n)); });
    return array.slice(1);
  },
  sliceSpeciesOtherKind: ({ array, fire, Kind }) => {
    species(array, function (n) { return fire(Kind === BigInt64Array ? new BigUint64Array(n) : new Int32Array(n)); });
    return array.slice(1);
  },
  sliceSpeciesOverSource: ({ array, buffer, fire, Kind }) => {
    species(array, function () { fire(); return new Kind(buffer); });
    return array.slice(80);
  },
  subarraySpecies: ({ array, fire, Kind }) => {
    species(array, function (...args) { fire(); return new Kind(...args); });
    return array.subarray(1);
  },
  mapSpecies: ({ array, buffer, fire, Kind, one }) => {
    species(array, function () { return new Kind(buffer); });
    return array.map(() => fire(one));
  },
  constructorGetter: ({ array, fire, Kind }) => {
    Object.defineProperty(array, 'constructor', { get() { return fire(Kind); } });
    return array.slice(1);
  },
  iterate: ({ array, fire }) => { let n = 0; for (const _ of array) { fire(); if (++n > 2000) break; } return n; },
  from: ({ array, fire, Kind, one }) => Kind.from(array, () => fire(one)),
  fromTarget: ({ array, fire, one, Kind }) => Kind.from.call(function () { return array; }, [one, one, one], () => fire(one)),
  ofTarget: ({ array, late, one, Kind }) => Kind.of.call(function () { return array; }, late(one), one, one),
  viewOffset: ({ buffer, late, Kind }) => new Kind(buffer, late(8), 100),
  viewLength: ({ buffer, late, Kind }) => new Kind(buffer, 8, late(100)),
  dataViewLength: ({ buffer, late }) => new DataView(buffer, 8, late(100)),
  dataViewSet: ({ buffer, late }) => new DataView(buffer).setFloat64(100, late(1)),
  dataViewGet: ({ buffer, late }) => new DataView(buffer).getFloat64(late(100)),
  bufferSlice: ({ buffer, late }) => buffer.slice(8, late(100)),
  bufferSliceSpecies: ({ buffer, fire }) => {
    species(buffer, function (n) { return fire(new ArrayBuffer(n)); });
    return buffer.slice(8);
  },
  resize: ({ buffer, late }) => buffer.resize(late(LENGTH)),
  transfer: ({ buffer, late }) => buffer.transfer(late(LENGTH)),
  store: ({ array, late, one }) => { array[100] = late(one); },
  define: ({ array, late, one }) => Object.defineProperty(array, 100, { value: late(one) }),
  atomicsStore: ({ array, late, one }) => Atomics.store(array, 100, late(one)),
  atomicsAdd: ({ array, late, one }) => Atomics.add(array, late(100), one),
  atomicsExchange: ({ array, late, one }) => Atomics.compareExchange(array, 90, one, late(one)),
};

const make = (Kind) => {
  const bytes = LENGTH * Kind.BYTES_PER_ELEMENT;
  return new ArrayBuffer(bytes, { maxByteLength: bytes * 2 });
};
const names = Object.keys(actions);

for (const Kind of kinds)
  for (const transferred of [false, true]) {
    // Storage taken over from a collected buffer is freed on detach. Other storage lives as long as its buffer.
    owned = names.flatMap(() => Object.keys(attacks)).flatMap(() => [0, 1])
      .map(() => transferred ? make(Kind).transfer() : make(Kind));
    for (let i = 0; transferred && i < 64; i++) new ArrayBuffer(1 << 20);

    for (const name of names)
      for (const attack of Object.keys(attacks))
        for (const tracking of [true, false]) {
          try { run(Kind, attack, tracking, actions[name]); }
          catch (error) { error.message = `${name}/${attack}/${Kind.name}/${tracking}: ${error.message}`; throw error; }
        }
    assert.strictEqual(owned.length, 0);
  }

// what the survivors must hold
const resized = (action) => {
  const buffer = new ArrayBuffer(8, { maxByteLength: 16 });
  const array = new Uint8Array(buffer).map((_, i) => i + 1);
  new Uint8Array(buffer).set(array);
  return action(new Uint8Array(buffer), buffer);
};
assert.deepStrictEqual([...resized((a, b) => a.slice(0, { valueOf() { b.resize(3); return 6; } }))], [1, 2, 3, 0, 0, 0]);
assert.deepStrictEqual([...resized((a, b) => a.with(0, { valueOf() { b.resize(3); return 9; } }))], [9, 2, 3, 0, 0, 0, 0, 0]);
assert.strictEqual(resized((a, b) => a.join({ toString() { b.resize(3); return '.'; } })), '1.2.3.....');
assert.deepStrictEqual([...resized((a, b) => a.fill({ valueOf() { b.resize(10); return 7; } }))], [7, 7, 7, 7, 7, 7, 7, 7, 0, 0]);
assert.strictEqual(resized((a, b) => a.includes(undefined, { valueOf() { b.resize(3); return 0; } })), true);

console.log('ok');
