const assert = require('node:assert/strict');
const net = require('node:net');

const HANDSHAKE =
  'GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n' +
  'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n';

// An all-zero mask leaves the payload unchanged.
function frame(opcode, payload = '') {
  payload = Buffer.from(payload);
  return Buffer.concat([Buffer.from([0x80 | opcode, 0x80 | payload.length, 0, 0, 0, 0]), payload]);
}

let onMessage;

const members = new Set();

const server = Ant.serve({
  hostname: '127.0.0.1',
  port: 0,
  fetch(request, ctx) {
    const { socket, response } = ctx.upgradeWebSocket(request);
    socket.onopen = () => members.add(socket);
    socket.onclose = () => members.delete(socket);
    socket.onmessage = event => onMessage(socket, event);
    return response;
  },
});

function connect() {
  return new Promise((resolve, reject) => {
    const socket = net.createConnection({ host: '127.0.0.1', port: server.port });
    const client = {
      socket,
      received: Buffer.alloc(0),
      closed: new Promise(done => socket.on('close', done)),
    };

    let upgraded = false;
    socket.on('error', () => {});
    socket.on('close', () => reject(new Error('closed before the upgrade')));
    socket.on('data', data => {
      client.received = Buffer.concat([client.received, data]);
      const end = client.received.indexOf('\r\n\r\n');
      if (upgraded || end < 0) return;
      upgraded = true;
      client.received = client.received.subarray(end + 4);
      resolve(client);
    });
    socket.write(HANDSHAKE);
  });
}

async function main() {
  const watchdog = setTimeout(() => {
    console.error('timed out');
    process.exit(1);
  }, 4000);

  // Control replies after the server has already shut the connection down.
  onMessage = socket => socket.close(1008, 'nope');
  const closeFrame = Buffer.concat([Buffer.from([0x88, 6, 0x03, 0xf0]), Buffer.from('nope')]);
  for (const trailing of [frame(9), frame(9, 'ping'), frame(8, [0x03, 0xe8])]) {
    const client = await connect();
    client.socket.write(Buffer.concat([frame(1, 'a'), trailing]));
    await client.closed;
    assert.deepEqual(client.received, closeFrame);
  }

  // A broadcast that reaches peers whose disconnect was read in the same turn.
  onMessage = (_, event) => {
    for (const socket of members) {
      try { socket.send(event.data); } catch {}
    }
  };

  const gone = [await connect(), await connect(), await connect()];
  const sender = await connect();
  while (members.size < 4) await new Promise(resolve => setImmediate(resolve));

  for (const client of gone) client.socket.destroy();
  sender.socket.write(frame(1, 'hello'));
  while (sender.received.length < 7) await new Promise(resolve => setImmediate(resolve));
  assert.equal(sender.received.subarray(2).toString(), 'hello');

  sender.socket.destroy();
  await server.stop(true);
  clearTimeout(watchdog);
  console.log('websocket:server-closing-writes:ok');
}

main().catch(error => {
  console.error(error);
  process.exit(1);
});
