const assert = require('node:assert');
const { DatabaseSync } = require('node:sqlite');

const db = new DatabaseSync(':memory:');
const select = db.prepare('SELECT $a AS a, $b AS b');
const row = params => ({ ...select.get(params) });

const caught = run => {
  try {
    run();
  } catch (error) {
    return error;
  }
  return undefined;
};

assert.deepStrictEqual(row({ a: 1, b: 'two' }), { a: 1, b: 'two' });

const order = [];
assert.deepStrictEqual(row({
  get b() { order.push('b'); return 'getter'; },
  get a() { order.push('a'); return 7n; },
}), { a: 7, b: 'getter' });
assert.deepStrictEqual(order, ['b', 'a'], 'each getter runs once, in property order');

const defined = Object.defineProperty({ a: 1 }, 'b', { enumerable: true, get: () => new Uint8Array([1, 2]) });
assert.deepStrictEqual([...row(defined).b], [1, 2]);

const hidden = Object.defineProperty({ a: 1 }, 'b', { value: 2, enumerable: false });
assert.deepStrictEqual(row(hidden), { a: 1, b: null }, 'only enumerable properties bind');

class Params {
  a = 1;
  get b() { return 'inherited'; }
}
assert.deepStrictEqual(row(new Params()), { a: 1, b: null }, 'only own properties bind');

const proxy = new Proxy({ a: 1, b: 2 }, { get: (target, key) => target[key] * 10 });
assert.deepStrictEqual(row(proxy), { a: 10, b: 20 });

const thrown = new Error('from the getter');
assert.strictEqual(caught(() => row({ a: 1, get b() { throw thrown; } })), thrown);

const unknown = caught(() => row({ get c() { return 1; } }));
assert.strictEqual(unknown.code, 'ERR_INVALID_STATE');
assert.strictEqual(unknown.message, "Unknown named parameter 'c'");

const symbol = caught(() => row({ get a() { return Symbol('x'); } }));
assert.strictEqual(symbol.code, 'ERR_INVALID_ARG_TYPE');

const busy = { get a() { for (let i = 0; i < 2000; i++) ({ s: 'x'.repeat(100) + i }); return 'kept' + 1; }, get b() { return 'also' + 2; } };
for (let i = 0; i < 50; i++) assert.deepStrictEqual(row(busy), { a: 'kept1', b: 'also2' });

const doomed = new DatabaseSync(':memory:');
const late = doomed.prepare('SELECT $a AS a, $b AS b');
const closed = caught(() => late.get({ get a() { doomed.close(); return 1; }, b: 2 }));
assert.strictEqual(closed.code, 'ERR_INVALID_STATE', 'a getter may close the database');

db.close();
console.log('sqlite named accessors ok');
