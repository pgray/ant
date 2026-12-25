import assert from 'node:assert';
import http from 'node:http';
import net from 'node:net';
import zlib from 'node:zlib';
import { spawn } from 'node:child_process';
import { randomBytes } from 'node:crypto';

const CHUNK = Buffer.alloc(64 * 1024, 'x');
const CHUNKS = 640;
const TOTAL = CHUNK.length * CHUNKS;

if (process.argv[2] === 'unread') {
  const response = await fetch(process.argv[3]);
  console.log(response.status);
} else await main();

async function main() {
  const watchdog = setTimeout(() => {
    console.error('timed out');
    process.exit(1);
  }, 20000);

  const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
  const once = (emitter, event) => new Promise(resolve => emitter.once(event, resolve));

  // an incompressible body, so that the encoded size is the decoded size
  const noise = randomBytes(TOTAL);
  const compressed = zlib.gzipSync(noise, { level: 1 });

  const heads = {
    '/sized': [`Content-Length: ${TOTAL}`, 0],
    '/endless': ['Connection: close', Infinity],
    '/gzip': [`Content-Encoding: gzip\r\nContent-Length: ${compressed.length}`, 0]
  };

  let sent = 0;
  let connection = null;
  const server = net.createServer(socket => {
    connection = socket;
    socket.on('error', () => {});
    socket.on('data', data => {
      const path = String(data).split(' ')[1];
      const [head, extra] = heads[path];
      const body = path === '/gzip' ? compressed : null;
      const length = body ? body.length : TOTAL + extra;

      let offset = 0;
      sent = 0;
      socket.write(`HTTP/1.1 200 OK\r\n${head}\r\n\r\n`);
      const pump = () => {
        while (offset < length && !socket.destroyed) {
          const chunk = body ? body.subarray(offset, offset + CHUNK.length) : CHUNK;
          offset += chunk.length;
          sent = offset;
          if (!socket.write(chunk)) return void socket.once('drain', pump);
        }
      };
      pump();
    });
  });
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  const origin = `http://127.0.0.1:${server.address().port}`;

  async function stalled(path) {
    const response = await fetch(origin + path);
    for (let last = -1; last !== sent || last === 0; ) {
      last = sent;
      await sleep(100);
    }
    assert(sent < TOTAL / 2, `${path}: ${sent} of ${TOTAL} bytes were taken for an unread body`);
    return response;
  }

  const count = async body => {
    let length = 0;
    for await (const chunk of body) length += chunk.length;
    return length;
  };

  assert.strictEqual((await (await stalled('/sized')).arrayBuffer()).byteLength, TOTAL);
  assert.strictEqual((await (await stalled('/sized')).text()).length, TOTAL);
  assert.strictEqual(await count((await stalled('/sized')).body), TOTAL);
  assert(Buffer.from(await (await stalled('/gzip')).arrayBuffer()).equals(noise), 'gzip body must survive a pause');

  // the connection is still usable after a paused body was read
  const reused = connection;
  await (await stalled('/sized')).arrayBuffer();
  assert.strictEqual(connection, reused);

  {
    const response = await stalled('/sized');
    const clone = response.clone();
    const [a, b] = await Promise.all([response.arrayBuffer(), count(clone.body)]);
    assert.strictEqual(a.byteLength, TOTAL);
    assert.strictEqual(b, TOTAL);
  }

  {
    const response = await stalled('/sized');
    const [a, b] = response.body.tee();
    b.cancel();
    assert.strictEqual(await count(a), TOTAL);
  }

  {
    const response = await stalled('/endless');
    const closed = once(connection, 'close');
    await response.body.cancel();
    await closed;
  }

  {
    const controller = new AbortController();
    const response = await fetch(`${origin}/endless`, { signal: controller.signal });
    await sleep(100);
    const closed = once(connection, 'close');
    controller.abort();
    let error = null;
    await response.text().catch(reason => (error = reason));
    assert.strictEqual(error?.name, 'AbortError');
    await closed;
  }

  // a node:http response is a consumer like any other
  {
    const response = await new Promise((resolve, reject) => http.get(`${origin}/sized`, resolve).on('error', reject));
    await sleep(200);
    assert(sent < TOTAL / 2, `node:http took ${sent} of ${TOTAL} unread bytes`);
    assert.strictEqual(await count(response), TOTAL);
  }

  // an unreachable body can never be read again: its connection is released
  {
    await (async () => void (await stalled('/endless')))();
    let closed = false;
    connection.once('close', () => (closed = true));
    for (let i = 0; i < 400 && !closed; i++) {
      const garbage = [];
      for (let j = 0; j < 20000; j++) garbage.push({ j });
      await sleep(1);
    }
    assert(closed, 'the connection of a collected response must be closed');
  }

  // an unread body does not keep the process alive
  {
    const child = spawn(process.execPath, [process.argv[1], 'unread', `${origin}/endless`], { stdio: ['ignore', 'pipe', 'inherit'] });
    let output = '';
    child.stdout.on('data', chunk => (output += chunk));
    assert.strictEqual(await once(child, 'close'), 0);
    assert.strictEqual(output.trim(), '200');
  }

  server.close();
  clearTimeout(watchdog);
  console.log('fetch body backpressure test passed');
}
