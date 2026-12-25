const assert = require('node:assert');

// [dividend, divisor, quotient, remainder], computed with V8
const known = [
  [0x1ce371fe2d9660ec4768086b3a9en, 0x1ce371fe2d9660ec4769n, 0xffffffffn, 0x1ce371fe2d9569578207n],
  [0xffffffffffffffffffffffffn, 0xffffffffffffffffn, 0x100000000n, 0xffffffffn],
  [0x1000000000000000000000000n, 0xffffffffffffffffn, 0x100000000n, 0x100000000n],
  [0x100000000000000000000000000000000n, 0x10000000000000001n, 0xffffffffffffffffn, 0x1n],
  [0x7fffffff800000010000000000000000n, 0x800000008000000200000005n, 0xfffffffdn, 0x80000000800000010000000fn],
  [0x800000000000000000000003n, 0x200000000000000000000001n, 0x3n, 0x200000000000000000000000n],
  [0x8000000000000000fffffffe00000000n, 0x80000000000000000000ffffn, 0x100000000n, 0xfffeffff00000000n],
  [0x7fffffffffffffff0000000000000000n, 0x80000000ffffffffffffffffn, 0xfffffffen, 0x100000000fffffffen],
  [0xffffffffffffffffffffffffffffffffffffffffn, 0xffffffffffffffff00000001n, 0x10000000000000000n, 0xfffffffeffffffffffffffffn],
  [0x3000000000000800000000000n, 0x200000000000000000000001n, 0x18n, 0x7fffffffffe8n],
  [0x1cd571bcee2330b658809aen, 0x1cd571bcee2330cn, 0xffffffffn, 0x1cd571b346a3cban],
  [0xc439bafd3f25cb5274f31236n, 0xc439bafd9faa0a8en, 0xffffffffn, 0x63b57bc2149d1cc4n],
  [0xa669cc5563875723fffffffffffffff9n, 0xa669cc5563875724n, 0xffffffffffffffffn, 0xa669cc556387571dn],
  [0x1d8d56975cae2b2ffffffffffffff493cce0d31n, 0x1d8d56975cae2b3n, 0xffffffffffffffffffffffffn, 0x1d8d4b2b298efe4n],
  [0xdec32c7cd2d2ca99fffffffffffffffe98b68345n, 0xdec32c7cd2d2ca9an, 0xffffffffffffffffffffffffn, 0xdec32c7b6b894ddfn],
  [0x6005676a51e062deeaca0c4798ab782a0a51b8d9n, 0x6005676a51e062deeaca0c63c38101c0n, 0xffffffffn, 0x6005676a51e062c2bff482cdcdd2ba99n],
  [0x3fef95216431a3045a706eabffffffffffff433200049a9fn, 0x3fef95216431a3045a706eacn, 0xffffffffffffffffffffffffn, 0x3fef95216430e6365a75094bn],
  [0x5ff35efcb1b459aa6aa199aa6b0a595fffffffc924a15044n, 0x5ff35efcb1b459aa6aa199aa6b0a5960n, 0xffffffffffffffffn, 0x5ff35efcb1b459aa6aa199738faba9a4n],
  [0xb1aff91e9f0fd558d13816caafc6d87aedc07e73afaafef6n, 0xb1aff91e9f0fd558d13816caafc6d87aedfde1den, 0xffffffffn, 0xb1aff91e9f0fd558d13816caaf8975109da8e0d4n],
];

for (const [a, b, q, r] of known) {
  for (const [x, y, eq, er] of [[a, b, q, r], [-a, b, -q, -r], [a, -b, -q, r], [-a, -b, q, -r]]) {
    assert.strictEqual(x / y, eq, `${x} / ${y}`);
    assert.strictEqual(x % y, er, `${x} % ${y}`);
  }
}

let state = 0x9e3779b9;
function next() {
  state ^= state << 13;
  state >>>= 0;
  state ^= state >>> 17;
  state ^= state << 5;
  state >>>= 0;
  return state;
}

const edges = [0, 1, 0x7fffffff, 0x80000000, 0xfffffffe, 0xffffffff];
function limbs(count) {
  let hex = '0x';
  for (let i = 0; i < count; i++) {
    const pick = next() % 12;
    hex += (pick < edges.length ? edges[pick] : next()).toString(16).padStart(8, '0');
  }
  return BigInt(hex);
}

const abs = (n) => (n < 0n ? -n : n);

for (let i = 0; i < 40000; i++) {
  const size = 1 + (next() % 6);
  let b = (limbs(size) >> BigInt(next() % 32)) || 3n;
  let a;
  // the last two shapes make the dividend start with the divisor's digits
  if (i % 3 === 0) a = limbs(1 + (next() % 12));
  else if (i % 3 === 1) a = (b << BigInt(next() % 160)) - limbs(1 + (next() % size));
  else a = (b << BigInt(32 * (next() % 5))) + limbs(1 + (next() % size));
  if (next() & 1) a = -a;
  if (next() & 1) b = -b;

  const q = a / b;
  const r = a % b;
  if (q * b + r !== a) assert.fail(`(${a} / ${b}) * b + a % b !== a`);
  if (abs(r) >= abs(b)) assert.fail(`|${a} % ${b}| >= |b|`);
  if (r !== 0n && r < 0n !== a < 0n) assert.fail(`${a} % ${b} has the wrong sign`);
  if (q !== 0n && q < 0n !== (a < 0n !== b < 0n)) assert.fail(`${a} / ${b} has the wrong sign`);
}

console.log('ok');
