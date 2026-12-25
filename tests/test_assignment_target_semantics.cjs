const assert = require('node:assert');

// a call is a valid target in sloppy code, but only until it is evaluated
const context = 'var calls = 0, f = () => { calls++; return {} };';
for (const statement of ['f() = calls++', 'f()++', '--f()', 'f() += calls++', 'for (f() of [1, 2]);', 'for (f() in { a: 1 });', '(f()) = 1']) {
  const [name, count] = new Function(`${context} try { ${statement} } catch (e) { return [e.name, calls] } return []`)();
  assert.strictEqual(name, 'ReferenceError', statement);
  assert.strictEqual(count, 1, statement);
}

// the name of a function expression ignores writes in sloppy code
assert.strictEqual((function f() { f = 1; return typeof f })(), 'function');
assert.strictEqual((function f() { return (f = 5) })(), 5);
assert.strictEqual((function f() { f++; [f] = [1]; (() => { f = 1 })(); eval('f = 1'); return typeof f })(), 'function');
assert.throws(() => (function f() { 'use strict'; f = 1 })(), TypeError);
assert.throws(() => (function f() { eval('"use strict"; f = 1') })(), TypeError);
assert.throws(() => (class C { static m() { C = 1 } }).m(), TypeError);

// loop updates respect const
assert.throws(() => { for (const i = 0; i < 1; i++) {} }, TypeError);
assert.throws(() => { for (const i = 1; i > 0; --i) {} }, TypeError);

console.log('ok');
