const assert = require('node:assert');
const { spawnSync } = require('node:child_process');

// Chinese and Dangi have no eras: era fields are neither read nor validated
function fields(calendar) {
  const read = [];
  const bag = { calendar, year: 2020, month: 1, day: 1, hour: 0, timeZone: 'UTC', era: 'ce', eraYear: 2020 };
  const proxy = new Proxy(bag, { get(target, key) { if (key === 'era' || key === 'eraYear') read.push(key); return target[key]; } });
  return { proxy, read };
}
for (const calendar of ['chinese', 'dangi', 'iso8601']) {
  for (const type of ['PlainDate', 'PlainDateTime', 'ZonedDateTime', 'PlainYearMonth']) {
    const { proxy, read } = fields(calendar);
    Temporal[type].from(proxy);
    assert.deepStrictEqual(read, [], `${type} ${calendar}`);
  }
}
{
  const { proxy, read } = fields('gregory');
  Temporal.PlainDate.from(proxy);
  assert.deepStrictEqual(read, ['era', 'eraYear']);
}

// GMT and its aliases report the primary identifier "UTC"
for (const [zone, expected] of [['Etc/UTC', 'UTC'], ['Etc/GMT', 'UTC'], ['GMT', 'UTC'], ['Europe/Berlin', 'Europe/Berlin']]) {
  const child = spawnSync(process.execPath, ['-e', 'console.log(Temporal.Now.timeZoneId())'], { env: { ...process.env, TZ: zone }, encoding: 'utf8' });
  assert.strictEqual(child.stdout.trim(), expected);
}

console.log('temporal calendar fields ok');
