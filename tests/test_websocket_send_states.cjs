const assert = require('node:assert/strict');
const net = require('node:net');

const HANDSHAKE =
  'GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n' +
  'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n';

function assertConnecting(socket) {
  assert.equal(socket.readyState, 0);
  let error;
  try { socket.send('early'); } catch (thrown) { error = thrown; }
  assert.ok(error instanceof DOMException, String(error));
  assert.equal(error.name, 'InvalidStateError');
  assert.equal(error.code, 11);
}

async function until(condition) {
  while (!condition()) await new Promise(resolve => setTimeout(resolve, 1));
}

function assertDiscards(socket) {
  assert.notEqual(socket.readyState, 1);
  assert.equal(socket.send('late'), undefined);
  assert.equal(socket.send(new Uint8Array(4)), undefined);
}

let accepted;
const received = [];

const server = Ant.serve({
  hostname: '127.0.0.1',
  port: 0,
  fetch(request, ctx) {
    const { socket, response } = ctx.upgradeWebSocket(request);
    assertConnecting(socket);
    socket.onmessage = event => received.push(event.data);
    accepted = socket;
    return response;
  },
});

async function main() {
  const watchdog = setTimeout(() => {
    console.error('timed out');
    process.exit(1);
  }, 4000);

  const client = new WebSocket(`ws://127.0.0.1:${server.port}`);
  assertConnecting(client);

  await until(() => client.readyState === 1);
  client.send('hello');
  // A toString() that closes the socket turns this send into a discarded one.
  client.send({ toString() { client.close(); return 'late'; } });
  assert.equal(client.readyState, 2);
  assertDiscards(client);

  await until(() => client.readyState === 3 && accepted.readyState === 3);
  assertDiscards(client);
  assertDiscards(accepted);
  assert.deepEqual(received, ['hello']);

  // The peer disconnects without a closing handshake.
  accepted = null;
  const peer = net.createConnection({ host: '127.0.0.1', port: server.port });
  let reply = '';
  peer.on('data', data => { reply += data.toString('latin1'); });
  peer.write(HANDSHAKE);
  await until(() => accepted?.readyState === 1 && reply.endsWith('\r\n\r\n'));
  peer.destroy();
  await until(() => {
    accepted.send('to nobody');
    return accepted.readyState === 3;
  });
  assertDiscards(accepted);

  // Nothing follows the server's own close frame.
  accepted = null;
  reply = '';
  let closed = false;
  const other = net.createConnection({ host: '127.0.0.1', port: server.port });
  other.on('data', data => { reply += data.toString('latin1'); });
  other.on('close', () => { closed = true; });
  other.write(HANDSHAKE);
  await until(() => accepted?.readyState === 1);
  accepted.close(1001);
  assertDiscards(accepted);
  await until(() => closed);
  assert.equal(reply.split('\r\n\r\n')[1], '\x88\x02\x03\xe9');

  await server.stop(true);
  clearTimeout(watchdog);
  console.log('websocket:send-states:ok');
}

main().catch(error => {
  console.error(error);
  process.exit(1);
});
