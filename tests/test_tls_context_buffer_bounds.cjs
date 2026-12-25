const assert = require('node:assert');
const fs = require('node:fs');
const path = require('node:path');
const tls = require('node:tls');

const file = (name) => path.join(__dirname, 'fixtures/tls', name);
const key = fs.readFileSync(file('server-key.pem'));
const cert = fs.readFileSync(file('server-cert.pem'));
const ca = fs.readFileSync(file('ca-cert.pem'));

// A view that stops short of the path stored behind it: nothing past its end may be read.
const view = (name, length) => Buffer.from(`${file(name)}\0`).subarray(0, length);
const inside = (pem) => Buffer.concat([Buffer.from('xx'), pem, Buffer.from('trailing')]).subarray(2, 2 + pem.length);

for (const length of [0, 1]) {
  assert.throws(() => tls.createSecureContext({ key: view('server-key.pem', length), cert }));
  assert.throws(() => tls.createSecureContext({ key, cert: view('server-cert.pem', length) }));
}
assert.throws(() => tls.createSecureContext({ ca: view('ca-cert.pem', 1) }));

tls.createSecureContext({ key, cert, ca });
tls.createSecureContext({ key: inside(key), cert: inside(cert), ca: inside(ca) });
tls.createSecureContext({ key: key.toString(), cert: cert.toString(), ca: ca.toString() });
assert.deepStrictEqual(key, fs.readFileSync(file('server-key.pem')));

console.log('tls:context:buffer-bounds:ok');
