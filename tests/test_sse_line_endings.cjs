const assert = require('node:assert');
const net = require('node:net');

const watchdog = setTimeout(() => process.exit(2), 10000);
const fields = [];

const server = Ant.serve({
  hostname: '127.0.0.1',
  port: 0,
  fetch(request, ctx) {
    const source = ctx.eventSource();
    for (const field of fields) source.send(field);
    source.comment('note\rdata: injected');
    source.close();
    return source.response;
  }
});

// a client that splits on every line ending the specification knows
const strictLines = text => text.split(/\r\n|\n|\r/);

async function clientEvents(chunks) {
  const origin = net.createServer(socket => {
    socket.once('data', async () => {
      socket.write('HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n\r\n');
      for (const chunk of chunks) {
        socket.write(chunk);
        await new Promise(resolve => setTimeout(resolve, 15));
      }
    });
    socket.on('error', () => {});
  });
  await new Promise(resolve => origin.listen(0, '127.0.0.1', resolve));

  const events = [];
  const source = new EventSource(`http://127.0.0.1:${origin.address().port}/`);
  for (const type of ['message', 'custom']) source.addEventListener(type, event => events.push([type, event.data, event.lastEventId]));
  await new Promise(resolve => source.addEventListener('end', resolve));
  source.close();
  origin.close();
  return events;
}

(async () => {
  fields.push(
    { data: 'a\rdata: b\revent: admin', event: 'x\rdata: injected', id: '1\rretry: 1' },
    { data: 'a\r\nb\nc\r\rd' }
  );
  const text = await (await fetch(`http://127.0.0.1:${server.port}/`)).text();
  assert.ok(!text.includes('\r'), `no CR may reach the wire: ${JSON.stringify(text)}`);

  const lines = strictLines(text);
  assert.ok(!lines.includes('event: admin'));
  assert.ok(!lines.includes('data: injected'));
  assert.ok(!lines.includes('retry: 1'));
  assert.ok(lines.includes('data: event: admin'));
  assert.ok(text.includes('data: a\ndata: b\ndata: c\ndata: \ndata: d\n\n'), text);

  assert.deepEqual(
    await clientEvents([
      'data: one\rdata: two\r\r',
      'event: custom\r\nid: 7\r', '\ndata: three\r', '\n\r', '\n',
      'data: fo', 'ur\r', '\r',
      'event: end\rdata: x\r\r'
    ]),
    [['message', 'one\ntwo', ''], ['custom', 'three', '7'], ['message', 'four', '7']]
  );

  console.log('ok');
  clearTimeout(watchdog);
  process.exit(0);
})().catch(error => {
  console.error(error);
  process.exit(1);
});
