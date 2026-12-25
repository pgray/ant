const assert = require('node:assert');

function throwsType(fn, Ctor, label) {
  let error;
  try { fn(); } catch (e) { error = e; }
  assert(error instanceof Ctor, `${label}: expected ${Ctor.name}, got ${error}`);
}

function source(values, log = [], name = 'it') {
  let i = 0;
  return {
    __proto__: Iterator.prototype,
    log,
    next() { return i < values.length ? { value: values[i++], done: false } : { value: undefined, done: true }; },
    return() { log.push(name); return {}; }
  };
}

const range = n => Array.from({ length: n }, (_, i) => i).values();

// chunks
assert.deepStrictEqual(range(5).chunks(2).toArray(), [[0, 1], [2, 3], [4]]);
assert.deepStrictEqual(range(4).chunks(2).toArray(), [[0, 1], [2, 3]]);
assert.deepStrictEqual(range(2).chunks(2 ** 32 - 1).toArray(), [[0, 1]]);
assert.deepStrictEqual(range(0).chunks(1).toArray(), []);

// windows
assert.deepStrictEqual(range(5).windows(3).toArray(), [[0, 1, 2], [1, 2, 3], [2, 3, 4]]);
assert.deepStrictEqual(range(6).windows(2).drop(3).toArray(), [[3, 4], [4, 5]]);
assert.deepStrictEqual(range(2).windows(3).toArray(), []);
assert.deepStrictEqual(range(2).windows(3, 'allow-partial').toArray(), [[0, 1]]);
assert.deepStrictEqual(range(3).windows(3, 'allow-partial').toArray(), [[0, 1, 2]]);
assert.deepStrictEqual(range(0).windows(3, 'allow-partial').toArray(), []);
{
  const windows = range(4).windows(2);
  windows.next().value.length = 0;
  assert.deepStrictEqual(windows.next().value, [1, 2]);
}

for (const method of ['chunks', 'windows']) {
  for (const [size, Ctor] of [[0, RangeError], [2 ** 32, RangeError], [1.5, TypeError], ['1', TypeError], [NaN, TypeError], [undefined, TypeError]]) {
    const it = source([1]);
    throwsType(() => it[method](size), Ctor, `${method}(${size})`);
    assert.deepStrictEqual(it.log, ['it']);
  }
}
throwsType(() => range(1).windows(1, 'nope'), TypeError, 'undersized');

// includes
assert.strictEqual(range(5).includes(3), true);
assert.strictEqual(range(5).includes(9), false);
assert.strictEqual([NaN].values().includes(NaN), true);
assert.strictEqual([0].values().includes(-0), true);
assert.strictEqual(range(5).includes(1, 2), false);
assert.strictEqual(range(5).includes(1, Infinity), false);
throwsType(() => range(5).includes(1, -1), RangeError, 'includes skip');
throwsType(() => range(5).includes(1, '1'), TypeError, 'includes skip string');
{
  const it = source([1, 2]);
  assert.strictEqual(it.includes(1), true);
  assert.deepStrictEqual(it.log, ['it']);
}

// join
assert.strictEqual(range(3).join(), '0,1,2');
assert.strictEqual(['a', null, undefined, 'b'].values().join('-'), 'a---b');
assert.strictEqual([].values().join('x'), '');
assert.strictEqual(range(2000).join(''), Array.from({ length: 2000 }, (_, i) => i).join(''));
{
  const it = source([Symbol()]);
  throwsType(() => it.join(), TypeError, 'join symbol');
  assert.deepStrictEqual(it.log, ['it']);
}

// zip
assert.deepStrictEqual(Iterator.zip([[1, 2, 3], ['a', 'b']]).toArray(), [[1, 'a'], [2, 'b']]);
assert.deepStrictEqual(Iterator.zip([[1, 2, 3], ['a']], { mode: 'longest' }).toArray(), [[1, 'a'], [2, undefined], [3, undefined]]);
assert.deepStrictEqual(Iterator.zip([[1, 2], ['a']], { mode: 'longest', padding: ['p', 'q'] }).toArray(), [[1, 'a'], [2, 'q']]);
assert.deepStrictEqual(Iterator.zip([[1], ['a']], { mode: 'strict' }).toArray(), [[1, 'a']]);
throwsType(() => Iterator.zip([[1, 2], ['a']], { mode: 'strict' }).toArray(), TypeError, 'strict short second');
throwsType(() => Iterator.zip([[1], ['a', 'b']], { mode: 'strict' }).toArray(), TypeError, 'strict short first');
throwsType(() => Iterator.zip([[1]], { mode: 'other' }), TypeError, 'mode');
throwsType(() => Iterator.zip(['str']), TypeError, 'zip string');
assert.deepStrictEqual(Iterator.zip([]).toArray(), []);

// every open iterator is closed, last first
{
  const log = [];
  const zipped = Iterator.zip([source([1, 2], log, 'a'), source([1], log, 'b'), source([1, 2], log, 'c')]);
  zipped.next();
  assert.strictEqual(zipped.next().done, true);
  assert.deepStrictEqual(log, ['c', 'a']);
}
{
  const log = [];
  const zipped = Iterator.zip([source([1], log, 'a'), source([1], log, 'b')]);
  assert.deepStrictEqual(zipped.return(), { value: undefined, done: true });
  assert.deepStrictEqual(log, ['b', 'a']);
}
{
  const log = [];
  throwsType(() => Iterator.zip(source([source([], log, 'a'), 5], log, 'input')), TypeError, 'zip element');
  assert.deepStrictEqual(log, ['a', 'input']);
}

// zipKeyed
{
  const sym = Symbol();
  const rows = Iterator.zipKeyed({ a: [1, 2], b: ['x'], skipped: undefined, [sym]: [true] }, { mode: 'longest', padding: { b: 'pad' } }).toArray();
  assert.strictEqual(Object.getPrototypeOf(rows[0]), null);
  assert.deepStrictEqual(Reflect.ownKeys(rows[0]), ['a', 'b', sym]);
  assert.strictEqual(rows[1].b, 'pad');
  assert.strictEqual(rows[1][sym], undefined);
  assert.strictEqual(rows.length, 2);
}

// values survive collections
{
  let total = 0;
  const objects = Iterator.zip([range(20000).map(i => ({ i })), range(20000).chunks(1)]);
  for (const [{ i }, [j]] of objects) total += i === j;
  assert.strictEqual(total, 20000);
  let windows = 0;
  for (const w of range(20000).map(i => ({ i })).windows(4)) windows += w[3].i - w[0].i;
  assert.strictEqual(windows, 3 * (20000 - 3));
}

console.log('new iterator helpers ok');
