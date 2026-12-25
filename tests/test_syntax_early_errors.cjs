const assert = require('node:assert');

const parse = source => new Function(source);
const rejects = source => assert.throws(() => (0, eval)(source), SyntaxError, source);

for (const source of [
  '1 ?? 2 || 3', '1 || 2 ?? 3', '1 ?? 2 && 3', '1 && 2 ?? 3',
  '-1 ** 2', 'typeof 1 ** 2', 'void 1 ** 2', 'delete a.b ** 2', 'async () => await 1 ** 2',
  'switch (1) { default: default: }', 'switch (1) { 1: }',
  '({ x: f() } = {})', '[f()] = []', 'f() &&= 1', 'f() ??= 1', 'new f() = 1', 'f`` = 1', 'f?.() = 1', 'import(1) = 1',
  '"use strict"; f() = 1', '"use strict"; f()++', '"use strict"; for (f() of []);',
  'import.meta', '{ using x = null, [a] = []; }', '{ using {a} = {}; }',
  '(async (x = await) => {})', '(async (x = (y = await) => {}) => {})', '(async (x = await 1) => {})',
  'async function f(x = await 1) {}', '(async (x = class { [await] = 1 }) => {})',
  '\\u0061sync function f() {}',
]) rejects(source);

for (const source of [
  '(1 ?? 2) || 3', '1 ?? (2 && 3)', '1 && 2 || 3', '1 | 2 ?? 3',
  '(-1) ** 2', '2 ** -1', '(typeof 1) ** 2', 'let q; ++q ** 2; q-- ** 2',
  'switch (1) { case 1: default: case 2: }',
  'if (0) f() = 1', 'if (0) f()++', 'for (f() of []);', 'if (0) f() += 1',
  '(async (x = () => await) => {})', '(async (x = function () { await }) => {})', '(async (x = { await: 1 }.await) => {})',
  'async(await)', 'throw /* same line */ 1',
  'var using; using\n[0]', 'for (using of []);',
]) assert.doesNotThrow(() => parse(source), source);
assert.throws(() => Function('import.meta'), SyntaxError);
assert.throws(() => Function('a = import.meta', ''), SyntaxError);
assert.throws(() => Function('let', '"use strict"'), SyntaxError);
assert.strictEqual(Function('let', 'return let')(1), 1);

console.log('ok');
