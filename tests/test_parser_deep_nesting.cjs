const assert = require('node:assert');
const { Worker, isMainThread, workerData } = require('node:worker_threads');

const nest = (open, inner, close) => (n) => open.repeat(n) + inner + close.repeat(n);

const shapes = {
  exponent: (n) => 'return ' + 'x ** '.repeat(n) + 'x',
  'exponent member': (n) => 'return ' + 'x.y ** '.repeat(n) + 'x',
  binary: (n) => 'return x' + ' + x'.repeat(n),
  logical: (n) => 'return x' + ' && x'.repeat(n),
  unary: (n) => 'return ' + '!'.repeat(n) + 'x',
  negate: (n) => 'return ' + '- '.repeat(n) + 'x',
  assign: (n) => 'return ' + 'x = '.repeat(n) + '1',
  ternary: (n) => 'return ' + 'x ? 1 : '.repeat(n) + 'x',
  member: (n) => 'return x' + '.y'.repeat(n),
  optional: (n) => 'return x' + '?.y'.repeat(n),
  call: (n) => 'return f' + '()'.repeat(n),
  arrow: (n) => 'return ' + '() => '.repeat(n) + '1',
  array: nest('[', '', ']'),
  template: (n) => 'return ' + nest('`${', 'x', '}`')(n),
  block: nest('{', '', '}'),
  'else if': (n) => 'if (x); ' + 'else if (x); '.repeat(n),
  while: (n) => 'while (0) '.repeat(n) + ';',
  destructure: (n) => 'var ' + nest('[', 'a', ']')(n) + ' = []',
};

// Compiling these takes quadratic time, so they only run at moderate depths.
const quadratic = {
  'binary right': nest('x + (', 'x', ')'),
  'call argument': nest('f(', 'x', ')'),
  object: (n) => 'return ' + nest('{a: ', '1', '}')(n),
};

const wrap = {
  plain: (body) => new Function('x', 'f', body),
  facts: (body) => new Function('x', 'f', 'arguments; new.target; eval(""); ' + body),
  generator: (body) => new Function('x', 'f', 'return function* () { yield 1; ' + body + ' }'),
  program: (body) => (0, eval)('(function (x, f) { ' + body + ' })'),
};

function compiles(label, make) {
  try {
    make();
  } catch (error) {
    assert.ok(error instanceof RangeError || (label.startsWith('destructure') && error instanceof TypeError), `${label}: ${error}`);
  }
}

function sweep(depths) {
  for (const [shape, source] of Object.entries(quadratic))
    for (const n of depths) if (n <= 8000 || n >= 180000) compiles(`${shape} at ${n}`, () => wrap.plain(source(n)));
  for (const [shape, source] of Object.entries(shapes))
    for (const [name, make] of Object.entries(wrap))
      for (const n of depths) {
        if (name !== 'plain' && shape !== 'exponent' && shape !== 'binary') continue;
        compiles(`${shape} in ${name} at ${n}`, () => make(source(n)));
      }
}

if (isMainThread) {
  sweep([20, 6000, 180000, 330000]);
  assert.strictEqual(new Function('x', shapes.exponent(1000))(1), 1);
  assert.strictEqual(new Function('x', 'return x + 1')(1), 2);

  if (typeof Ant !== 'undefined') {
    const { parseJavaScript } = require('ant:syntax');
    for (const shape of ['x ** ', 'x + ', 'x, ', '!'])
      for (const n of [100, 150000]) compiles(`parse ${shape} at ${n}`, () => parseJavaScript(shape.repeat(n) + 'x'));
    assert.strictEqual(parseJavaScript('x ** x').body[0].expression.operator, '**');
  }

  new Worker(__filename, { workerData: [45000, 330000] }).on('exit', (code) => {
    assert.strictEqual(code, 0);
    console.log('ok');
  });
} else sweep(workerData);
