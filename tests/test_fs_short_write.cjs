// A write that stops part way (full disk, RLIMIT_FSIZE) must continue and surface the errno.
const assert = require('node:assert');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { spawnSync } = require('node:child_process');

if (process.platform === 'win32') {
  console.log('SKIP: relies on RLIMIT_FSIZE');
  process.exit(0);
}

const SIZE = 256 * 1024;

async function child(file) {
  const data = Buffer.alloc(SIZE, 65);
  const callback = fn => new Promise((resolve, reject) => fn(error => (error ? reject(error) : resolve())));
  const handle = async fn => {
    const h = await fs.promises.open(file, 'w');
    try { return await fn(h); } finally { await h.close(); }
  };

  const cases = {
    'promises.writeFile': () => fs.promises.writeFile(file, data),
    'promises.writeFile string': () => fs.promises.writeFile(file, 'A'.repeat(SIZE)),
    'promises.appendFile': () => fs.promises.appendFile(file, data),
    'writeFile callback': () => callback(done => fs.writeFile(file, data, done)),
    'appendFile callback': () => callback(done => fs.appendFile(file, data, done)),
    writeFileSync: async () => fs.writeFileSync(file, data),
    appendFileSync: async () => fs.appendFileSync(file, data),
    'FileHandle.writeFile': () => handle(h => h.writeFile(data)),
  };

  for (const [name, run] of Object.entries(cases)) {
    fs.rmSync(file, { force: true });
    let outcome = 'resolved';
    try { await run(); } catch (error) { outcome = `${error.code} ${error.syscall}`; }
    const size = fs.statSync(file).size;
    assert.ok(size > 0 && size < SIZE, `${name}: the limit was not hit (${size})`);
    assert.strictEqual(outcome, 'EFBIG write', name);
  }

  await assert.rejects(fs.promises.copyFile(process.execPath, file), error => error.code === 'EFBIG');

  // One write() call reports how much it wrote instead of failing.
  await handle(async h => {
    const { bytesWritten } = await h.write(data);
    assert.ok(bytesWritten > 0 && bytesWritten < SIZE);
    assert.strictEqual(fs.statSync(file).size, bytesWritten);
  });
}

async function main() {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'ant-short-write-'));
  try {
    const result = spawnSync('/bin/sh', [
      '-c', 'trap "" XFSZ; ulimit -f 32; exec "$0" "$1" child "$2"',
      process.execPath, __filename, path.join(dir, 'out'),
    ], { encoding: 'utf8' });
    assert.strictEqual(result.status, 0, result.stdout + result.stderr);

    const whole = path.join(dir, 'whole');
    await fs.promises.writeFile(whole, Buffer.alloc(3 * SIZE, 66));
    assert.ok(fs.readFileSync(whole).equals(Buffer.alloc(3 * SIZE, 66)));
    await fs.promises.writeFile(whole, 'tail', { flag: 'a' });
    assert.strictEqual(fs.statSync(whole).size, 3 * SIZE + 4);
    await fs.promises.writeFile(whole, '');
    assert.strictEqual(fs.statSync(whole).size, 0);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
  console.log('PASS');
}

(process.argv[2] === 'child' ? child(process.argv[3]) : main()).catch(error => {
  console.error(error);
  process.exit(1);
});
