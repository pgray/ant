const assert = require('node:assert');

function caught(fn) {
  try { fn(); } catch (e) { return e; }
  return undefined;
}

// length is read before the callback is checked
for (const method of ['every', 'some', 'forEach', 'map', 'filter', 'find', 'findIndex', 'findLast', 'findLastIndex', 'reduce', 'reduceRight', 'flatMap']) {
  let read = 0;
  const error = caught(() => Array.prototype[method].call({ get length() { read++; return 0; } }));
  assert(error instanceof TypeError, method);
  assert.strictEqual(read, 1, method);
}

// fromIndex is only coerced for a non-empty receiver, and may throw
const boom = { valueOf() { throw new RangeError('index'); } };
assert(caught(() => [1].includes(1, boom)) instanceof RangeError);
assert.strictEqual([].includes(1, boom), false);
assert.strictEqual([1, 2, 3].includes(1, -Infinity), true);
assert.strictEqual([1, 2, 3].includes(1, 2 ** 40), false);
assert.strictEqual([1, 2, 3].includes(3, -(2 ** 70)), true);
assert.strictEqual([undefined].indexOf(), 0);
assert.strictEqual([1, undefined].lastIndexOf(), 1);

// a comparator is validated even when nothing is compared
for (const bad of [null, {}, 1, 'x']) {
  assert(caught(() => [].sort(bad)) instanceof TypeError);
  assert(caught(() => [].toSorted(bad)) instanceof TypeError);
}
assert.deepStrictEqual([3, 1].sort(undefined), [1, 3]);

// functions can be concat-spreadable
const fn = function (a, b) {};
fn[0] = 'x'; fn[1] = 'y';
fn[Symbol.isConcatSpreadable] = true;
assert.deepStrictEqual([].concat(fn), ['x', 'y']);

// species is looked up through nested proxies of arrays
const nested = new Proxy(new Proxy([1, 2], {}), {});
assert(Array.isArray(Array.prototype.map.call(nested, x => x)));

// ArraySetLength coerces before it validates the other attributes
{
  let reads = 0;
  const error = caught(() => Object.defineProperty([], 'length', { enumerable: true, value: { valueOf() { reads++; return 1; } } }));
  assert(error instanceof TypeError);
  assert.strictEqual(reads, 2);
}

// splice writes through accessors on Array.prototype
{
  let written = '';
  const setter = index => Object.defineProperty(Array.prototype, index, { configurable: true, set(value) { written += `${index}:${value} `; } });
  setter(0);
  [].splice(0, 0, 'insert');
  [, 'move'].splice(0, 1);
  delete Array.prototype[0];
  setter(1);
  ['shift', ,].splice(0, 0, 'item');
  delete Array.prototype[1];
  assert.strictEqual(written, '0:insert 0:move 1:shift ');
}
assert.throws(() => (0, Array.prototype.toString)(), TypeError);

console.log('array spec order ok');
