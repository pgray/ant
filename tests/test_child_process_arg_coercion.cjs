const assert = require('node:assert');
const { execFile, execFileSync, spawn, spawnSync } = require('node:child_process');

if (process.platform === 'win32') {
  console.log('SKIP: uses printf');
  process.exit(0);
}

const values = [1, 1.5, true, false, null, undefined, 2n, {}, [1, 2], { toString: () => 'own' }, 'text'];
const expected = values.map(value => `<${String(value)}>`).join('');
const args = ['<%s>', ...values];

assert.strictEqual(String(spawnSync('printf', args).stdout), expected);
assert.strictEqual(String(execFileSync('printf', args)), expected);
assert.strictEqual(String(spawnSync('printf', args.slice(1, 3), { argv0: 'x' }).stdout), '1');

{
  const failure = new RangeError('from toString');
  let caught;
  try { spawnSync('printf', [{ toString() { throw failure; } }]); } catch (error) { caught = error; }
  assert.strictEqual(caught, failure);
}

let symbolError;
try { spawnSync('printf', [Symbol('x')]); } catch (error) { symbolError = error; }
assert.strictEqual(symbolError?.name, 'TypeError');

let out = '';
const child = spawn('printf', args);
child.stdout.on('data', chunk => { out += chunk; });
child.on('close', () => {
  assert.strictEqual(out, expected);
  execFile('printf', args, (error, stdout) => {
    assert.strictEqual(error, null);
    assert.strictEqual(stdout, expected);
    console.log('PASS');
  });
});
