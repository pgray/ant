const assert = require('node:assert');
const { AssertionError } = assert;

let checks = 0;

async function outcome(run) {
  try {
    await run();
  } catch (error) {
    return error;
  }
  return undefined;
}

async function passes(label, run) {
  const error = await outcome(run);
  if (error !== undefined) throw new Error(`${label} should pass: ${error && error.message}`);
  checks++;
}

async function fails(label, run, code, message, operator) {
  const error = await outcome(run);
  if (error === undefined) throw new Error(`${label} should fail`);
  const seen = { code: error.code, message: error.message, operator: error.operator };
  if (code === 'ERR_ASSERTION' && !(error instanceof AssertionError)) throw new Error(`${label}: not an AssertionError`);
  if (seen.code !== code) throw new Error(`${label}: code ${seen.code}: ${seen.message}`);
  if (message !== undefined && seen.message !== message) throw new Error(`${label}: ${JSON.stringify(seen.message)}`);
  if (operator !== undefined && seen.operator !== operator) throw new Error(`${label}: operator ${seen.operator}`);
  checks++;
}

const diff = 'Expected values to be strictly deep-equal:\n+ actual - expected\n\n';
const boom = () => {
  throw Object.assign(new TypeError('boom'), { code: 'E1', info: { a: [1] } });
};
class Foo extends Error {}

async function matchers(name, throws) {
  const op = name.split('.').pop();
  const fail = (label, args, message, make = boom) => fails(`${name} ${label}`, () => throws(make, ...args), 'ERR_ASSERTION', message, op);
  const pass = (label, args, make = boom) => passes(`${name} ${label}`, () => throws(make, ...args));

  await pass('object', [{ message: 'boom', code: 'E1', name: 'TypeError', info: { a: [1] } }]);
  await pass('object with a RegExp', [{ message: /bo+m/, code: 'E1' }]);
  await pass('object against a plain value', [{ a: 1 }], () => { throw { a: 1, b: 2 }; });
  await fail('message', [{ message: 'nope' }], `${diff}  Comparison {\n+   message: 'boom'\n-   message: 'nope'\n  }\n`);
  await fail('code', [{ message: /bo+m/, code: 'E2' }], `${diff}  Comparison {\n+   code: 'E1',\n-   code: 'E2',\n    message: 'boom'\n  }\n`);
  await fail('name', [{ name: 'RangeError' }]);
  await fail('nested', [{ info: { a: [2] } }]);
  await fail('RegExp property', [{ message: /nope/ }]);
  await fail('missing property', [{ missing: undefined }]);
  await fail('strict comparison', [{ a: '1' }], undefined, () => { throw { a: 1 }; });
  await fail('custom message', [{ message: 'nope' }, 'custom'], 'custom');
  await fail('primitive', [{ message: 'x' }], undefined, () => { throw 5; });
  await fail('null', [{ message: 'x' }], undefined, () => { throw null; });

  await pass('Error instance', [new TypeError('boom')]);
  await fail('Error instance with another name', [new Error('boom')]);
  await fail('Error instance with another message', [new TypeError('bang')]);

  await pass('RegExp', [/^TypeError: boom$/]);
  await fail('RegExp', [/zz/], "The input did not match the regular expression /zz/. Input:\n\n'TypeError: boom'\n");

  await pass('class', [TypeError]);
  await pass('base class', [Error]);
  await fail('class', [Foo], 'The error is expected to be an instance of "Foo". Received "TypeError"\n\nError message:\n\nboom');

  await pass('validation function', [error => error.message === 'boom']);
  await fail('validation function', [function check() { return 1; }],
    'The "check" validation function is expected to return "true". Received 1\n\nCaught error:\n\nTypeError: boom');

  await fail('nothing thrown', [{ name: 'X' }], `Missing expected ${op === 'throws' ? 'exception' : 'rejection'} (X).`, () => {});
  await fails(`${name} empty object`, () => throws(boom, {}), 'ERR_INVALID_ARG_VALUE');
  await fails(`${name} number`, () => throws(boom, 5), 'ERR_INVALID_ARG_TYPE');
  await fails(`${name} ambiguous message`, () => throws(boom, 'boom'), 'ERR_AMBIGUOUS_ARGUMENT');
}

async function unwanted(name, doesNot) {
  const op = name.split('.').pop();
  const got = `Got unwanted ${op === 'doesNotThrow' ? 'exception' : 'rejection'}`;
  await passes(`${name} nothing thrown`, () => doesNot(() => {}));
  await fails(`${name}`, () => doesNot(boom), 'ERR_ASSERTION', `${got}.\nActual message: "boom"`, op);
  await fails(`${name} message`, () => doesNot(boom, 'why'), 'ERR_ASSERTION', `${got}: why\nActual message: "boom"`, op);
  await fails(`${name} class`, () => doesNot(boom, TypeError), 'ERR_ASSERTION', undefined, op);
  await fails(`${name} RegExp`, () => doesNot(boom, /boom/), 'ERR_ASSERTION', undefined, op);
  await fails(`${name} other class`, () => doesNot(boom, Foo), 'E1', 'boom');
  await fails(`${name} other RegExp`, () => doesNot(boom, /zz/), 'E1', 'boom');
  await fails(`${name} object`, () => doesNot(boom, { message: 'boom' }), 'ERR_INVALID_ARG_TYPE');
}

async function main() {
  for (const [prefix, api] of [['', assert], ['strict.', assert.strict]]) {
    await matchers(`${prefix}throws`, api.throws);
    await matchers(`${prefix}rejects`, (fn, ...args) => api.rejects(async () => fn(), ...args));
    await unwanted(`${prefix}doesNotThrow`, api.doesNotThrow);
    await unwanted(`${prefix}doesNotReject`, (fn, ...args) => api.doesNotReject(async () => fn(), ...args));
  }

  await fails('a synchronous throw is not a rejection', () => assert.rejects(boom, { message: 'boom' }), 'E1');
  await fails('throws needs a function', () => assert.throws(5), 'ERR_INVALID_ARG_TYPE');
  await fails('rejects needs a promise', () => assert.rejects(() => 5), 'ERR_INVALID_RETURN_VALUE');
  await fails('a throwing getter reaches the caller', () => assert.throws(() => {
    throw Object.defineProperty(new Error('x'), 'code', { get() { throw new Error('getter'); } });
  }, { code: 1 }), undefined, 'getter');

  console.log(`assert matchers ok (${checks})`);
}

main().catch(error => {
  console.error(error);
  process.exitCode = 1;
});
