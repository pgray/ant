import assert from 'node:assert';
import fs from 'node:fs';
import http from 'node:http';
import https from 'node:https';
import net from 'node:net';
import tls from 'node:tls';
import { Readable, pipeline } from 'node:stream';

const watchdog = setTimeout(() => {
  console.error('timed out');
  process.exit(1);
}, 15000);

const CHUNK = Buffer.alloc(64 * 1024, 'x');
const CHUNKS = 800;

const fixture = name => fs.readFileSync(new URL(`./fixtures/tls/${name}`, import.meta.url));
const ca = fixture('ca-cert.pem');
const secure = { key: fixture('server-key.pem'), cert: fixture('server-cert.pem') };

const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
const once = (emitter, event) => new Promise(resolve => emitter.once(event, resolve));

async function settled(read) {
  for (let last = -1; last !== read() || last === 0; ) {
    last = read();
    await sleep(100);
  }
  return read();
}

function drainEvents(res, stats) {
  let sent = 0;
  const pump = () => {
    while (sent < CHUNKS) {
      sent++;
      stats.produced++;
      if (res.write(CHUNK)) continue;
      assert.strictEqual(res.writableNeedDrain, true);
      res.once('drain', () => {
        stats.drains++;
        assert.strictEqual(res.writableNeedDrain, false);
        pump();
      });
      return;
    }
    res.end();
  };
  pump();
}

function source(stats) {
  let sent = 0;
  return new Readable({
    read() {
      if (sent++ === CHUNKS) return void this.push(null);
      stats.produced++;
      this.push(CHUNK);
    }
  });
}

const senders = {
  drain: drainEvents,
  pipe: (res, stats) => source(stats).pipe(res),
  pipeline: (res, stats) => pipeline(source(stats), res, () => {})
};

async function stalledClient(name, protocol) {
  const stats = { produced: 0, drains: 0 };
  const handler = (req, res) => {
    res.setHeader('Content-Length', CHUNK.length * CHUNKS);
    senders[name](res, stats);
  };
  const server = protocol === 'https' ? https.createServer(secure, handler) : http.createServer(handler);
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');

  const { port } = server.address();
  const connect = () =>
    protocol === 'https' ? tls.connect({ host: '127.0.0.1', servername: 'localhost', port, ca }) : net.connect(port, '127.0.0.1');
  const socket = connect();
  await once(socket, protocol === 'https' ? 'secureConnect' : 'connect');
  socket.pause();
  socket.write('GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n');

  const produced = await settled(() => stats.produced);
  assert(produced < CHUNKS / 2, `${protocol} ${name}: produced ${produced} of ${CHUNKS} chunks for a client that reads nothing`);

  let received = 0;
  socket.on('data', chunk => (received += chunk.length));
  const closed = once(socket, 'close');
  socket.resume();
  await closed;

  assert.strictEqual(stats.produced, CHUNKS);
  assert(received > CHUNK.length * CHUNKS, `${protocol} ${name}: received ${received} bytes`);
  if (name === 'drain') assert(stats.drains > 0);
  server.close();
}

async function smallWritesAreAccepted() {
  const accepted = [];
  let drained = false;
  const server = http.createServer((req, res) => {
    res.on('drain', () => (drained = true));
    accepted.push(res.write('a'), res.write('b'), res.writableNeedDrain);
    res.end('c');
  });
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  const response = await fetch(`http://127.0.0.1:${server.address().port}`);
  assert.strictEqual(await response.text(), 'abc');
  assert.strictEqual(accepted.join(), 'true,true,false');
  assert.strictEqual(drained, false);
  server.close();
}

for (const name of Object.keys(senders)) await stalledClient(name, 'http');
await stalledClient('drain', 'https');
await stalledClient('pipe', 'https');
await smallWritesAreAccepted();

clearTimeout(watchdog);
console.log('node:http server backpressure test passed');
