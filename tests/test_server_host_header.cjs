const assert = require('node:assert/strict');
const net = require('node:net');
const os = require('node:os');
const path = require('node:path');

const seen = [];
const fetch = request => {
  seen.push(request.url);
  return new Response(request.url);
};

function exchange(address, ...chunks) {
  return new Promise((resolve, reject) => {
    const socket = net.createConnection(address, () => chunks.forEach(chunk => socket.write(chunk)));
    let data = '';
    const timer = setTimeout(() => reject(new Error(`no response to ${JSON.stringify(chunks[0])}`)), 2000);
    socket.on('data', chunk => { data += chunk; });
    socket.on('error', () => {});
    socket.on('close', () => {
      clearTimeout(timer);
      const [head, ...body] = data.split('\r\n\r\n');
      resolve({ status: Number(head.split(' ')[1]), body: body.join('\r\n\r\n') });
    });
  });
}

const get = (hosts, { target = '/public?q=1', version = '1.1' } = {}) =>
  `GET ${target} HTTP/${version}\r\n${hosts.map(host => `Host: ${host}\r\n`).join('')}Connection: close\r\n\r\n`;

async function main() {
  const server = Ant.serve({ hostname: '127.0.0.1', port: 0, fetch });
  const address = { host: '127.0.0.1', port: server.port };

  const accepted = {
    'example.test': 'http://example.test/public?q=1',
    'example.test:8080': 'http://example.test:8080/public?q=1',
    'example.test:': 'http://example.test/public?q=1',
    'example.test \t': 'http://example.test/public?q=1',
    'EXAMPLE.test': 'http://example.test/public?q=1',
    'under_score.test': 'http://under_score.test/public?q=1',
    '127.0.0.1:81': 'http://127.0.0.1:81/public?q=1',
    '[::1]': 'http://[::1]/public?q=1',
    '[::1]:8080': 'http://[::1]:8080/public?q=1',
    '': `http://127.0.0.1:${server.port}/public?q=1`,
  };
  for (const [host, url] of Object.entries(accepted))
    assert.deepEqual(await exchange(address, get([host])), { status: 200, body: url }, `Host: ${host}`);

  const rejected = [
    ['example.test/admin?'],
    ['example.test/admin#'],
    ['example.test/'],
    ['example.test?x'],
    ['example.test#x'],
    ['example.test\\admin'],
    ['user@example.test'],
    ['example.test:80/admin'],
    ['example.test:8x'],
    ['example.test:65536'],
    [':8080'],
    ['a.test b.test'],
    ['a.test, b.test'],
    ['ex%ample.test'],
    ['<example>'],
    ['::1'],
    ['[::1'],
    ['[::1]x'],
    ['[::1%25lo]'],
    ['[example.test]'],
    ['example.test', 'example.test'],
    ['example.test', 'other.test'],
    [],
  ];

  seen.length = 0;
  for (const hosts of rejected)
    assert.equal((await exchange(address, get(hosts))).status, 400, `Host: ${JSON.stringify(hosts)}`);

  assert.equal((await exchange(address, get([], { target: 'http://example.test/' }))).status, 400);
  assert.equal((await exchange(address, get(['a/b'], { target: 'http://example.test/' }))).status, 400);
  assert.equal((await exchange(address, get(['a/b'], { version: '1.0' }))).status, 400);

  // Nothing after a rejected request reaches the handler.
  const following = await exchange(address, get(['a/b'], { version: '1.0', target: '/' }), 'x'.repeat(70000));
  assert.deepEqual(following, { status: 400, body: 'Bad Request' });
  const pipelined = 'GET / HTTP/1.1\r\nHost: a/b\r\n\r\nGET /two HTTP/1.1\r\nHost: a\r\n\r\n';
  assert.deepEqual(await exchange(address, pipelined), { status: 400, body: 'Bad Request' });
  assert.deepEqual(seen, []);

  assert.deepEqual(await exchange(address, get([], { version: '1.0' })), {
    status: 200, body: `http://127.0.0.1:${server.port}/public?q=1`,
  });
  await server.stop(true);

  if (process.platform !== 'win32') {
    const unix = path.join(os.tmpdir(), `ant-host-${process.pid}.sock`);
    const unixServer = Ant.serve({ unix, fetch });
    assert.deepEqual(await exchange({ path: unix }, get(['localhost'])), { status: 200, body: 'http://localhost/public?q=1' });
    assert.equal((await exchange({ path: unix }, get(['']))).status, 200);
    assert.equal((await exchange({ path: unix }, get([]))).status, 400);
    await unixServer.stop(true);
  }

  console.log('server:host-header:ok');
}

main().catch(error => {
  console.error(error);
  process.exit(1);
});
