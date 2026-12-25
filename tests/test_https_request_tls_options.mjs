import assert from 'node:assert';
import fs from 'node:fs';
import https from 'node:https';
import tls from 'node:tls';

const watchdog = setTimeout(() => {
  console.error('timed out');
  process.exit(1);
}, 15000);

const fixture = name => fs.readFileSync(new URL(`./fixtures/tls/${name}`, import.meta.url));
const ca = fixture('ca-cert.pem');

let requests = 0;
const names = [];
const secure = tls.createSecureContext({ key: fixture('server-key.pem'), cert: fixture('server-cert.pem') });
const server = https.createServer(
  {
    key: fixture('server-key.pem'),
    cert: fixture('server-cert.pem'),
    SNICallback(name, callback) {
      names.push(name);
      callback(null, secure);
    }
  },
  (req, res) => {
    requests++;
    let body = '';
    req.on('data', chunk => (body += chunk));
    req.on('end', () => res.end(`${req.method} ${req.url} ${body}`));
  }
);
server.on('tlsClientError', () => {});
server.on('upgrade', (req, socket) => {
  requests++;
  socket.end('HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: test\r\n\r\n');
});
await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
const { port } = server.address();

function request(options, body) {
  requests = 0;
  names.length = 0;
  return new Promise(resolve => {
    const req = https.request({ host: '127.0.0.1', port, path: '/x', ...options }, res => {
      let text = '';
      res.on('data', chunk => (text += chunk));
      res.on('end', () => resolve({ text, requests, names: [...names] }));
    });
    req.on('upgrade', (res, socket) => {
      socket.destroy();
      resolve({ upgraded: true, requests });
    });
    req.on('error', error => setTimeout(() => resolve({ error, requests }), 20));
    req.end(body);
  });
}

const pinError = new Error('pin mismatch');
const pinned = calls => (host, cert) => {
  calls.push([host, cert.subject.CN, typeof cert.fingerprint256]);
  return pinError;
};

{
  const { error } = await request({});
  assert.ok(error, 'an unknown CA is refused');
  assert.strictEqual((await request({ ca })).text, 'GET /x ');
  assert.ok((await request({})).error, 'a trusted connection of another request is not reused');
}

for (const where of ['request', 'agent', 'upgrade']) {
  const calls = [];
  const options = { ca, checkServerIdentity: pinned(calls) };
  const result = await request(
    where === 'agent' ? { agent: new https.Agent(options) }
    : where === 'upgrade' ? { ...options, headers: { Connection: 'Upgrade', Upgrade: 'test' } }
    : { ...options, method: 'POST' },
    where === 'request' ? 'secret' : undefined
  );
  assert.deepStrictEqual(calls, [['127.0.0.1', 'localhost', 'string']], where);
  assert.strictEqual(result.error, pinError, where);
  assert.strictEqual(result.requests, 0, `${where}: the request must not be sent`);
}

{
  const accepted = await request({ ca, servername: 'other.test', checkServerIdentity: () => undefined, method: 'POST' }, 'body');
  assert.strictEqual(accepted.text, 'POST /x body');
  assert.deepStrictEqual(accepted.names, ['other.test']);

  assert.ok((await request({ ca, servername: 'other.test' })).error, 'servername is the name that is checked');
  assert.strictEqual((await request({ ca, servername: 'localhost' })).text, 'GET /x ');
  assert.strictEqual((await request({ rejectUnauthorized: false })).text, 'GET /x ');
  assert.strictEqual((await request({ agent: new https.Agent({ rejectUnauthorized: false }) })).text, 'GET /x ');
  assert.ok((await request({ ca: fixture('alt-ca-cert.pem'), checkServerIdentity: () => undefined })).error);
}

{
  // Node trusts nobody, Ant refuses the option: neither may fall back to the default CAs
  const attempt = async connect => {
    try {
      return await connect();
    } catch (error) {
      return { error };
    }
  };
  assert.ok((await attempt(() => request({ ca: [] }))).error);
  assert.ok((await attempt(() => new Promise(resolve => {
    tls.connect({ host: '127.0.0.1', port, ca: [] }, () => resolve({})).on('error', error => resolve({ error }));
  }))).error);
}

{
  const agent = new https.Agent({ ca });
  assert.strictEqual((await request({ agent })).text, 'GET /x ');
  assert.strictEqual((await request({ agent })).text, 'GET /x ');
}

{
  const server6 = https.createServer({ key: fixture('server-key.pem'), cert: fixture('server-cert.pem') }, (req, res) => res.end('ok'));
  const listening = await new Promise(resolve => {
    server6.on('error', () => resolve(false));
    try {
      server6.listen(0, '::1', () => resolve(true));
    } catch {
      resolve(false);
    }
  });
  if (listening) {
    const hosts = [];
    const checkServerIdentity = (host, cert) => {
      hosts.push(host);
      return tls.checkServerIdentity(host, cert);
    };
    const result = await request({ host: '::1', port: server6.address().port, ca, checkServerIdentity });
    assert.strictEqual(result.text, 'ok');
    assert.deepStrictEqual(hosts, ['::1'], 'an IPv6 address has no brackets');
    server6.close();
  } else console.log('no IPv6 here, skipped its case');
}

server.close();
clearTimeout(watchdog);
console.log('ok');
process.exit(0);
