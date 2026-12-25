import assert from 'node:assert';
import fs from 'node:fs';
import tls from 'node:tls';

const watchdog = setTimeout(() => {
  console.error('timed out');
  process.exit(1);
}, 15000);

const fixture = name => fs.readFileSync(new URL(`./fixtures/tls/${name}`, import.meta.url));
const ca = fixture('ca-cert.pem');
const cert = fixture('server-cert.pem');

let received = '';
const server = tls.createServer({ key: fixture('server-key.pem'), cert }, socket => {
  socket.on('error', () => {});
  socket.on('data', chunk => {
    received += chunk;
    socket.end('reply');
  });
});
server.on('tlsClientError', () => {});
await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
const { port } = server.address();

async function connect(options) {
  received = '';
  const result = { calls: [], events: [], data: '' };
  const { checkServerIdentity } = options;
  if (checkServerIdentity) {
    options = {
      ...options,
      checkServerIdentity(host, peer) {
        result.calls.push([host, peer]);
        return checkServerIdentity(host, peer);
      }
    };
  }

  const socket = tls.connect({ host: '127.0.0.1', port, ...options });
  socket.write('secret');
  socket.on('secureConnect', () => {
    result.events.push('secureConnect');
    result.authorized = socket.authorized;
    result.authorizationError = socket.authorizationError;
    result.peer = socket.getPeerCertificate();
  });
  socket.on('data', chunk => (result.data += chunk));
  socket.on('error', error => {
    result.events.push('error');
    result.error = error;
  });
  await new Promise(resolve => socket.on('close', resolve));
  await new Promise(resolve => setTimeout(resolve, 20));
  result.received = received;
  return result;
}

const pinError = Object.assign(new Error('pin mismatch'), { code: 'PIN' });

{
  const result = await connect({ ca, servername: 'localhost', checkServerIdentity: () => pinError });
  assert.strictEqual(result.calls.length, 1, 'checkServerIdentity must be called');
  assert.strictEqual(result.error, pinError);
  assert.deepStrictEqual(result.events, ['error']);
  assert.strictEqual(result.received, '', 'no application data may be sent');

  const [host, peer] = result.calls[0];
  assert.strictEqual(host, 'localhost');
  assert.strictEqual(peer.subject.CN, 'localhost');
  assert.strictEqual(peer.issuer.CN, 'Ant Test CA');
  assert.strictEqual(peer.subjectaltname, 'DNS:localhost, IP Address:127.0.0.1, IP Address:0:0:0:0:0:0:0:1');
  assert.match(peer.fingerprint256, /^([0-9A-F]{2}:){31}[0-9A-F]{2}$/);
  const der = Buffer.from(String(cert).replace(/-----[^-]+-----|\s/g, ''), 'base64');
  assert.ok(der.equals(peer.raw));
  assert.strictEqual(tls.checkServerIdentity('localhost', peer), undefined);
  assert.strictEqual(tls.checkServerIdentity('evil.test', peer).code, 'ERR_TLS_CERT_ALTNAME_INVALID');
}

{
  const result = await connect({ ca, servername: 'other.test', checkServerIdentity: () => undefined });
  assert.deepStrictEqual(result.events, ['secureConnect'], 'the callback replaces the default check');
  assert.strictEqual(result.calls[0][0], 'other.test');
  assert.strictEqual(result.authorized, true);
  assert.strictEqual(result.authorizationError, null);
  assert.strictEqual(result.peer.subject.CN, 'localhost');
  assert.strictEqual(result.data, 'reply');
}

{
  const result = await connect({ ca, checkServerIdentity: () => undefined });
  assert.strictEqual(result.calls[0][0], '127.0.0.1', 'without servername the host is checked');
}

{
  const result = await connect({ ca, servername: 'localhost', rejectUnauthorized: false, checkServerIdentity: () => pinError });
  assert.deepStrictEqual(result.events, ['secureConnect']);
  assert.strictEqual(result.authorized, false);
  assert.strictEqual(result.authorizationError, 'PIN');
  assert.strictEqual(result.data, 'reply');
}

{
  const result = await connect({ ca, servername: 'other.test' });
  assert.deepStrictEqual(result.events, ['error']);
  assert.strictEqual(result.received, '');
}

{
  const result = await connect({ ca, servername: 'other.test', rejectUnauthorized: false });
  assert.deepStrictEqual(result.events, ['secureConnect']);
  assert.strictEqual(result.authorized, false);
  assert.strictEqual(result.authorizationError, 'ERR_TLS_CERT_ALTNAME_INVALID');
}

for (const options of [{}, { ca: fixture('alt-ca-cert.pem') }]) {
  const strict = await connect({ ...options, servername: 'localhost', checkServerIdentity: () => undefined });
  assert.deepStrictEqual(strict.events, ['error'], 'an untrusted chain is refused whatever the callback says');
  assert.strictEqual(strict.calls.length, 0);
  assert.strictEqual(strict.received, '');

  const lax = await connect({ ...options, servername: 'localhost', rejectUnauthorized: false });
  assert.deepStrictEqual(lax.events, ['secureConnect']);
  assert.strictEqual(lax.authorized, false);
  assert.ok(lax.authorizationError);
  assert.strictEqual(lax.data, 'reply');
}

server.close();
clearTimeout(watchdog);
console.log('ok');
process.exit(0);
