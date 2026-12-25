// Options and encodings whose getters or toString release the bytes being read or written.
const assert = require('assert');

const SIZE = 1 << 20;
let litter = [];
const release = (buffer) => {
  buffer.transfer(1);
  litter = Array.from({ length: 6 }, () => new Uint8Array(SIZE).fill(0x41));
};
const code = (fn) => { try { fn(); } catch (error) { return error.code ?? error.name; } };

for (const option of ['alphabet', 'omitPadding']) {
  const array = new Uint8Array(new ArrayBuffer(SIZE));
  assert.strictEqual(code(() => array.toBase64({
    get [option]() { release(array.buffer); return undefined; },
  })), 'TypeError', option);
}

const resizable = new ArrayBuffer(64, { maxByteLength: 64 });
const view = new Uint8Array(resizable).fill(0x41);
assert.strictEqual(view.toBase64({ get alphabet() { resizable.resize(3); return 'base64'; } }), 'QUFB');
assert.throws(() => view.toBase64({ get omitPadding() { throw new RangeError('getter'); } }), /getter/);

const read = Buffer.from(new ArrayBuffer(SIZE));
assert.strictEqual(read.toString({ toString() { release(read.buffer); return 'latin1'; } }), '');

const written = Buffer.from(new ArrayBuffer(SIZE));
assert.strictEqual(code(() => written.fill('zz', 0, SIZE, { toString() { release(written.buffer); return 'latin1'; } })), 'ERR_INVALID_ARG_TYPE');
written.write('zz', 0, 2, { toString() { release(written.buffer); return 'latin1'; } });
for (const other of litter) assert(!other.includes(0x7a), 'wrote to released memory');

assert.strictEqual(Buffer.from('abc').toString({ toString: () => 'hex' }), '616263');

console.log('ok');
