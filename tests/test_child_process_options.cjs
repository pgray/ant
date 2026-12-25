const assert = require('node:assert');
const { exec, execFile, fork, spawn, spawnSync } = require('node:child_process');

if (process.platform === 'win32') {
  console.log('SKIP: uses /bin/sh');
  process.exit(0);
}

const watchdog = setTimeout(() => {
  console.log('FAIL: a child process never completed');
  process.exit(1);
}, 20000);

const run = (fn, ...args) => new Promise(resolve => {
  fn(...args, (error, stdout, stderr) => resolve({ error, stdout, stderr }));
});
const finish = child => new Promise(resolve => {
  const seen = { errors: [] };
  child.on('error', error => seen.errors.push(error));
  child.on('exit', (code, signal) => Object.assign(seen, { code, signal }));
  child.on('close', () => resolve({ ...seen, killed: child.killed }));
});
const codeOf = fn => {
  try { fn(); } catch (error) { return error.code; }
  return 'no error';
};

async function testExecEnvironment() {
  const env = { ...process.env, ANT_OPTION: 'seen' };
  assert.strictEqual((await run(exec, 'printf "$ANT_OPTION"', { env })).stdout, 'seen');
  if (process.versions.ant) assert.strictEqual((await exec('printf "$ANT_OPTION"', { env })).stdout, 'seen');
}

async function testShell() {
  assert.strictEqual((await run(exec, 'text', { shell: '/bin/echo' })).stdout, '-c text\n');
  assert.strictEqual((await run(execFile, 'text', [], { shell: '/bin/echo' })).stdout, '-c text\n');

  const missing = await run(exec, 'true', { shell: '/missing/shell' });
  assert.strictEqual(missing.error?.code, 'ENOENT');
  assert.strictEqual(missing.error.cmd, 'true');

  const spawned = await finish(spawn('true', { shell: '/missing/shell' }));
  assert.strictEqual(spawned.errors[0]?.code, 'ENOENT');
  assert.strictEqual(codeOf(() => spawn('true', { shell: 5 })), 'ERR_INVALID_ARG_TYPE');
}

async function testTimeout() {
  for (const [fn, ...args] of [[exec, 'printf out; exec sleep 30'], [execFile, '/bin/sh', ['-c', 'printf out; exec sleep 30']]]) {
    const { error, stdout } = await run(fn, ...args, { timeout: 300, killSignal: 'SIGKILL' });
    assert.ok(error, `${fn.name} ignored timeout`);
    assert.strictEqual(error.killed, true);
    assert.strictEqual(error.code, null);
    assert.strictEqual(error.signal, 'SIGKILL');
    assert.strictEqual(stdout, 'out');
  }

  const spawned = await finish(spawn('sleep', ['30'], { timeout: 50 }));
  assert.deepStrictEqual(spawned, { errors: [], code: null, signal: 'SIGTERM', killed: true });

  const sync = spawnSync('sleep', ['30'], { timeout: 50, killSignal: 'SIGINT' });
  assert.strictEqual(sync.error?.code, 'ETIMEDOUT');
  assert.strictEqual(sync.signal, 'SIGINT');
}

async function testMaxBuffer() {
  const endless = 'while :; do printf xxxxxxxx; done';
  for (const [fn, ...args] of [[exec, endless], [execFile, '/bin/sh', ['-c', endless]]]) {
    const { error, stdout } = await run(fn, ...args, { maxBuffer: 10 });
    assert.strictEqual(error?.code, 'ERR_CHILD_PROCESS_STDIO_MAXBUFFER');
    assert.strictEqual(error instanceof RangeError, true);
    assert.strictEqual(error.message, 'stdout maxBuffer length exceeded');
    assert.strictEqual(stdout, 'xxxxxxxxxx');
  }

  const stderr = await run(exec, 'printf 12345 >&2', { maxBuffer: 4 });
  assert.strictEqual(stderr.error?.message, 'stderr maxBuffer length exceeded');
  assert.strictEqual(stderr.stderr, '1234');

  const exact = await run(exec, 'printf 1234', { maxBuffer: 4 });
  assert.strictEqual(exact.error, null);
  assert.strictEqual(exact.stdout, '1234');

  const bytes = await run(exec, "printf '\u00e9\u00e9'", { maxBuffer: 3, encoding: 'buffer' });
  assert.strictEqual(bytes.error?.code, 'ERR_CHILD_PROCESS_STDIO_MAXBUFFER');
  assert.strictEqual(bytes.stdout.length, 3);

  const byDefault = await run(exec, 'head -c 1048577 /dev/zero');
  assert.strictEqual(byDefault.error?.code, 'ERR_CHILD_PROCESS_STDIO_MAXBUFFER');
}

async function testSignal() {
  const reason = new Error('why');
  for (const start of [
    signal => spawn('sleep', ['30'], { signal, killSignal: 'SIGKILL' }),
    signal => fork('30', [], { execPath: '/bin/sleep', execArgv: [], signal, killSignal: 'SIGKILL' }),
  ]) for (const early of [true, false]) {
    const controller = new AbortController();
    if (early) controller.abort(reason);
    const done = finish(start(controller.signal));
    if (!early) controller.abort(reason);

    const { errors, signal, killed } = await done;
    assert.strictEqual(errors.length, 1);
    assert.strictEqual(errors[0].name, 'AbortError');
    assert.strictEqual(errors[0].code, 'ABORT_ERR');
    assert.strictEqual(errors[0].cause, reason);
    assert.strictEqual(signal, 'SIGKILL');
    assert.strictEqual(killed, true);
  }

  for (const [fn, ...args] of [[exec, 'exec sleep 30'], [execFile, 'sleep', ['30']]]) {
    const controller = new AbortController();
    const done = run(fn, ...args, { signal: controller.signal });
    controller.abort();
    const { error } = await done;
    assert.strictEqual(error?.name, 'AbortError');
    assert.strictEqual(error.cmd, fn === exec ? 'exec sleep 30' : 'sleep 30');
  }

  const late = new AbortController();
  const child = spawn('true', [], { signal: late.signal });
  const done = finish(child);
  child.on('exit', () => late.abort());
  assert.deepStrictEqual(await done, { errors: [], code: 0, signal: null, killed: false });
}

function testValidation() {
  const cases = [
    [{ signal: null }, 'ERR_INVALID_ARG_TYPE'],
    [{ signal: {} }, 'ERR_INVALID_ARG_TYPE'],
    [{ timeout: -1 }, 'ERR_OUT_OF_RANGE'],
    [{ timeout: '5' }, 'ERR_OUT_OF_RANGE'],
    [{ killSignal: 'SIGNOPE' }, 'ERR_UNKNOWN_SIGNAL'],
    [{ killSignal: {} }, 'ERR_INVALID_ARG_TYPE'],
    [{ cwd: 5 }, 'ERR_INVALID_ARG_TYPE'],
  ];
  for (const [options, code] of cases)
    for (const start of [() => spawn('true', [], options), () => exec('true', options, () => {}), () => execFile('true', [], options)])
      assert.strictEqual(codeOf(start), code, JSON.stringify(options));

  assert.strictEqual(codeOf(() => exec('true', { maxBuffer: -1 }, () => {})), 'ERR_OUT_OF_RANGE');
  assert.strictEqual(codeOf(() => spawnSync('true', [], { killSignal: 'SIGNOPE' })), 'ERR_UNKNOWN_SIGNAL');

  const child = spawn('sleep', ['30']);
  assert.strictEqual(codeOf(() => child.kill('SIGNOPE')), 'ERR_UNKNOWN_SIGNAL');
  assert.strictEqual(child.kill('SIGQUIT'), true);
  return finish(child).then(({ signal }) => assert.strictEqual(signal, 'SIGQUIT'));
}

(async () => {
  for (const test of [testExecEnvironment, testShell, testTimeout, testMaxBuffer, testSignal, testValidation]) await test();
  clearTimeout(watchdog);
  console.log('PASS');
})().catch(error => {
  console.log('FAIL:', error && (error.stack || error.message));
  process.exit(1);
});
