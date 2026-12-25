const assert = require('node:assert');

const MAX = require('node:buffer').constants.MAX_STRING_LENGTH;
assert.strictEqual(MAX, 536870888);

function throwsLength(label, make) {
  let error;
  try {
    make();
  } catch (e) {
    error = e;
  }
  assert.ok(error instanceof RangeError, `${label}: ${error}`);
  assert.strictEqual(error.message, 'Invalid string length', label);
}

// Built from ropes, so none of these copies the characters.
function ofLength(unit, units) {
  let out = '';
  for (let piece = unit; units > 0; units = Math.floor(units / 2)) {
    if (units % 2) out = piece + out;
    if (units > 1) piece = piece + piece;
  }
  return out;
}

const full = ofLength('x', MAX);
assert.strictEqual(full.length, MAX);
assert.strictEqual((full + '').length, MAX);
assert.strictEqual(('' + full).length, MAX);

function double(s, times) {
  for (let i = 0; i < times; i++) s = s + s;
  return s;
}
throwsLength('s = s + s', () => double('x'.repeat(1024), 40));

throwsLength('full + char', () => full + 'x');
throwsLength('char + full', () => 'x' + full);
throwsLength('full + number', () => full + 1);
throwsLength('number + full', () => 1.5 + full);
throwsLength('full + full', () => full + full);
throwsLength('template', () => `${full}${'x'}`);
throwsLength('template tail', () => `${full}!`);
throwsLength('property +=', () => { const o = { s: full }; o.s += 'x'; });
throwsLength('element +=', () => { const o = [full]; o[0] += 'x'; });

function appendTo(s, piece, times) {
  for (let i = 0; i < times; i++) s += piece;
  return s;
}
function appendTemplate(s, piece, times) {
  for (let i = 0; i < times; i++) s = `${s}${piece}!`;
  return s;
}
function add(a, b) {
  return a + b;
}
function appendCaptured(s, piece, times) {
  const step = () => { s += piece; };
  for (let i = 0; i < times; i++) step();
  return s;
}

const near = ofLength('x', MAX - 100);
function check(round) {
  assert.strictEqual(appendTo(near, 'x', 100).length, MAX, round);
  assert.strictEqual(appendTo(near, 1, 100).length, MAX, round);
  assert.strictEqual(appendCaptured(near, 'x', 100).length, MAX, round);
  assert.strictEqual(appendTemplate(near, 'x', 50).length, MAX, round);
  assert.strictEqual(add(near, 'x'.repeat(100)).length, MAX, round);
  throwsLength(`${round} += char`, () => appendTo(near, 'x', 101));
  throwsLength(`${round} += number`, () => appendTo(near, 1, 101));
  throwsLength(`${round} += long`, () => appendTo(near, 'x'.repeat(101), 1));
  throwsLength(`${round} += rope`, () => appendTo(near, near, 1));
  throwsLength(`${round} captured +=`, () => appendCaptured(near, 'x', 101));
  throwsLength(`${round} template append`, () => appendTemplate(near, 'x', 51));
  throwsLength(`${round} long add`, () => add(near, 'x'.repeat(101)));
  throwsLength(`${round} rope add`, () => add(near, near));
}

check('cold');
const long = 'y'.repeat(100);
for (let i = 0; i < 3000; i++) {
  appendTo('a', 'b', 300);
  appendTo('a', i, 3);
  appendTemplate('a', 'b', 20);
  appendCaptured('a', 'b', 20);
  for (let j = 0; j < 10; j++) add(long, long);
}
check('hot');

{
  let kept = near;
  throwsLength('failed +=', () => { kept += near; });
  assert.strictEqual(kept.length, MAX - 100);
}

// the limit counts UTF-16 units, not bytes
const wide = ofLength('\u4e2d', MAX - 1);
assert.strictEqual(wide.length, MAX - 1);
assert.strictEqual((wide + '\u4e2d').length, MAX);
throwsLength('wide', () => wide + '\u4e2d\u4e2d');
throwsLength('astral', () => wide + '\u{1f600}');

const block = 'x'.repeat(1 << 22);
const blocks = new Array(128).fill(block);
throwsLength('concat', () => block.concat(...blocks));
throwsLength('join', () => blocks.join('x'));
throwsLength('join separator', () => new Array(130).join(block));
throwsLength('toLocaleString', () => blocks.toLocaleString());
throwsLength('repeat', () => block.repeat(129));
throwsLength('padStart', () => 'x'.padStart(MAX + 1));
throwsLength('padEnd', () => 'x'.padEnd(MAX + 1, 'ab'));

// methods whose result grows beyond their input
throwsLength('anchor', () => ''.anchor('"'.repeat(90_000_000)));
throwsLength('encodeURI', () => encodeURI(' '.repeat(180_000_000)));

console.log('ok');
