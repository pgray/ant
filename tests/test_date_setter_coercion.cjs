const assert = require('node:assert');

// every argument is coerced, even after an earlier one made the date invalid
{
  const log = [];
  const arg = (name, value) => ({ valueOf() { log.push(name); return value; } });
  const date = new Date(0);
  assert(Number.isNaN(date.setUTCHours(arg('h', NaN), arg('m', 1), arg('s', 2), arg('ms', 3))));
  assert.deepStrictEqual(log, ['h', 'm', 's', 'ms']);
  
  log.length = 0;
  assert(Number.isNaN(Date.UTC(arg('y', NaN), arg('mo', 1))));
  assert(Number.isNaN(new Date(arg('y2', NaN), arg('mo2', 1)).getTime()));
  assert.deepStrictEqual(log, ['y', 'mo', 'y2', 'mo2']);
}

// abrupt coercions propagate and leave the date alone
const boom = { valueOf() { throw new RangeError('coerce'); } };
for (const method of ['setTime', 'setMilliseconds', 'setSeconds', 'setMinutes', 'setHours', 'setDate', 'setMonth', 'setFullYear', 'setYear', 'setUTCMonth', 'setUTCFullYear']) {
  const date = new Date(1000);
  assert.throws(() => date[method](boom), RangeError, method);
  assert.strictEqual(date.getTime(), 1000, method);
}
assert.throws(() => new Date(2020, boom), RangeError);
assert.throws(() => Date.UTC(2020, boom), RangeError);

// setMonth takes a day as its second argument
assert.strictEqual(new Date(Date.UTC(2020, 0, 31)).setUTCMonth(1, 5), Date.UTC(2020, 1, 5));

// toJSON is generic
assert.strictEqual(Date.prototype.toJSON.call({ toISOString: () => 'iso' }), 'iso');
Number.prototype.toISOString = () => 'number';
assert.strictEqual(Date.prototype.toJSON.call(1), 'number');
delete Number.prototype.toISOString;
assert.throws(() => Date.prototype.toJSON.call(null), TypeError);

const desc = Object.getOwnPropertyDescriptor(Date.prototype, Symbol.toPrimitive);
assert.strictEqual(desc.writable, false);
assert.strictEqual(desc.value.name, '[Symbol.toPrimitive]');

console.log('date setter coercion ok');
