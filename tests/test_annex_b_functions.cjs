const assert = require('node:assert');

function run(source) {
  return (0, eval)(source);
}

function inFunction(body) {
  return new Function(body)();
}

// an `if` branch behaves as if it were wrapped in a block
assert.strictEqual(inFunction('if (true) function f() { return 1 } return f()'), 1);
assert.strictEqual(inFunction('if (false) function f() {} else function g() { return 2 } return [typeof f, g()].join()'), 'undefined,2');
assert.strictEqual(inFunction('var before = typeof f; if (true) function f() {} return before + typeof f'), 'undefinedfunction');
assert.strictEqual(inFunction('let f = 1; if (true) function f() {} return f'), 1);
assert.strictEqual(inFunction('if (true) function f() { f = 2; return typeof f } var inner = f(); return inner + typeof f'), 'numberfunction');
assert.strictEqual(run('if (true) function annexGlobal() { return 3 } annexGlobal()'), 3);
assert.strictEqual(typeof annexGlobal, 'function');
assert.strictEqual(inFunction('eval("if (true) function f() { return 4 }"); return f()'), 4);
for (const source of [
  '"use strict"; if (true) function f() {}',
  'if (true) function* f() {}',
  'if (true) async function f() {}',
  'if (true) l: function f() {}',
  'while (false) function f() {}',
]) assert.throws(() => run(source), SyntaxError, source);

// the var is written when the declaration is evaluated, not when the block is entered
assert.strictEqual(inFunction('{ var inside = typeof f; f = 1; function f() {} } return inside + typeof f'), 'functionnumber');
assert.strictEqual(inFunction('out: { break out; function f() {} } return typeof f'), 'undefined');
assert.strictEqual(inFunction('switch (1) { case 0: function f() {} case 1: } return typeof f'), 'undefined');
assert.strictEqual(inFunction('switch (0) { case 0: function f() { return 5 } } return f()'), 5);
assert.strictEqual(inFunction('{ function f() { return 1 } } { function f() { return 2 } } return f()'), 2);

// labels do not hide a declaration
assert.strictEqual(inFunction('{ l: function f() { return 6 } } return f()'), 6);
assert.strictEqual(inFunction('l: m: function f() { return 7 } return f()'), 7);
assert.strictEqual(inFunction('switch (0) { case 0: l: function f() { return 8 } } return f()'), 8);
assert.throws(() => run('{ let f; l: function f() {} }'), SyntaxError);

// names that stay block scoped
assert.strictEqual(inFunction('let f = 1; { function f() {} } return f'), 1);
assert.strictEqual(new Function('f', '{ function f() {} } return f')(9), 9);
assert.strictEqual(inFunction('try { throw 1 } catch ({ f }) { { function f() {} } } return typeof f'), 'undefined');
assert.strictEqual(inFunction('{ async function f() {} } return typeof f'), 'undefined');
assert.strictEqual(inFunction('"use strict"; { function f() {} } return typeof f'), 'undefined');

// closures see the var, hot loops stay correct
const loop = new Function('n', 'var sum = 0; for (var i = 0; i < n; i++) { if (i & 1) function f(x) { return x + i } else f = x => x; sum += f(1) } return sum');
assert.strictEqual(loop(4000), 4000 / 2 + 4000 / 2 + (4000 / 2) * (4000 / 2));

// the implied block is not part of the ESTree output
if (typeof Ant !== 'undefined') {
  const { parseJavaScript } = require('ant:syntax');
  const [branch] = parseJavaScript('if (a) function f() {} else function g() {}').body;
  assert.strictEqual(branch.consequent.type, 'FunctionDeclaration');
  assert.strictEqual(branch.alternate.type, 'FunctionDeclaration');
}

console.log('ok');
