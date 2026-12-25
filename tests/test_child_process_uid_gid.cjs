const assert = require('node:assert');
const { exec, execFile, execFileSync, execSync, fork, spawn, spawnSync } = require('node:child_process');

const thrown = fn => {
  try { fn(); } catch (error) { return error; }
  return null;
};

for (const [key, value] of [['uid', 1.5], ['uid', 'x'], ['gid', NaN], ['gid', 2 ** 31]]) {
  for (const run of [spawn, spawnSync, execFile, execFileSync]) {
    const error = thrown(() => run('/bin/true', [], { [key]: value }));
    assert.strictEqual(error && error.code, 'ERR_INVALID_ARG_TYPE', `${run.name} ${key}: ${String(value)}`);
  }
}

if (process.platform === 'win32' || !process.getuid || process.getuid() !== 0) {
  console.log('SKIP: changing uid and gid needs root');
  process.exit(0);
}

const command = 'id -u; id -g; id -G';
const ids = { uid: 65534, gid: 65533 };
const expected = '65534\n65533\n65533\n';

const collect = child => new Promise((resolve, reject) => {
  let out = '';
  child.on('error', reject);
  child.stdout.on('data', chunk => { out += chunk; });
  child.on('close', () => resolve(out));
});
const callback = (run, ...args) => new Promise((resolve, reject) => {
  run(...args, (error, stdout) => error ? reject(error) : resolve(stdout));
});

(async () => {
  assert.strictEqual(String(spawnSync('/bin/sh', ['-c', command], ids).stdout), expected);
  assert.strictEqual(String(execFileSync('/bin/sh', ['-c', command], ids)), expected);
  assert.strictEqual(String(execSync(command, ids)), expected);
  assert.strictEqual(await collect(spawn('/bin/sh', ['-c', command], ids)), expected);
  assert.strictEqual(await callback(execFile, '/bin/sh', ['-c', command], ids), expected);
  assert.strictEqual(await callback(exec, command, ids), expected);
  assert.strictEqual(await collect(fork('-c', [command], { ...ids, execPath: '/bin/sh', silent: true })), expected);
  assert.strictEqual(String(spawnSync('id', ['-u'], { uid: null, gid: undefined }).stdout), '0\n');

  process.setgid(65533);
  process.setuid(65534);

  const denied = { uid: 0, cwd: '/' };
  assert.strictEqual(spawnSync('/bin/true', [], denied).error?.code, 'EPERM');
  for (const run of [
    () => spawn('/bin/true', [], denied),
    () => fork('/dev/null', [], { ...denied, execPath: '/bin/true' }),
    () => exec('true', denied, () => {}),
    () => execFile('/bin/true', [], denied, () => {}),
  ]) assert.strictEqual(thrown(run)?.code, 'EPERM', String(run));

  console.log('PASS');
})().catch(error => {
  console.log('FAIL:', error && (error.stack || error.message));
  process.exit(1);
});
