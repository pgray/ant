const assert = require('node:assert');
const { spawnSync } = require('node:child_process');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');

if (process.platform === 'win32') {
  console.log('skip: native addon fixture requires a Unix compiler');
  process.exit(0);
}

const ITEMS = 1000;
const QUEUE = 4;
const WOULD_DEADLOCK = 21;

function send(run, mode) {
  return new Promise(resolve => {
    const items = [];
    let status;
    const done = (refused, full) => resolve({ items, refused, full, status });
    status = run(item => items.push(item), done, mode);
  });
}

async function main() {
  const directory = fs.mkdtempSync(path.join(os.tmpdir(), 'ant-napi-tsfn-'));
  try {
    const addon = path.join(directory, 'binding.node');
    const source = path.join(__dirname, 'fixtures/napi-threadsafe/binding.c');
    const flags = process.platform === 'darwin' ? ['-bundle', '-undefined', 'dynamic_lookup'] : ['-shared', '-fPIC', '-pthread'];
    const build = spawnSync('cc', [...flags, source, '-o', addon], { encoding: 'utf8', timeout: 30000 });
    assert.strictEqual(build.status, 0, build.stderr);
    const { run } = require(addon);

    for (let i = 0; i < 5; i++) {
      const { items, refused } = await send(run, 0);
      assert.strictEqual(refused, 0, 'a blocking call waits for room');
      assert.strictEqual(items.length, ITEMS);
      assert.ok(items.every((item, at) => item === at), 'items arrive in order');
    }

    const { items, full, status } = await send(run, 1);
    assert.strictEqual(full, 2, 'a nonblocking call reports a full queue');
    assert.strictEqual(items.length, QUEUE);
    assert.strictEqual(status, WOULD_DEADLOCK, 'the loop thread cannot wait for itself');

    console.log('N-API blocking threadsafe calls ok');
  } finally {
    fs.rmSync(directory, { recursive: true, force: true });
  }
}

main().catch(error => {
  console.error(error);
  process.exitCode = 1;
});
