const assert = require('node:assert');

const log = [];
const note = (tag, value) => { log.push(tag); return value; };
const drain = () => log.splice(0).join(' ');
const boom = () => { throw new Error('boom'); };

// parameters are bound by the call, the body runs at the first next()
{
  function* g(a = note('a', 1), { b } = note('b', { b: 2 }), [c] = note('c', [3]), ...[d]) {
    note('body');
    yield [a, b, c, d];
  }
  const it = g(undefined, undefined, undefined, 4);
  assert.strictEqual(drain(), 'a b c');
  assert.deepStrictEqual(it.next('ignored'), { value: [1, 2, 3, 4], done: false });
  assert.strictEqual(drain(), 'body');
  assert.deepStrictEqual(it.next(), { value: undefined, done: true });
}

// a throwing parameter throws from the call, for async generators too
{
  class K {
    *m(a = boom()) {}
    static *s({ x }) {}
    async *am(a = boom()) {}
    static async *as([x]) {}
    *#p(a = boom()) {}
    async *#ap({ x }) {}
    p() { return this.#p(); }
    ap() { return this.#ap(null); }
  }
  const o = { *m(a = boom()) {}, async *am({ x }) {} };
  const k = new K();
  const cases = [
    [function* (a = boom()) {}, Error], [async function* (a = boom()) {}, Error],
    [function* ({ x }) {}, TypeError], [async function* ([x]) {}, TypeError],
    [() => k.m(), Error], [() => K.s(), TypeError], [() => k.am(), Error], [() => K.as(), TypeError],
    [() => k.p(), Error], [() => k.ap(), TypeError], [() => o.m(), Error], [() => o.am(), TypeError],
    [function* (a = b, b) {}, ReferenceError],
  ];
  cases.forEach(([fn, Type], i) => {
    let thrown;
    try { fn(); } catch (e) { thrown = e; }
    assert.ok(thrown && thrown.constructor === Type, `case ${i}: ${thrown}`);
  });
}

// the prototype is read after the parameters are bound
{
  const proto = {};
  function* g(a = (g.prototype = proto)) {}
  const before = Object.getPrototypeOf(g(1));
  assert.notStrictEqual(before, proto);
  assert.strictEqual(Object.getPrototypeOf(g()), proto);
  async function* ag(a = (ag.prototype = null)) {}
  const fallback = Object.getPrototypeOf(Object.getPrototypeOf(async function* () {}.prototype));
  assert.strictEqual(Object.getPrototypeOf(Object.getPrototypeOf(ag())), fallback);
}

// this, super, new.target, arguments and closures over parameters
{
  class A { v() { return 'super'; } }
  class B extends A {
    v() { return 'own'; }
    *g(a = this.v(), b = super.v(), c = arguments.length, d = new.target) {
      yield [a, b, c, d, arguments.length, super.v()];
    }
  }
  assert.deepStrictEqual(new B().g(undefined, undefined).next().value, ['own', 'super', 2, undefined, 2, 'super']);

  function* g(a, get = () => a, set = (v) => { a = v; }, out = note('out', [get, set])) {
    var a;
    yield a;
    a = 'body';
    yield [a, get()];
    yield arguments[0];
  }
  const cells = [];
  const it = g(1, undefined, undefined, cells);
  assert.strictEqual(it.next().value, 1);
  assert.deepStrictEqual(it.next().value, ['body', 1]);
  assert.strictEqual(it.next().value, 1);

  let set;
  function* early(a, s = (set = (v) => { a = v; })) { var a; yield a; }
  const e = early('call');
  set('late');
  assert.strictEqual(e.next().value, 'call');

  let peek;
  function* shared(a, s = (set = (v) => { a = v; }, peek = () => a)) { yield a; a = 'gen'; yield; }
  const sh = shared('call');
  set('late');
  assert.strictEqual(sh.next().value, 'late');
  sh.next();
  assert.strictEqual(peek(), 'gen');
}

// direct eval in the body of a generator that bound its parameters early
{
  const id = (s) => s;
  function* g(a, b = note('b', 0)) {
    yield eval(id('1'));
    a = 2;
    yield eval(id('[arguments.length, arguments[0], arguments[1], a, b]'));
  }
  for (let round = 0; round < 24; round++)
    assert.deepStrictEqual([...g(1)], [1, [1, 1, undefined, 2, 0]]);
  drain();
}

// return() and throw() before the first next() never run the body
{
  function* g(a = note('a', 1)) { note('body'); try { yield; } finally { note('finally'); } }
  assert.deepStrictEqual(g().return(5), { value: 5, done: true });
  assert.throws(() => g().throw(new Error('x')));
  const it = g();
  it.return();
  assert.deepStrictEqual(it.next(), { value: undefined, done: true });
  assert.strictEqual(drain(), 'a a a');
}

// generators nested in parameters, in other generators and in themselves
{
  function* inner(n = note('inner', 2)) { for (let i = 0; i < n; i++) yield i; }
  function* outer(list = [...inner()], tail = inner(1)) { yield* list; yield* tail; yield* inner(); }
  assert.deepStrictEqual([...outer()], [0, 1, 0, 0, 1]);
  assert.strictEqual(drain(), 'inner inner');

  function* tree(n, kids = n ? [tree(n - 1), tree(n - 1)] : []) { yield n; for (const k of kids) yield* k; }
  assert.strictEqual([...tree(6)].length, 127);

  function* forever(a = forever()) {}
  let thrown;
  try { forever(); } catch (e) { thrown = e; }
  assert.ok(thrown instanceof RangeError, String(thrown));

  function* running(a = (() => { try { return self && self.next(); } catch (e) { return e; } })()) { yield a; }
  let self = null;
  self = running();
  assert.deepStrictEqual(running().next().value, { value: null, done: false });
}

// the stack of a parameter error has the generator and its caller
{
  function* thrower(a = boom()) {}
  function callsThrower() { return thrower(); }
  let stack;
  try { callsThrower(); } catch (e) { stack = e.stack; }
  assert.ok(/boom[\s\S]*thrower[\s\S]*callsThrower/.test(stack), stack);
}

// suspended parameters and closures over them survive collection
{
  const live = [];
  function* g(n, box = { n }, get = () => box, { deep } = { deep: { n } }) { yield box.n + get().n + deep.n; }
  for (let i = 0; i < 20000; i++) {
    const it = g(i);
    if (i % 100 === 0) live.push([i, it]);
  }
  const getters = [];
  function* h(n, box = { n }, get = getters.push(() => box)) { yield; }
  for (let i = 0; i < 2000; i++) h(i);
  let junk = [];
  for (let i = 0; i < 300000; i++) junk.push({ i });
  junk = null;
  for (const [i, it] of live) assert.strictEqual(it.next().value, i * 3);
  getters.forEach((get, i) => assert.strictEqual(get().n, i));
}

(async () => {
  async function* g(a = note('a', 1), { b } = { b: 2 }) { note('body'); yield a; yield await b; return 3; }
  const it = g();
  assert.strictEqual(drain(), 'a');
  assert.deepStrictEqual(await Promise.all([it.next(), it.next(), it.next(), it.next()]), [
    { value: 1, done: false }, { value: 2, done: false }, { value: 3, done: true }, { value: undefined, done: true },
  ]);
  assert.strictEqual(drain(), 'body');
  assert.deepStrictEqual(await g().return(7), { value: 7, done: true });
  assert.strictEqual(drain(), 'a');

  // called while an async function runs, before and after it suspends
  async function user() {
    const first = g(await 5);
    await null;
    const out = [];
    for await (const v of first) out.push(v);
    for await (const v of g(6)) out.push(v);
    return out;
  }
  assert.deepStrictEqual(await user(), [5, 2, 6, 2]);
  console.log('ok');
})().catch((e) => { console.error(e); process.exitCode = 1; });
