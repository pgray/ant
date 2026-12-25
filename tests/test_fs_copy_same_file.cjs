const assert = require('node:assert');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');

const root = fs.mkdtempSync(path.join(os.tmpdir(), 'ant-fs-copy-'));
const { COPYFILE_EXCL } = fs.constants;
const a = path.join(root, 'a');
const b = path.join(root, 'b');
const hard = path.join(root, 'hard');
const soft = path.join(root, 'soft');
const dir = path.join(root, 'dir');
const links = process.platform !== 'win32';

const reset = () => {
  fs.rmSync(root, { recursive: true, force: true });
  fs.mkdirSync(dir, { recursive: true });
  fs.writeFileSync(a, 'content');
  fs.writeFileSync(b, 'other');
  fs.linkSync(a, hard);
  if (links) fs.symlinkSync('a', soft);
  fs.writeFileSync(path.join(dir, 'x'), 'x');
};
const callback = fn => (...args) => new Promise((resolve, reject) => {
  fn(...args, error => error ? reject(error) : resolve());
});
const codeOf = async fn => {
  try { await fn(); } catch (error) { return error.code; }
  return null;
};
const read = file => fs.readFileSync(file, 'utf8');

const copies = [
  ['copyFileSync', fs.copyFileSync],
  ['copyFile', callback(fs.copyFile)],
  ['promises.copyFile', fs.promises.copyFile],
];
const trees = [
  ['cpSync', fs.cpSync],
  ['cp', callback(fs.cp)],
  ['promises.cp', fs.promises.cp],
];

async function testCopyFile(name, copy) {
  for (const [from, to] of [[a, a], [a, hard], ...(links ? [[a, soft], [soft, a]] : [])]) {
    reset();
    await codeOf(() => copy(from, to));
    assert.strictEqual(read(a), 'content', `${name} ${path.basename(from)} -> ${path.basename(to)}`);
  }

  reset();
  assert.strictEqual(await codeOf(() => copy(a, b, COPYFILE_EXCL)), 'EEXIST', name);
  assert.strictEqual(read(b), 'other', name);
  assert.strictEqual(await codeOf(() => copy(a, b, 8)), 'ERR_OUT_OF_RANGE', name);
  assert.strictEqual(await codeOf(() => copy(a, b)), null, name);
  assert.strictEqual(read(b), 'content', name);
}

async function testCp(name, cp) {
  for (const [from, to, options] of [
    [a, a], [a, hard], [a, path.join(dir, '..', 'a')],
    [dir, dir, { recursive: true }],
    [dir, path.join(dir, 'nested', 'copy'), { recursive: true }],
  ]) {
    reset();
    assert.strictEqual(await codeOf(() => cp(from, to, options)), 'ERR_FS_CP_EINVAL', `${name} ${from} -> ${to}`);
    assert.strictEqual(read(a), 'content', name);
    assert.deepStrictEqual(fs.readdirSync(dir), ['x'], name);
  }

  if (links) {
    reset();
    assert.ok(await codeOf(() => cp(soft, a)), `${name} replaced a file by a link to itself`);
    assert.strictEqual(read(a), 'content', name);
  }

  reset();
  assert.strictEqual(await codeOf(() => cp(a, b)), null, name);
  assert.strictEqual(read(b), 'content', name);
}

(async () => {
  try {
    for (const [name, copy] of copies) await testCopyFile(name, copy);
    for (const [name, cp] of trees) await testCp(name, cp);
  } finally {
    fs.rmSync(root, { recursive: true, force: true });
  }
  console.log('PASS');
})().catch(error => {
  console.log('FAIL:', error && (error.stack || error.message));
  process.exit(1);
});
