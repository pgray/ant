const assert = require('node:assert/strict');
const net = require('node:net');

const upgrade = path =>
  `GET ${path} HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n` +
  'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n';

const tick = () => new Promise(resolve => setTimeout(resolve, 1));

async function until(condition) {
  while (!condition()) await tick();
}

function record(socket) {
  const events = [];
  for (const type of ['open', 'message', 'error', 'close']) {
    socket.addEventListener(type, event => events.push(
      type === 'close' ? `close:${event.code}:${event.reason}:${event.wasClean}` : type
    ));
  }
  return events;
}

const routes = {
  async '/slow'(request, ctx) {
    const { socket, response } = ctx.upgradeWebSocket(request);
    state.socket = socket;
    state.events = record(socket);
    await until(() => state.release);
    socket.close(1008, 'unauthorized');
    state.finished = true;
    return response;
  },
  '/refused'(request, ctx) {
    const { socket } = ctx.upgradeWebSocket(request);
    state.socket = socket;
    state.events = record(socket);
    socket.close(1008, 'unauthorized');
    return new Response('no', { status: 401 });
  },
  '/closed-early'(request, ctx) {
    const { socket, response } = ctx.upgradeWebSocket(request);
    state.events = record(socket);
    socket.close(1008, 'unauthorized');
    return response;
  },
  '/twice'(request, ctx) {
    const { socket, response } = ctx.upgradeWebSocket(request);
    state.events = record(socket);
    assert.throws(() => ctx.upgradeWebSocket(request), TypeError);
    return response;
  },
  '/plain': () => new Response('plain'),
};

let state = {};

const server = Ant.serve({
  hostname: '127.0.0.1',
  port: 0,
  fetch: (request, ctx) => routes[new URL(request.url).pathname](request, ctx),
});

function connect(path) {
  const socket = net.createConnection({ host: '127.0.0.1', port: server.port });
  const client = { socket, closed: false, text: '' };
  socket.on('error', () => {});
  socket.on('close', () => { client.closed = true; });
  socket.on('data', data => { client.text += data.toString('latin1'); });
  socket.write(upgrade(path));
  return client;
}

async function main() {
  const watchdog = setTimeout(() => {
    console.error('timed out', state);
    process.exit(1);
  }, 4000);

  // The client leaves while the handler is still deciding.
  for (let i = 0; i < 4; i++) {
    state = {};
    const client = connect('/slow');
    await until(() => state.socket);
    assert.equal(state.socket.readyState, 0);
    client.socket.destroy();
    await until(() => state.events.length > 0);
    assert.deepEqual(state.events, ['close:1006::false']);
    assert.equal(state.socket.readyState, 3);

    state.release = true;
    await until(() => state.finished);
    await tick();
    assert.equal(state.events.length, 1);
  }

  // The handler closes the socket and answers with something else.
  state = {};
  let client = connect('/refused');
  await until(() => client.text.endsWith('no'));
  assert.match(client.text, /^HTTP\/1\.1 401 /);
  await until(() => state.events.length > 0);
  assert.deepEqual(state.events, ['close:1006::false']);

  client.text = '';
  state.socket.close();
  client.socket.write('GET /plain HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n');
  await until(() => client.text.endsWith('plain'));
  assert.match(client.text, /^HTTP\/1\.1 200 /);
  assert.equal(client.closed, false);
  client.socket.destroy();

  // A close() before the upgrade completes is delivered after the 101.
  state = {};
  client = connect('/closed-early');
  await until(() => client.closed);
  assert.match(client.text, /^HTTP\/1\.1 101 /);
  assert.equal(client.text.split('\r\n\r\n')[1], '\x88\x0e\x03\xf0unauthorized');
  assert.deepEqual(state.events, ['close:1000::true']);

  // Once open, a peer that vanishes is an abnormal closure.
  state = {};
  client = connect('/twice');
  await until(() => state.events?.length > 0);
  client.socket.destroy();
  await until(() => state.events.length > 1);
  assert.deepEqual(state.events, ['open', 'close:1006::false']);

  await server.stop(true);
  clearTimeout(watchdog);
  console.log('websocket:server-unopened:ok');
}

main().catch(error => {
  console.error(error);
  process.exit(1);
});
