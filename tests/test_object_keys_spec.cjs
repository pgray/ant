const assert = require('node:assert');

// "length" is created before any other string key of an array
{
  const array = [];
  array.extra = 1;
  array[0] = 0;
  assert.deepStrictEqual(Object.getOwnPropertyNames(array), ['0', 'length', 'extra']);
  Object.defineProperty(array, 'length', { value: 2 });
  assert.deepStrictEqual(Object.getOwnPropertyNames(array), ['0', 'length', 'extra']);
}

// Reflect.ownKeys never hands out the array the trap returned
{
  const keys = ['b', 'a'];
  const seen = Reflect.ownKeys(new Proxy({}, { ownKeys: () => keys }));
  assert.notStrictEqual(seen, keys);
  assert.deepStrictEqual(seen, keys);
}

// Object.defineProperties reads one descriptor at a time, symbols last
{
  const symbol = Symbol('z');
  const log = [];
  const props = new Proxy({ [symbol]: { value: 3 }, a: { value: 0 }, b: { value: 1 } }, {
    ownKeys(target) { log.push('ownKeys'); return Reflect.ownKeys(target); },
    getOwnPropertyDescriptor(target, key) { log.push(['desc', key]); return Reflect.getOwnPropertyDescriptor(target, key); },
    get(target, key) { log.push(['get', key]); return target[key]; }
  });
  const target = Object.defineProperties({}, props);
  assert.deepStrictEqual(log, ['ownKeys', ['desc', 'a'], ['get', 'a'], ['desc', 'b'], ['get', 'b'], ['desc', symbol], ['get', symbol]]);
  assert.strictEqual(target[symbol], 3);
}

// hasOwnProperty converts the key before it rejects its receiver
assert.throws(() => Object.prototype.hasOwnProperty.call(null, { toString() { throw new RangeError('key'); } }), RangeError);

// Object.prototype has an immutable prototype
assert.throws(() => Object.setPrototypeOf(Object.prototype, {}), TypeError);
assert.strictEqual(Reflect.setPrototypeOf(Object.prototype, Object.create(null)), false);
assert.strictEqual(Reflect.setPrototypeOf(Object.prototype, null), true);
assert.strictEqual(Object.getPrototypeOf(Object.prototype), null);

// a trap may report null for a non-extensible target without prototype
{
  const bare = Object.preventExtensions(Object.create(null));
  const proxy = new Proxy(bare, { getPrototypeOf: () => null, setPrototypeOf: () => true });
  assert.strictEqual(Object.getPrototypeOf(proxy), null);
  assert.strictEqual(Reflect.setPrototypeOf(proxy, null), true);
  assert.throws(() => Reflect.setPrototypeOf(proxy, {}), TypeError);
}

// Object.prototype.toString: IsArray comes first, untagged bigints and promises are plain objects
{
  const revocable = Proxy.revocable([], { get() { revocable.revoke(); } });
  assert.strictEqual(Object.prototype.toString.call(revocable.proxy), '[object Array]');
  assert.throws(() => Object.prototype.toString.call(revocable.proxy), TypeError);

  const tag = Object.getOwnPropertyDescriptor(BigInt.prototype, Symbol.toStringTag);
  delete BigInt.prototype[Symbol.toStringTag];
  assert.strictEqual(Object.prototype.toString.call(1n), '[object Object]');
  Object.defineProperty(BigInt.prototype, Symbol.toStringTag, tag);
  assert.strictEqual(Object.prototype.toString.call(1n), '[object BigInt]');
}

// Reflect.get keeps keys with NUL characters whole
{
  const object = { 'a\0b': 1, a: 2 };
  assert.strictEqual(Reflect.get(object, 'a\0b'), 1);
  assert.strictEqual(Reflect.get(object, 'a\0b', {}), 1);
  assert.strictEqual(Reflect.get(object, 'a\0c'), undefined);
}

console.log('object keys spec ok');
