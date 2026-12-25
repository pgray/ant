const assert = require('node:assert');
const { execFileSync } = require('node:child_process');

const run = source => (0, eval)(source);
const rejects = source => assert.throws(() => run(source), SyntaxError, JSON.stringify(source));

// every line terminator ends a line comment and allows semicolon insertion
for (const newline of ['\n', '\r', '\r\n', '\u2028', '\u2029']) {
  const name = JSON.stringify(newline);
  assert.strictEqual(run(`//x${newline}1`), 1, name);
  assert.strictEqual(run(`#!x${newline}2`), 2, name);
  assert.strictEqual(run(`<!--x${newline}3`), 3, name);
  assert.strictEqual(run(`4${newline}--> x`), 4, name);
  assert.strictEqual(run(`5/*${newline}*/--> x`), 5, name);
  assert.strictEqual(run(`var a = 1${newline}var b = 6; b`), 6, name);
  assert.strictEqual(run(`var a = 1/*${newline}*/var b = 7; b`), 7, name);
  assert.strictEqual(run('`${1 //x' + newline + '}`'), '1', name);
  assert.strictEqual(run(`8${newline}+1`), 9, name);
  rejects(`throw${newline}1`);
}
assert.strictEqual(run('/**/ /**/ --> x\n1'), 1);
rejects('1 --> x');
rejects('1 /**/ --> x');

// HTML-like comments do not exist in modules
const inModule = source => {
  try {
    execFileSync(process.execPath, ['--input-type=module', '-e', source], { stdio: 'pipe' });
    return true;
  } catch {
    return false;
  }
};
assert.strictEqual(inModule('export {}; let x = 1, y = 0; if (x<!--y) {}'), true);
assert.strictEqual(inModule('export {};\n--> x'), false);

// numbers
assert.strictEqual(run('1\u00a0+1'), 2);
assert.strictEqual(run('1\ufeff+1'), 2);
assert.strictEqual(run('.1_5'), 0.15);
for (const source of ['0b', '0o', '0x', '0b12', '.0_e1', '.1_', '1__0', '3in []']) rejects(source);

// `#` and the name are one token
assert.strictEqual(run('class A { #x = 1; m() { return this.#x + (#x in this) } } new A().m()'), 2);
for (const source of [
  'class A { # x }',
  'class A { #x; m() { return this.# x } }',
  'class A { #x; m() { return this?.# x } }',
  'class A { #x; m() { return # x in this } }',
  'class A { #x; m() { return #x } }',
  'class A { #x; m() { return 1 + #x in this } }',
  'class A { #x; m() { return (#x) in this } }',
  'function f() {# ABC}',
]) rejects(source);

// `extends` is reserved
assert.strictEqual(run('({ extends: 1 }).extends'), 1);
assert.strictEqual(run('class P {} class Q extends P {} new Q() instanceof P'), true);
for (const source of ['var extends', 'class extends {}', 'class A \\u0065xtends Object {}']) rejects(source);

// only a verbatim directive makes code strict
const strict = body => new Function(body + '; return this === undefined')();
assert.strictEqual(strict('"use strict"'), true);
assert.strictEqual(strict('"a"; "use strict"'), true);
assert.strictEqual(strict('"use\\x20strict"'), false);
assert.strictEqual(strict('"use str\\\nict"'), false);
assert.strictEqual(strict('("use strict")'), false);
assert.strictEqual(strict('; "use strict"'), false);
rejects('"use strict"\n010');

console.log('ok');
