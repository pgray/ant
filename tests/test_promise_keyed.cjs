const assert = require('node:assert');

const later = (value, ms) => new Promise(resolve => setTimeout(resolve, ms, value));

async function main() {
  const sym = Symbol('s');
  const input = Object.defineProperty({ b: later(1, 5), a: 2, [sym]: later(3, 1) }, 'hidden', { value: Promise.reject(0).catch(() => {}) });
  
  const all = await Promise.allKeyed(input);
  assert.strictEqual(Object.getPrototypeOf(all), null);
  assert.deepStrictEqual(Reflect.ownKeys(all), ['b', 'a', sym]);
  assert.deepStrictEqual([all.b, all.a, all[sym]], [1, 2, 3]);

  const settled = await Promise.allSettledKeyed({ ok: later('v', 1), bad: Promise.reject('r'), plain: 0 });
  assert.strictEqual(Object.getPrototypeOf(settled), null);
  assert.deepStrictEqual({ ...settled }, {
    ok: { status: 'fulfilled', value: 'v' }, bad: { status: 'rejected', reason: 'r' }, plain: { status: 'fulfilled', value: 0 }
  });

  assert.strictEqual(await Promise.allKeyed({ a: later(1, 1), b: Promise.reject('first') }).catch(e => e), 'first');
  assert.deepStrictEqual(Reflect.ownKeys(await Promise.allKeyed({})), []);
  
  for (const method of ['allKeyed', 'allSettledKeyed']) {
    assert.strictEqual(Promise[method].length, 1);
    assert((await Promise[method](1).catch(e => e)) instanceof TypeError, method);
    assert.throws(() => Promise[method].call({}, {}), TypeError, method);
    
    const boom = new Error('getter');
    assert.strictEqual(await Promise[method]({ get x() { throw boom; } }).catch(e => e), boom);
    
    const many = Object.fromEntries(Array.from({ length: 3000 }, (_, i) => [`k${i}`, later({ i }, i % 3)]));
    const result = await Promise[method](many);
    assert.strictEqual(Object.keys(result).length, 3000);
    assert.strictEqual((result.k2999.value ?? result.k2999).i, 2999);
  }
}

main().then(() => console.log('promise keyed ok'), error => { console.error(error); process.exit(1); });
