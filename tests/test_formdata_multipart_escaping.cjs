const assert = require('node:assert');

const boundaryOf = response => /boundary=(.+)$/.exec(response.headers.get('content-type'))[1];

(async () => {
  const form = new FormData();
  form.append('a"\r\nX-Injected: 1\r\n\r\nb', 'one\ntwo\rthree\r\nfour');
  form.append('n\nm', new Blob(['hi'], { type: 'text/plain\r\nX-Type: 1' }), 'f"\r\nX-File: 1\n.txt');
  form.append('back\\slash%22', 'x');
  form.append('é', 'x');

  const response = new Response(form);
  const boundary = boundaryOf(response);
  const text = await response.clone().text();
  const heads = text.split(`--${boundary}\r\n`).slice(1).map(part => part.split('\r\n\r\n')[0]);

  assert.deepEqual(heads, [
    'Content-Disposition: form-data; name="a%22%0D%0AX-Injected: 1%0D%0A%0D%0Ab"',
    'Content-Disposition: form-data; name="n%0D%0Am"; filename="f%22%0D%0AX-File: 1%0A.txt"\r\nContent-Type: application/octet-stream',
    'Content-Disposition: form-data; name="back\\slash%22"',
    'Content-Disposition: form-data; name="é"'
  ]);
  assert.ok(text.includes('\r\n\r\none\r\ntwo\r\nthree\r\nfour\r\n--'));

  const parsed = [...(await response.formData())];
  assert.deepEqual(parsed.map(([name]) => name), ['a"\r\nX-Injected: 1\r\n\r\nb', 'n\r\nm', 'back\\slash"', 'é']);
  assert.equal(parsed[1][1].name, 'f"\r\nX-File: 1\n.txt');

  const seen = new Set();
  for (let i = 0; i < 200; i++) {
    const value = boundaryOf(new Response(new FormData()));
    assert.match(value, /^[-\w]{20,70}$/);
    seen.add(value);
  }
  assert.equal(seen.size, 200);

  // the boundary must come from more than a small seed: every position of the random part varies
  const tails = [...seen].map(value => value.slice(-32));
  for (let i = 0; i < 32; i++) assert.ok(new Set(tails.map(tail => tail[i])).size >= 8, `position ${i} is predictable`);
  console.log('ok');
})().catch(error => {
  console.error(error);
  process.exit(1);
});
