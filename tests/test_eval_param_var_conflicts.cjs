const assert = require('node:assert');

const id = (s) => s;
globalThis.outer = 'outer';

const isSyntaxError = (fn) => {
  let thrown;
  try { fn(); } catch (e) { thrown = e; }
  assert.ok(thrown instanceof SyntaxError, `${fn}: ${thrown}`);
};

for (let round = 0; round < 3; round++) {
  // `var` in a parameter's direct eval may not redeclare a parameter
  isSyntaxError(() => (function (a, b = eval(id('var a = 1'))) {})());
  isSyntaxError(() => (function (b = eval(id('var c')), c) {})());
  isSyntaxError(() => (function (b = eval(id('var b'))) {})());
  isSyntaxError(() => (function ({ a }, b = eval(id('var a'))) {})({}));
  isSyntaxError(() => (function (a, b = eval(id('function a() {}'))) {})());
  isSyntaxError(() => (function (a, b = eval(id('eval("var a")'))) {})());
  isSyntaxError(() => ((a, b = eval(id('var a'))) => {})());
  isSyntaxError(() => (function* (a, b = eval(id('var a'))) {})());
  isSyntaxError(() => (async function* (a, b = eval(id('var a'))) {})());
  isSyntaxError(() => ({ m(a, b = eval(id('var a'))) {} }).m());
  isSyntaxError(() => ({ set m([a, b = eval(id('var a'))]) {} }).m = []);

  // nor `arguments`, which every function but an arrow binds with them
  isSyntaxError(() => (function (a = eval(id('var arguments'))) {})());
  isSyntaxError(() => (function (a = eval(id('var arguments = 1'))) { var arguments; })());
  isSyntaxError(() => (function (arguments, a = eval(id('var arguments'))) {})());
  isSyntaxError(() => ((a = eval(id('var arguments')), arguments) => {})());
  assert.strictEqual(((a = eval(id('var arguments = 7')), b = () => arguments) => b())(), 7);

  // a clash that only Annex B.3.2 hoisting would make is skipped
  assert.strictEqual((function (a, b = eval(id('{ function a() {} } typeof a'))) { return b; })(1), 'number');

  // other names land outside the parameters, where they and the body see them
  assert.deepStrictEqual((function (a = eval(id('var x = 1; x')), b = () => x) { return [a, b(), x]; })(), [1, 1, 1]);
  assert.deepStrictEqual((function (a = eval(id('var x = 1; x')), b = () => x) { var x = 2; return [b(), x]; })(), [1, 2]);
  assert.strictEqual((function (a = eval(id('var outer = 1'))) { return outer; })(), 1);
  assert.strictEqual((function (a = eval(id('"use strict"; var a = 3; a'))) { return a; })(), 3);
  assert.strictEqual((function (a, g = () => { eval(id('var a = 5')); return a; }) { return g() + a; })(1), 6);
  assert.strictEqual((function (a, g = () => eval(id('a')), h = eval(id('a = 2'))) { return g() + h; })(1), 4);

  // the body may redeclare a parameter
  assert.strictEqual((function (a, b = eval(id('0'))) { eval(id('var a = 4')); return a; })(1), 4);
  assert.strictEqual((function (a, b = eval(id('0'))) { eval(id('var arguments = 4')); return arguments; })(1), 4);
  assert.strictEqual((function (a) { eval(id('var a = 4')); return a; })(1), 4);
}
assert.strictEqual(outer, 'outer');
console.log('ok');
