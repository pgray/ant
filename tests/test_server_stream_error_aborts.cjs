const assert = require('node:assert');
const net = require('node:net');

const encoder = new TextEncoder();

function failing(chunk) {
  let sent = 0;
  return new ReadableStream({
    async pull(controller) {
      await new Promise(resolve => setTimeout(resolve, 5));
      if (sent++ < 2) controller.enqueue(chunk());
      else controller.error(new Error('source lost'));
    }
  });
}

const server = Ant.serve({
  hostname: '127.0.0.1',
  port: 0,
  fetch(request) {
    const { pathname } = new URL(request.url);
    if (pathname === '/chunked') return new Response(failing(() => encoder.encode('part')));
    if (pathname === '/length') return new Response(failing(() => encoder.encode('part')), { headers: { 'content-length': '12' } });
    if (pathname === '/type') return new Response(failing(() => 42));
    return new Response(new ReadableStream({
      start(controller) {
        controller.enqueue(encoder.encode('all'));
        controller.close();
      }
    }));
  }
});

function raw(path) {
  return new Promise(resolve => {
    let data = '';
    const socket = net.connect(server.port, '127.0.0.1', () => socket.write(`GET ${path} HTTP/1.1\r\nHost: x\r\n\r\n`));
    const timer = setTimeout(() => socket.destroy(), 1000);
    socket.on('data', chunk => {
      data += chunk;
      if (path === '/ok' && data.endsWith('0\r\n\r\n')) socket.destroy();
    });
    socket.on('error', () => {});
    socket.on('close', () => {
      clearTimeout(timer);
      resolve(data);
    });
  });
}

const watchdog = setTimeout(() => process.exit(2), 10000);

(async () => {
  assert.match(await raw('/ok'), /3\r\nall\r\n0\r\n\r\n$/);

  const chunked = await raw('/chunked');
  assert.match(chunked, /4\r\npart\r\n4\r\npart\r\n$/, `body must not be terminated: ${JSON.stringify(chunked)}`);

  const length = await raw('/length');
  assert.match(length, /^HTTP\/1\.1 200 /);
  assert.ok(!length.endsWith('0\r\n\r\n'), `content-length is not a reason to end it: ${JSON.stringify(length)}`);

  const type = await raw('/type');
  assert.ok(!type.endsWith('0\r\n\r\n'), 'a chunk that is not bytes must abort the response');

  for (const path of ['/chunked', '/length']) {
    const response = await fetch(`http://127.0.0.1:${server.port}${path}`);
    assert.equal(response.status, 200);
    await assert.rejects(response.text(), undefined, `${path} must not look complete`);
  }

  console.log('ok');
  clearTimeout(watchdog);
  process.exit(0);
})().catch(error => {
  console.log(error);
  process.exit(1);
});
