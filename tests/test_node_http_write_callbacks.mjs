import assert from 'node:assert';
import fs from 'node:fs';
import http from 'node:http';
import https from 'node:https';
import net from 'node:net';
import tls from 'node:tls';

const watchdog = setTimeout(() => {
  console.error('timed out');
  process.exit(1);
}, 20000);

const fixture = name => fs.readFileSync(new URL(`./fixtures/tls/${name}`, import.meta.url));
const ca = fixture('ca-cert.pem');
const secure = { key: fixture('server-key.pem'), cert: fixture('server-cert.pem') };

const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
const once = (emitter, event) => new Promise(resolve => emitter.once(event, resolve));
const listen = async server => {
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  return server.address().port;
};

const BIG = Buffer.alloc(24 * 1024 * 1024, 'x');

for (const protocol of ['http', 'https']) {
  const order = [];
  let synchronous = true;
  const handler = (req, res) => {
    res.write('small', () => order.push(synchronous ? 'sync' : 'small'));
    synchronous = false;
    res.write(BIG, () => order.push('big'));
    res.on('finish', () => order.push('finish'));
    res.end('tail', () => order.push('end'));
  };
  const server = protocol === 'https' ? https.createServer(secure, handler) : http.createServer(handler);
  const port = await listen(server);
  const socket = protocol === 'https' ? tls.connect({ port, host: '127.0.0.1', servername: 'localhost', ca }) : net.connect(port, '127.0.0.1');
  await once(socket, protocol === 'https' ? 'secureConnect' : 'connect');
  socket.pause();
  socket.write('GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n');
  await sleep(250);
  assert.ok(!order.includes('sync'), `${protocol}: the callback must not run inside write()`);
  assert.ok(!order.includes('big'), `${protocol}: nobody has read the data yet`);
  assert.ok(!order.includes('finish'), `${protocol}: the response is not finished`);

  let length = 0;
  socket.on('data', chunk => (length += chunk.length));
  socket.resume();
  await once(socket, 'close');
  await sleep(20);
  assert.ok(length > BIG.length);
  assert.deepStrictEqual(order.slice(0, 2), ['small', 'big']);
  assert.deepStrictEqual(order.slice(2).sort(), ['end', 'finish']);
  server.close();
}

{
  const failures = [];
  const server = http.createServer((req, res) => {
    res.on('error', () => {});
    res.write(BIG, error => failures.push(error));
  });
  const port = await listen(server);
  const socket = net.connect(port, '127.0.0.1');
  await once(socket, 'connect');
  socket.pause();
  socket.write('GET / HTTP/1.1\r\nHost: x\r\n\r\n');
  await sleep(100);
  assert.strictEqual(failures.length, 0);
  socket.destroy();
  for (let i = 0; i < 50 && failures.length === 0; i++) await sleep(20);
  assert.strictEqual(failures.length, 1);
  assert.ok(failures[0] instanceof Error, 'a write that never reached the client reports an error');
  server.close();
}

{
  let peer;
  const server = tls.createServer(secure, socket => {
    peer = socket;
    socket.pause();
    socket.on('error', () => {});
  });
  const port = await listen(server);
  const socket = tls.connect({ port, host: '127.0.0.1', servername: 'localhost', ca });
  await once(socket, 'secureConnect');
  assert.strictEqual(socket.write('a'), true);
  let drains = 0;
  let flushed = false;
  socket.on('drain', () => drains++);
  assert.strictEqual(socket.write(BIG, () => (flushed = true)), false);
  assert.strictEqual(socket.writableNeedDrain, true);
  await sleep(200);
  assert.strictEqual(drains, 0);
  assert.strictEqual(flushed, false);
  peer.on('data', () => {});
  peer.resume();
  await once(socket, 'drain');
  assert.strictEqual(flushed, true);
  assert.strictEqual(socket.writableNeedDrain, false);
  socket.destroy();
  server.close();
}

{
  const chunk = Buffer.alloc(256 * 1024, 'y');
  const total = 120;
  let stalled;
  let received = 0;
  const server = net.createServer(socket => {
    stalled = socket;
    socket.on('error', () => {});
    socket.once('data', () => socket.pause());
  });
  const port = await listen(server);

  let written = 0;
  let flushed = 0;
  let drains = 0;
  let finished = false;
  const req = http.request({ host: '127.0.0.1', port, method: 'POST' }, res => res.resume());
  req.on('error', () => {});
  const pump = () => {
    while (written < total) {
      written++;
      if (req.write(chunk, () => flushed++)) continue;
      req.once('drain', () => {
        drains++;
        pump();
      });
      return;
    }
    req.end(() => (finished = true));
  };
  pump();
  await sleep(400);
  assert.ok(written < total / 1.5, `an upload nobody reads must stop, ${written} of ${total} chunks were taken`);
  assert.ok(flushed <= written);
  assert.strictEqual(finished, false);

  let tail = '';
  stalled.on('data', data => {
    received += data.length;
    tail = (tail + data.toString('latin1')).slice(-5);
    if (tail === '0\r\n\r\n') stalled.end('HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n');
  });
  stalled.resume();
  await once(req, 'response');
  assert.ok(received >= chunk.length * (total - 1));
  assert.strictEqual(written, total);
  assert.strictEqual(flushed, total);
  assert.ok(drains > 0);
  assert.strictEqual(finished, true);

  let pulls = 0;
  const body = new ReadableStream({
    pull(controller) {
      if (pulls++ === total) controller.close();
      else controller.enqueue(new Uint8Array(chunk));
    }
  });
  received = 0;
  tail = '';
  stalled = null;
  const response = fetch(`http://127.0.0.1:${port}/`, { method: 'POST', body, duplex: 'half' });
  await sleep(400);
  assert.ok(pulls < total / 1.5, `fetch must not read ahead of a stalled server, it pulled ${pulls} chunks`);
  stalled.on('data', data => {
    tail = (tail + data.toString('latin1')).slice(-5);
    if (tail === '0\r\n\r\n') stalled.end('HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n');
  });
  stalled.resume();
  assert.strictEqual((await response).status, 200);
  assert.strictEqual(pulls, total + 1);
  server.close();
}

clearTimeout(watchdog);
console.log('ok');
process.exit(0);
