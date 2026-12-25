const assert = require('node:assert');
const { spawn } = require('node:child_process');
const fs = require('node:fs');
const http = require('node:http');
const os = require('node:os');
const path = require('node:path');

if (process.platform === 'win32') {
  console.log('skip: file modes are POSIX-only');
  process.exit(0);
}

const root = fs.mkdtempSync(path.join(os.tmpdir(), 'ant-login-'));
const bin = path.join(root, 'bin');
fs.mkdirSync(bin);
for (const name of ['xdg-open', 'open']) fs.writeFileSync(path.join(bin, name), '#!/bin/sh\nexit 0\n', { mode: 0o755 });

let token = '';
const server = http.createServer((req, res) => {
  const reply = req.url.endsWith('/start')
    ? { code: 'code', verifyUrl: 'http://127.0.0.1:1/', interval: 1, expiresIn: 20 }
    : { status: 'done', token, email: 'user@example.test' };
  res.setHeader('content-type', 'application/json');
  res.end(JSON.stringify(reply));
});

function login(home) {
  return new Promise((resolve, reject) => {
    const child = spawn(process.execPath, ['login'], {
      env: {
        ...process.env,
        HOME: home,
        PATH: `${bin}${path.delimiter}${process.env.PATH}`,
        ANTS_URL: `http://127.0.0.1:${server.address().port}`,
        ANT_NO_VERSION_CHECK: '1',
      },
      stdio: ['ignore', 'pipe', 'pipe'],
    });
    let output = '';
    child.stdout.on('data', chunk => { output += chunk; });
    child.stderr.on('data', chunk => { output += chunk; });
    child.once('error', reject);
    child.once('exit', status => resolve({ status, output }));
  });
}

async function check(name, prepare) {
  const home = path.join(root, name);
  fs.mkdirSync(home);
  const npmrc = path.join(home, '.npmrc');
  const before = prepare(npmrc, home) ?? '';
  token = `token-${name}`;
  const { status, output } = await login(home);
  assert.strictEqual(status, 0, output);
  assert.strictEqual((fs.statSync(npmrc).mode & 0o777).toString(8), '600', `${name}: only the owner may read the token`);
  assert.strictEqual(fs.readFileSync(npmrc, 'utf8'), `${before}//npm.ants.land/:_authToken=${token}\n`);
  assert.deepStrictEqual(fs.readdirSync(home).filter(file => file.startsWith('.npmrc.')), [], 'no temporary file is left');
  return { npmrc, home };
}

async function main() {
  process.umask(0o022);
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
  try {
    await check('new', () => {});
    await check('existing', npmrc => {
      fs.writeFileSync(npmrc, 'registry=http://127.0.0.1/\n//npm.ants.land/:_authToken=old\n', { mode: 0o644 });
      return 'registry=http://127.0.0.1/\n';
    });
    const linked = await check('linked', (npmrc, home) => {
      fs.writeFileSync(path.join(home, 'dotfile'), 'a=b\n', { mode: 0o644 });
      fs.symlinkSync('dotfile', npmrc);
      return 'a=b\n';
    });
    assert.ok(fs.lstatSync(linked.npmrc).isSymbolicLink(), 'a symlinked .npmrc stays a symlink');
    console.log('login token mode ok');
  } finally {
    server.close();
    fs.rmSync(root, { recursive: true, force: true });
  }
}

main().catch(error => {
  console.error(error);
  process.exitCode = 1;
});
