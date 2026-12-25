const assert = require('node:assert');
const http = require('node:http');
const net = require('node:net');

const watchdog = setTimeout(() => process.exit(2), 10000);
const listen = server => new Promise(resolve => server.listen(0, '127.0.0.1', () => resolve(server.address().port)));

(async () => {
  const targets = [];
  const server = http.createServer((req, res) => {
    targets.push(req.url);
    res.end('ok');
  });
  const port = await listen(server);

  for (const path of ['//127.0.0.1:1/x', '///y', '/plain//z']) {
    const status = await new Promise((resolve, reject) => {
      http.get({ host: '127.0.0.1', port, path }, res => {
        res.resume();
        res.on('end', () => resolve(res.statusCode));
      }).on('error', reject);
    });
    assert.equal(status, 200);
  }
  assert.deepEqual(targets, ['//127.0.0.1:1/x', '///y', '/plain//z']);
  server.close();

  // the response to a refused upgrade is cut before its content-length
  const cut = net.createServer(socket => {
    socket.once('data', () => socket.end('HTTP/1.1 403 Forbidden\r\nContent-Length: 10\r\n\r\nshort'));
    socket.on('error', () => {});
  });
  const cutPort = await listen(cut);
  const events = await new Promise((resolve, reject) => {
    const seen = [];
    const req = http.get({ host: '127.0.0.1', port: cutPort, headers: { Connection: 'Upgrade', Upgrade: 'test' } }, res => {
      res.on('data', chunk => seen.push(String(chunk)));
      res.on('end', () => seen.push('end'));
      res.on('error', error => seen.push(error.code));
      res.on('close', () => resolve(seen));
    });
    req.on('error', reject);
  });
  assert.deepEqual(events, ['short', 'ECONNRESET']);
  cut.close();

  clearTimeout(watchdog);
  console.log('ok');
  process.exit(0);
})().catch(error => {
  console.error(error);
  process.exit(1);
});
