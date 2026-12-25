const assert = require('node:assert');
const net = require('node:net');

const watchdog = setTimeout(() => process.exit(2), 15000);
const SIZE = 48 * 1024 * 1024;
const body = new Uint8Array(SIZE);

const server = Ant.serve({
  hostname: '127.0.0.1',
  port: 0,
  idleTimeout: 1,
  fetch: () => new Response(body, { headers: { connection: 'close' } })
});

function open() {
  const state = { received: 0, closed: false };
  state.socket = net.connect(server.port, '127.0.0.1', () => state.socket.write('GET / HTTP/1.1\r\nHost: x\r\n\r\n'));
  state.socket.on('data', chunk => (state.received += chunk.length));
  state.socket.on('error', () => {});
  state.done = new Promise(resolve => state.socket.on('close', resolve));
  return state;
}

const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));

async function slowClient() {
  const client = open();
  const startedAt = Date.now();
  let closed = false;
  client.done.then(() => (closed = true));

  while (!closed) {
    const goal = ((Date.now() - startedAt) / 2500) * SIZE;
    if (client.received > goal) client.socket.pause();
    else client.socket.resume();
    await sleep(5);
  }
  assert.ok(client.received > SIZE, `an active download was cut after ${client.received} of ${SIZE} bytes`);
  assert.ok(Date.now() - startedAt > 2000);
}

async function stalledClient() {
  const client = open();
  while (client.received === 0) await sleep(5);
  client.socket.pause();
  await sleep(2700);
  client.socket.resume();
  await client.done;
  assert.ok(client.received < SIZE, 'a client that stopped reading must time out');
}

Promise.all([slowClient(), stalledClient()]).then(() => {
  console.log('ok');
  clearTimeout(watchdog);
  process.exit(0);
}, error => {
  console.error(error);
  process.exit(1);
});
