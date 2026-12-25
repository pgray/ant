const assert = require('node:assert');
const crypto = require('node:crypto');
const net = require('node:net');

const watchdog = setTimeout(() => process.exit(2), 15000);
const PINGS = 40000;
const GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11';

const server = Ant.serve({
  hostname: '127.0.0.1',
  port: 0,
  fetch: (request, ctx) => ctx.upgradeWebSocket(request).response
});

function pingFrames(count, masked) {
  const size = masked ? 131 : 127;
  const frames = Buffer.alloc(count * size);
  for (let i = 0; i < count; i++) {
    frames[i * size] = 0x89;
    frames[i * size + 1] = (masked ? 0x80 : 0) | 125;
    frames.writeUInt32BE(i, (i + 1) * size - 4);
  }
  return frames;
}

function pongReader(masked) {
  let buffer = Buffer.alloc(0);
  const seen = [];
  return {
    seen,
    push(chunk) {
      buffer = Buffer.concat([buffer, chunk]);
      const size = masked ? 131 : 127;
      let offset = 0;
      for (; buffer.length - offset >= size; offset += size) {
        assert.equal(buffer[offset], 0x8a);
        let value = buffer.readUInt32BE(offset + size - 4);
        // the payload starts after a 2 byte header and the mask, its last word is masked from byte 1
        if (masked) {
          const mask = buffer.subarray(offset + 2, offset + 6);
          value = (value ^ (((mask[1] << 24) | (mask[2] << 16) | (mask[3] << 8) | mask[0]) >>> 0)) >>> 0;
        }
        seen.push(value);
      }
      buffer = buffer.subarray(offset);
    }
  };
}

const until = async condition => {
  for (let i = 0; i < 400 && !condition(); i++) await new Promise(resolve => setTimeout(resolve, 10));
};

async function flood(socket, masked) {
  const reader = pongReader(!masked);
  socket.on('data', chunk => reader.push(chunk));

  for (let i = 0; i < 5; i++) {
    socket.write(pingFrames(i + 1, masked).subarray(-(masked ? 131 : 127)));
    await until(() => reader.seen.length > i);
  }
  assert.deepEqual(reader.seen, [0, 1, 2, 3, 4], 'every ping of a peer that waits is answered');

  reader.seen.length = 0;
  socket.pause();
  socket.write(pingFrames(PINGS, masked));
  await new Promise(resolve => setTimeout(resolve, 300));
  socket.resume();
  await until(() => reader.seen.at(-1) === PINGS - 1);

  assert.equal(reader.seen.at(-1), PINGS - 1, 'the latest ping is answered');
  assert.ok(reader.seen.length < PINGS / 2, `${reader.seen.length} pongs were kept for ${PINGS} pings`);
  assert.deepEqual(reader.seen, [...reader.seen].sort((a, b) => a - b));
}

function rawClient() {
  return new Promise(resolve => {
    const socket = net.connect(server.port, '127.0.0.1', () =>
      socket.write(
        'GET / HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n' +
          'Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n'
      )
    );
    socket.once('data', () => resolve(socket));
  });
}

(async () => {
  const client = await rawClient();
  await flood(client, true);
  client.destroy();

  const origin = net.createServer();
  await new Promise(resolve => origin.listen(0, '127.0.0.1', resolve));
  const accepted = new Promise(resolve => origin.on('connection', socket => {
    socket.once('data', head => {
      const key = /sec-websocket-key: (.*)\r\n/i.exec(String(head))[1];
      const accept = crypto.createHash('sha1').update(key + GUID).digest('base64');
      socket.write(`HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ${accept}\r\n\r\n`);
      resolve(socket);
    });
  }));
  const ws = new WebSocket(`ws://127.0.0.1:${origin.address().port}/`);
  const opened = new Promise(resolve => (ws.onopen = resolve));
  const socket = await accepted;
  await opened;
  await flood(socket, false);

  console.log('ok');
  clearTimeout(watchdog);
  process.exit(0);
})().catch(error => {
  console.error(error);
  process.exit(1);
});
