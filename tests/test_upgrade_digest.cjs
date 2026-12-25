const assert = require('node:assert');
const { spawn } = require('node:child_process');
const { createHash } = require('node:crypto');
const fs = require('node:fs');
const http = require('node:http');
const os = require('node:os');
const path = require('node:path');

const windows = process.platform === 'win32';
const root = fs.mkdtempSync(path.join(os.tmpdir(), 'ant-upgrade-digest-'));
const home = path.join(root, 'home');
const bin = windows ? path.join(home, '.ant', 'bin') : path.join(home, '.local', 'bin');
const installed = path.join(bin, windows ? 'ant.exe' : 'ant');
const targets = ['darwin-aarch64', 'darwin-x64', 'linux-aarch64', 'linux-aarch64-musl', 'linux-x64', 'linux-x64-musl', 'windows-x64'];

const sha256 = data => 'sha256:' + createHash('sha256').update(data).digest('hex');
const release = Buffer.from('the released build');
const tampered = Buffer.from('a tampered build!!');
assert.strictEqual(release.length, tampered.length);

const entry = (target, extra) => ({ target, version: '999.0.fixture.0', artifact: { size_in_bytes: release.length }, ...extra });
const asset = (target, digest, url) => ({ name: 'ant-' + target + (target.startsWith('windows-') ? '.exe' : ''), digest, browser_download_url: url });

let served;
let requests;
const server = http.createServer((req, res) => {
  requests.push(req.url);
  const send = (status, body) => {
    res.writeHead(status, { 'content-length': Buffer.byteLength(body), connection: 'close' });
    res.end(body);
  };
  const base = `http://${req.headers.host}`;
  switch (req.url) {
    case '/manifest':
    case '/manifest?channel=canary':
      return send(200, JSON.stringify({ ant: targets.map(target => entry(target, { download_url: `${base}/ant`, digest: served.manifest })) }));
    case '/api/tags/v999.0.fixture.0':
      if (!req.headers['user-agent']) return send(403, 'the GitHub API requires a user agent');
      if (served.api === undefined) return send(404, '{"message":"Not Found"}');
      return send(200, JSON.stringify({
        assets: [{ name: 'ant-sandbox-x64.img', digest: sha256('other') }, ...targets.map(target => asset(target, served.api, `${base}/release-asset`))],
      }));
    case '/ant':
      return send(200, served.rebuilt ?? served.body);
    case '/release-asset':
      return send(200, served.body);
    default:
      return send(404, 'missing');
  }
});

function upgrade(args) {
  const base = `http://127.0.0.1:${server.address().port}`;
  return new Promise((resolve, reject) => {
    const child = spawn(process.execPath, ['--no-color', 'upgrade', ...args], {
      env: {
        ...process.env,
        HOME: home,
        USERPROFILE: home,
        XDG_CACHE_HOME: path.join(root, 'cache'),
        ANT_NO_VERSION_CHECK: '1',
        ANT_MANIFEST_URL: `${base}/manifest`,
        ANT_RELEASE_MIRROR_URL: '',
        ANT_RELEASE_API_URL: `${base}/api`,
      },
      stdio: ['ignore', 'pipe', 'pipe'],
    });
    let output = '';
    child.stdout.on('data', chunk => { output += chunk; });
    child.stderr.on('data', chunk => { output += chunk; });
    child.once('error', reject);
    const timer = setTimeout(() => child.kill('SIGKILL'), 10000);
    child.once('exit', status => {
      clearTimeout(timer);
      resolve({ status, output });
    });
  });
}

async function check(label, source, accepted, pattern, args = ['--stable']) {
  served = { body: release, ...source };
  requests = [];
  fs.writeFileSync(installed, 'the old build', { mode: 0o755 });
  const { status, output } = await upgrade(args);
  assert.strictEqual(status, accepted ? 0 : 1, `${label}: ${output}`);
  assert.match(output, pattern, label);
  assert.strictEqual(fs.readFileSync(installed, 'utf8'), accepted ? String(served.body) : 'the old build', label);
  assert.deepStrictEqual(fs.readdirSync(bin), [path.basename(installed)], `${label}: leftover files`);
  return { output, requests };
}

async function main() {
  fs.mkdirSync(bin, { recursive: true });
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
  try {
    const good = sha256(release);
    const manifest = await check('manifest digest', { manifest: good, api: sha256('unused') }, true, /Upgraded successfully/);
    assert.deepStrictEqual(manifest.requests, ['/manifest', '/ant']);
    assert.doesNotMatch(manifest.output, /checksum/);
    await check('manifest digest mismatch', { manifest: good, body: tampered }, false, /checksum mismatch/);

    const api = await check('release digest', { api: good }, true, /Upgraded successfully/);
    assert.deepStrictEqual(api.requests, ['/manifest', '/api/tags/v999.0.fixture.0', '/release-asset']);
    assert.doesNotMatch(api.output, /checksum/);
    await check('manifest serves another build', { api: good, rebuilt: tampered }, true, /Upgraded successfully/);
    await check('upper-case digest', { api: 'sha256:' + good.slice(7).toUpperCase() }, true, /Upgraded successfully/);
    await check('release digest mismatch', { api: good, body: tampered }, false, /checksum mismatch/);

    for (const digest of ['sha512:00', 'sha256:00', 'sha256:' + 'z'.repeat(64), 7])
      await check(`unsupported digest ${digest}`, { manifest: digest }, false, /unsupported digest/);
    await check('unsupported release digest', { api: 'md5:00' }, false, /unsupported digest/);

    await check('old release', { api: null }, true, /no checksum is published/);
    await check('unknown release', {}, true, /no checksum is published/);
    const canary = await check('canary', { api: sha256('stable') }, true, /no checksum is published/, ['--canary']);
    assert.deepStrictEqual(canary.requests, ['/manifest?channel=canary', '/ant']);

    console.log('upgrade digest ok');
  } finally {
    server.close();
    fs.rmSync(root, { recursive: true, force: true });
  }
}

main().catch(error => {
  console.error(error);
  process.exitCode = 1;
});
