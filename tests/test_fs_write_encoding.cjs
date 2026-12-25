const assert = require('node:assert');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');

const root = fs.mkdtempSync(path.join(os.tmpdir(), 'ant-fs-encoding-'));
const file = path.join(root, 'file');
const callback = fn => (...args) => new Promise((resolve, reject) => {
  fn(...args, error => error ? reject(error) : resolve());
});
const withFd = write => async (_, text, encoding) => {
  const fd = fs.openSync(file, 'w');
  try { await write(fd, text, encoding); } finally { fs.closeSync(fd); }
};
const withHandle = write => async (_, text, encoding) => {
  const handle = await fs.promises.open(file, 'w');
  try { await write(handle, text, encoding); } finally { await handle.close(); }
};
const errorOf = async fn => {
  try { await fn(); } catch (error) { return error; }
  return null;
};

const files = [
  ['writeFileSync', fs.writeFileSync],
  ['writeFileSync options', (to, text, encoding) => fs.writeFileSync(to, text, { encoding })],
  ['writeFile', callback(fs.writeFile)],
  ['promises.writeFile', fs.promises.writeFile],
  ['appendFileSync', fs.appendFileSync],
  ['appendFile', callback(fs.appendFile)],
  ['promises.appendFile', (to, text, encoding) => fs.promises.appendFile(to, text, { encoding })],
  ['FileHandle.writeFile', withHandle((handle, text, encoding) => handle.writeFile(text, encoding))],
];
const writes = [
  ['writeSync', withFd((fd, text, encoding) => fs.writeSync(fd, text, null, encoding))],
  ['writeSync position', withFd((fd, text, encoding) => fs.writeSync(fd, text, 0, encoding))],
  ['write', withFd((fd, text, encoding) => callback(fs.write)(fd, text, null, encoding))],
  ['FileHandle.write', withHandle((handle, text, encoding) => handle.write(text, null, encoding))],
];
const encodings = [
  ['hex', '00ff61'], ['base64', 'AP9hYg=='], ['base64url', '-_-_'],
  ['latin1', 'z\u00e9'], ['binary', 'z\u00ff'], ['ascii', 'z\u00e9'],
  ['utf16le', 'z\u00e9'], ['ucs2', 'z'], ['UCS-2', 'z'], ['utf8', 'z\u00e9'], ['HEX', '6162'],
];

(async () => {
  for (const [name, write] of [...files, ...writes]) {
    for (const [encoding, text] of encodings) {
      fs.rmSync(file, { force: true });
      await write(file, text, encoding);
      const expected = Buffer.from(text, encoding).toString('hex');
      assert.strictEqual(fs.readFileSync(file).toString('hex'), expected, `${name} ${encoding}`);
    }
  }

  for (const [name, write] of files) {
    const error = await errorOf(() => write(file, 'x', 'bogus'));
    assert.strictEqual(error?.code, 'ERR_INVALID_ARG_VALUE', name);
  }
  for (const [name, write] of writes) {
    const error = await errorOf(() => write(file, 'abc', 'hex'));
    assert.strictEqual(error?.code, 'ERR_INVALID_ARG_VALUE', name);
  }

  await new Promise((resolve, reject) => {
    fs.createWriteStream(file, { encoding: 'hex' }).on('close', resolve).on('error', reject).end('6162');
  });
  assert.strictEqual(fs.readFileSync(file, 'utf8'), 'ab');

  fs.rmSync(root, { recursive: true, force: true });
  console.log('PASS');
})().catch(error => {
  fs.rmSync(root, { recursive: true, force: true });
  console.log('FAIL:', error && (error.stack || error.message));
  process.exit(1);
});
