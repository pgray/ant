const assert = require('node:assert');

// the receiver is copied after keys() ran, not before
function replaceDuringKeys(method) {
  const set = new Set([1, 2, 3]);
  const other = {
    size: 0,
    has() { throw new Error('unexpected has'); },
    keys() {
      return { get next() { set.clear(); set.add(4); return () => ({ done: true }); } };
    }
  };
  return [...set[method](other)];
}
for (const method of ['union', 'symmetricDifference', 'difference'])
  assert.deepStrictEqual(replaceDuringKeys(method), [4], method);

// difference asks about every original element, whatever has() does to the set
{
  const set = new Set([1, 2, 3, 4]);
  const asked = [];
  const result = set.difference({
    size: 100,
    has(value) { if (!asked.length) { set.clear(); set.add(11); } asked.push(value); return value !== 3; },
    keys() { throw new Error('unexpected keys'); }
  });
  assert.deepStrictEqual(asked, [1, 2, 3, 4]);
  assert.deepStrictEqual([...result], [3]);
  assert.deepStrictEqual([...set], [11]);
}

console.log('set methods live receiver ok');
