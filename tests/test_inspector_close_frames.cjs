const assert = require('node:assert/strict');
const { spawn } = require('node:child_process');
const net = require('node:net');

async function reservePort() {
  const server = net.createServer();
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();
  await new Promise(resolve => server.close(resolve));
  return port;
}

// An all-zero mask leaves the payload unchanged.
function frame(opcode, payload) {
  const header = payload.length < 126
    ? Buffer.from([0x80 | opcode, 0x80 | payload.length, 0, 0, 0, 0])
    : Buffer.from([0x80 | opcode, 0x80 | 126, payload.length >> 8, payload.length & 0xff, 0, 0, 0, 0]);
  return Buffer.concat([header, payload]);
}

const READ_SIZE = 65536;
const closeFrame = frame(8, Buffer.from([0x03, 0xe8]));

// The close frame ends exactly where the first 64 KiB read does, so the bytes
// after it arrive in a second read before the server's shutdown completes.
function closeThenMore() {
  const filler = [];
  let left = READ_SIZE - closeFrame.length;
  while (left > 0) {
    const size = Math.min(left, 32768);
    filler.push(frame(2, Buffer.alloc(size - 8)));
    left -= size;
  }
  return Buffer.concat([...filler, closeFrame, closeFrame]);
}

async function main() {
  const port = await reservePort();
  const child = spawn(process.execPath, [`--inspect=127.0.0.1:${port}`, '-e', 'setInterval(() => {}, 1000)'], {
    stdio: ['ignore', 'ignore', 'pipe'],
  });
  let stderr = '';
  child.stderr.on('data', chunk => (stderr += chunk));

  try {
    const targets = async () => (await fetch(`http://127.0.0.1:${port}/json/list`)).json();
    let list;
    const deadline = Date.now() + 3000;
    while (!list && Date.now() < deadline && child.exitCode === null) {
      try {
        list = await targets();
      } catch {
        await new Promise(resolve => setTimeout(resolve, 10));
      }
    }
    assert.ok(list, stderr);
    const { pathname } = new URL(list[0].webSocketDebuggerUrl);

    for (let i = 0; i < 4; i++) {
      await new Promise((resolve, reject) => {
        const socket = net.connect(port, '127.0.0.1', () => socket.write(
          `GET ${pathname} HTTP/1.1\r\nHost: 127.0.0.1:${port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n` +
          'Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n'
        ));
        const timer = setTimeout(() => reject(new Error('inspector kept the connection open')), 1000);
        socket.once('data', data => {
          assert.match(data.toString('latin1'), /^HTTP\/1\.1 101 /);
          // Block the debuggee so that everything below is waiting when it reads.
          const expression = 'const end = Date.now() + 60; while (Date.now() < end);';
          socket.write(frame(1, Buffer.from(JSON.stringify({ id: 1, method: 'Runtime.evaluate', params: { expression: `{${expression}}` } }))));
          setTimeout(() => socket.write(closeThenMore()), 20);
        });
        socket.on('error', () => {});
        socket.on('close', () => (clearTimeout(timer), resolve()));
      });
    }

    await new Promise(resolve => setTimeout(resolve, 20));
    assert.equal(child.exitCode, null, stderr);
    assert.equal(child.signalCode, null, stderr);
    assert.equal((await targets()).length, 1);
  } finally {
    child.kill();
  }
  console.log('inspector:close-frames:ok');
}

main().catch(error => {
  console.error(error);
  process.exit(1);
});
