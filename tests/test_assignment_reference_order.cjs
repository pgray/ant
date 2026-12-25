const assert = require('node:assert');

const id = (s) => s;
const eq = assert.deepStrictEqual;

// an assignment writes to the binding its target named before the value ran
for (let round = 0; round < 3; round++) {
  const run = (body, o = { x: 1 }) => {
    const outer = new Function('o', `var x = 'outer'; with (o) { ${body} } return x;`)(o);
    return [o.x, outer];
  };

  eq(run('x = (delete o.x, 2)'), [2, 'outer']);
  eq(run('x += (delete o.x, 2)'), [3, 'outer']);
  eq(run('x &&= (delete o.x, 2)'), [2, 'outer']);
  eq(run('x ||= (delete o.x, 2)', { x: 0 }), [2, 'outer']);
  eq(run('x ??= (delete o.x, 2)', { x: null }), [2, 'outer']);
  eq(run('x ||= (delete o.x, 2)'), [1, 'outer']);
  eq(run('var x = (delete o.x, 2)'), [2, 'outer']);
  eq(run('[x] = [(delete o.x, 2)]'), [undefined, 2]);
  eq(run('[x = (delete o.x, 2)] = []'), [2, 'outer']);
  eq(run('({ y: x = (delete o.x, 2) } = {})'), [2, 'outer']);
  eq(run('[...x] = { *[Symbol.iterator]() { delete o.x; yield 2; } }'), [[2], 'outer']);
  eq(run('x = (o.x = 1, 2)', {}), [1, 2]);
  eq(run('x += (o.x = 1, 2)', {}), [1, 'outer2']);
  eq(run('with ({}) x = (delete o.x, 2)'), [2, 'outer']);
  eq(run('(() => { x = (delete o.x, 2) })()'), [2, 'outer']);
  eq(run('eval("x = (delete o.x, 2)")'), [2, 'outer']);

  const once = () => ({ get x() { delete this.x; return 2; } });
  for (const [src, want] of [['x += 1', 3], ['x *= 3', 6], ['x++', 3], ['--x', 1], ['x &&= 5', 5]])
    eq(run(src, once()), [want, 'outer']);

  const value = (src, x) => new Function('o', `with (o) { return ${src}; }`)({ x });
  eq([value('x++', 4), value('++x', 4), value('x--', '4'), value('x++', 4n), value('x -= 1', 4)], [4, 5, 4, 4n, 3]);
  eq([value('x ||= 9', 4), value('x &&= 9', 0), value('x ??= 9', null), value('x = 9', 4)], [4, 0, 9, 9]);
  eq(value('(x = () => {}).name + (x ||= 0, (x = null, x ??= class {}).name)'), 'xx');
}

// including when a direct eval in the value declares the same name closer by
{
  let x = 3;
  const inner = (body) => new Function('id', `var x = 3; var r = (function () { ${body} return x; })(); return [r, x];`)(id);
  eq(inner('x = (eval(id("var x")), 1);'), [undefined, 1]);
  eq(inner('x *= (eval(id("var x = 2")), 4);'), [2, 12]);
  eq(inner('x &&= (eval(id("var x = 2")), 4);'), [2, 4]);
  eq(inner('with ({}) x = (eval(id("var x = 2")), 4);'), [2, 4]);
  eq(inner('eval(id("x = (eval(\\"var x = 2\\"), 4)"));'), [2, 4]);
  eq(inner('eval(id("var x = 7")); x = eval(id("var x = 2; x + 1"));'), [3, 3]);
  eq(x, 3);

  (function () { undeclaredByGen = (eval(id('var undeclaredByGen = 1')), 2); eq(undeclaredByGen, 1); })();
  eq(globalThis.undeclaredByGen, 2);
  delete globalThis.undeclaredByGen;
  assert.throws(() => (function () { missingByGen += eval(id('var missingByGen = 1')); })(), ReferenceError);
}

// a `with` object is asked for the binding again before each read and write
{
  const log = [];
  const o = new Proxy({ x: 1 }, {
    has(t, k) { if (typeof k === 'string') log.push('has ' + k); return k in t; },
    get(t, k) { log.push('get ' + (typeof k === 'string' ? k : 'unscopables')); return t[k]; },
    set(t, k, v) { log.push('set ' + k); t[k] = v; return true; },
  });
  const trace = (body) => { log.length = 0; new Function('o', `with (o) { ${body} }`)(o); return log.join(); };
  const read = 'has x,get x', write = 'has x,set x', find = 'has x,get unscopables';
  eq(trace('x'), [find, read].join());
  eq(trace('typeof x'), [find, read].join());
  eq(trace('x = 2'), [find, write].join());
  eq(trace('x += 2'), [find, read, write].join());
  eq(trace('x++'), [find, read, write].join());
  eq(trace('x &&= 2'), [find, read, write].join());
  eq(trace('x ||= 2'), [find, read].join());
  eq(trace('[x] = [2]'), [find, write].join());
  eq(trace('var x = 2'), [find, write].join());

  let calls = 0, flag = true;
  const a = { x: 7 }, b = { x: 4, get [Symbol.unscopables]() { calls++; return { x: flag = !flag }; } };
  new Function('a', 'b', 'with (a) with (b) x++')(a, b);
  eq([calls, a.x, b.x], [1, 7, 5]);
}

// a binding that is gone by then is an error in strict code only
{
  const strict = (body, o) => new Function('o', `with (o) { return (function () { 'use strict'; ${body} })(); }`)(o);
  const vanishing = () => ({ x: 0, get [Symbol.unscopables]() { delete this.x; return null; } });
  const missing = (fn) => {
    let error;
    try { fn(); } catch (e) { error = e; }
    assert.ok(error instanceof ReferenceError, String(error));
    eq(error.message, "'x' is not defined");
  };
  missing(() => strict('x = (delete o.x, 1)', { x: 1 }));
  missing(() => strict('return x', vanishing()));
  missing(() => strict('x = 1', vanishing()));
  eq(new Function('o', 'with (o) { return x; }')(vanishing()), undefined);
  eq(strict('x = 2; x++; x *= 5; return x', { x: 1 }), 15);
}

// the target survives suspension and collection while the value is computed
{
  const o = { x: 'kept' };
  const g = new Function('get', 'with (get()) { return function* () { x += yield x; [x = yield] = []; return x; }; }')(() => o)();
  eq(g.next().value, 'kept');
  delete o.x;
  g.next('!');
  eq(o.x, 'kept!');
  delete o.x;
  eq(g.next(5), { value: 5, done: true });
  eq(o.x, 5);

  const churn = () => { let a; for (let i = 0; i < 20000; i++) a = { i, s: 'x' + i }; if (globalThis.Ant?.gc) Ant.gc(); return a.i; };
  const fresh = new Function('churn', 'var keep; with ({ x: { n: 1 }, get self() { return this } }) { keep = self; x = churn(); } return keep.x;');
  for (let i = 0; i < 20; i++) eq(fresh(churn), 19999);
}
console.log('ok');
