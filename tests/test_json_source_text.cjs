const assert = require('node:assert');

function revive(text, edit) {
  const seen = [];
  const result = JSON.parse(text, function (key, value, context) {
    seen.push([key, context.source]);
    return edit ? edit.call(this, key, value, context) : value;
  });
  return { seen, result };
}

// primitives carry their source text, objects do not
{
  const { seen, result } = revive('{"a": 1.0, "b": [-0, "x\\u0041", true, null], "c": {}}');
  assert.deepStrictEqual(seen, [
    ['a', '1.0'], ['0', '-0'], ['1', '"x\\u0041"'], ['2', 'true'], ['3', 'null'], ['b', undefined], ['c', undefined], ['', undefined]
  ]);
  assert.deepStrictEqual(result, { a: 1, b: [-0, 'xA', true, null], c: {} });
}

// big integers can be recovered
assert.strictEqual(
  JSON.parse('{"id": 12345678901234567890}', (k, v, { source }) => typeof v === 'number' ? BigInt(source) : v).id,
  12345678901234567890n
);

// a value modified by the reviver loses its source
{
  const { seen } = revive('{"a": 1, "b": 2, "c": 3}', function (key, value) {
    if (key === 'a') this.b = 7;
    return value;
  });
  assert.deepStrictEqual(seen, [['a', '1'], ['b', undefined], ['c', '3'], ['', undefined]]);
}

// the last duplicate key wins, keys are visited in property order
assert.deepStrictEqual(revive('{"b": 1, "1": 2, "b": 3}').seen, [['1', '2'], ['b', '3'], ['', undefined]]);

// deleted and replaced members
assert.deepStrictEqual(JSON.parse('[1, 2, 3]', (k, v) => k === '1' ? undefined : v), [1, , 3]);
{
  const { result } = revive('{"a": 1, "b": {"c": 2}}', function (key, value) {
    if (key === 'a') this.b = [5];
    return Array.isArray(value) ? value.concat(9) : value;
  });
  assert.deepStrictEqual(result, { a: 1, b: [5, 9] });
}

// members that cannot be redefined stay as they are
assert.deepStrictEqual(JSON.parse('{"a": 1, "b": 2}', function (key, value) {
  if (key === 'a') Object.defineProperty(this, 'b', { configurable: false });
  return key === 'b' ? 22 : value;
}), { a: 1, b: 2 });

// boxed primitives are converted when written
const boxed = Object.assign(Object(1), { valueOf: () => 5 });
assert.strictEqual(JSON.stringify([boxed]), '[5]');
const boxedString = Object.assign(Object('a'), { toString: () => 'b' });
assert.strictEqual(JSON.stringify([boxedString]), '["b"]');
let holder;
JSON.stringify(1, function (k, v) { holder = this; return v; });
assert.strictEqual(Object.getPrototypeOf(holder), Object.prototype);

// survives collections in the reviver
{
  const big = JSON.stringify(Array.from({ length: 5000 }, (_, i) => ({ i, s: `v${i}` })));
  let sources = 0;
  const out = JSON.parse(big, (k, v, c) => { if (c.source) sources += c.source.length; return typeof v === 'object' ? { ...v, extra: [k] } : v; });
  assert.strictEqual(out[4999].s, 'v4999');
  assert(sources > 0);
}

// JSON.stringify reports errors from proxied arrays
{
  const boom = new Error('boom');
  const thrower = new Proxy([], { get(target, key) { if (key === 'length') throw boom; } });
  const coerced = new Proxy([], { get(target, key) { if (key === 'length') return { valueOf() { throw boom; } }; } });
  for (const array of [thrower, coerced]) {
    assert.throws(() => JSON.stringify(array), error => error === boom);
    assert.throws(() => JSON.stringify(null, array), error => error === boom);
  }
}

// a member deleted during the walk still reaches the replacer
{
  const object = { get a() { delete this.b; return 1; }, b: 2 };
  assert.strictEqual(JSON.stringify(object, (key, value) => key === 'b' ? `<${value}>` : value), '{"a":1,"b":"<undefined>"}');
}

// every way of reading the third argument sees the context
{
  const seen = [];
  const note = context => { seen.push(context.source); };
  const revivers = [
    (...args) => note(args[2]),
    function () { note(arguments[2]); },
    function (key, value) { note(arguments[2]); },
    function (key, value) { note(eval('arguments')[2]); },
    function (key, value) { (() => note(arguments[2]))(); },
    (key, value, { source }) => note({ source }),
    ((bound, key, value, context) => note(context)).bind(null, 0),
    new Proxy((key, value, context) => note(context), {}),
  ];
  for (const reviver of revivers) JSON.parse(' 1.0 ', reviver);
  assert.deepStrictEqual(seen, revivers.map(() => '1.0'));
  let count = 0;
  JSON.parse('1', function (key, value) { count = arguments.length; });
  assert.strictEqual(count, 3);
}

console.log('json source text ok');
