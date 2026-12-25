const assert = require('node:assert/strict');
const http = require('node:http');
const zlib = require('node:zlib');

const watchdog = setTimeout(() => {
  console.error('timed out');
  process.exit(1);
}, 10000);

const text = 'hello '.repeat(200);
const encoded = {
  gzip: zlib.gzipSync(text),
  deflate: zlib.deflateSync(text),
  br: zlib.brotliCompressSync(text)
};

const seen = [];
const server = http.createServer((req, res) => {
  seen.push(req);
  req.resume();

  const [, kind, arg] = req.url.split('/');
  if (kind === 'redirect') {
    res.writeHead(Number(arg), { Location: '/internal', 'Set-Cookie': ['a=1', 'b=2'] });
    res.end('moved');
  } else if (kind === 'encoded') {
    res.writeHead(200, { 'Content-Encoding': arg, 'Content-Length': encoded[arg].length });
    res.end(encoded[arg]);
  } else if (kind === 'chunked') {
    res.writeHead(200, { 'Content-Encoding': arg });
    res.write(encoded[arg].subarray(0, 10));
    res.end(encoded[arg].subarray(10));
  } else res.end('internal');
});

function request(path, { method = 'GET', headers, chunks = [] } = {}) {
  return new Promise((resolve, reject) => {
    const req = http.request({ host: '127.0.0.1', port: server.address().port, path, method, headers }, res => {
      const body = [];
      res.on('data', chunk => body.push(chunk));
      res.on('end', () => resolve({ res, body: Buffer.concat(body) }));
      res.on('error', reject);
    });
    req.on('error', reject);
    for (const chunk of chunks) req.write(chunk);
    req.end();
  });
}

async function redirectsAreReturned() {
  for (const status of [301, 302, 303, 307, 308]) {
    for (const init of [{}, { method: 'POST', chunks: ['one', 'two'] }]) {
      seen.length = 0;
      const { res, body } = await request(`/redirect/${status}`, { ...init, headers: { 'X-Api-Key': 'secret' } });
      assert.equal(res.statusCode, status);
      assert.equal(res.headers.location, '/internal');
      assert.deepEqual(res.headers['set-cookie'], ['a=1', 'b=2']);
      assert.equal(body.toString(), 'moved');
      assert.deepEqual(seen.map(req => req.url), [`/redirect/${status}`]);
    }
  }
}

async function encodedBodiesAreNotDecoded() {
  for (const encoding of Object.keys(encoded)) {
    seen.length = 0;
    const sized = await request(`/encoded/${encoding}`);
    assert.equal(sized.res.headers['content-encoding'], encoding);
    assert.equal(sized.res.headers['content-length'], String(encoded[encoding].length));
    assert.equal(sized.res.headers['transfer-encoding'], undefined);
    assert.ok(sized.body.equals(encoded[encoding]), `${encoding} body must arrive as sent`);
    assert.equal(seen[0].headers['accept-encoding'], undefined);

    const chunked = await request(`/chunked/${encoding}`, { headers: { 'Accept-Encoding': encoding } });
    assert.equal(chunked.res.headers['content-encoding'], encoding);
    assert.equal(chunked.res.headers['content-length'], undefined);
    assert.equal(chunked.res.headers['transfer-encoding'], 'chunked');
    assert.ok(chunked.body.equals(encoded[encoding]), `chunked ${encoding} body must arrive as sent`);
    assert.equal(seen[1].headers['accept-encoding'], encoding);
  }
}

async function fetchStillFollowsAndDecodes() {
  const origin = `http://127.0.0.1:${server.address().port}`;
  const redirected = await fetch(`${origin}/redirect/302`);
  assert.equal(redirected.url, `${origin}/internal`);
  assert.equal(await redirected.text(), 'internal');

  seen.length = 0;
  assert.equal(await (await fetch(`${origin}/encoded/gzip`)).text(), text);
  assert.match(seen[0].headers['accept-encoding'], /gzip/);
}

server.listen(0, '127.0.0.1', async () => {
  await redirectsAreReturned();
  await encodedBodiesAreNotDecoded();
  await fetchStillFollowsAndDecodes();
  server.close();
  clearTimeout(watchdog);
  console.log('node:http client raw response test passed');
});
