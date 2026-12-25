const assert = require('node:assert');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const vm = require('node:vm');
const { inspect, types } = require('node:util');
const { pathToFileURL } = require('node:url');

const root = fs.mkdtempSync(path.join(os.tmpdir(), 'ant-esm-defer-'));
globalThis.log = [];

let count = 0;
async function load(files) {
  const dir = path.join(root, String(count++));
  fs.mkdirSync(dir);
  for (const [name, source] of Object.entries(files)) fs.writeFileSync(path.join(dir, name), source);
  log.length = 0;
  return import(pathToFileURL(path.join(dir, 'main.mjs')).href);
}

function thrown(run) {
  try {
    run();
  } catch (error) {
    return error;
  }
  assert.fail('expected an error');
}

const tests = {
  async 'a deferred module runs on first access'() {
    const { ns } = await load({
      'main.mjs': `import defer * as ns from './dep.mjs'; log.push('main'); export { ns };`,
      'dep.mjs': `import './leaf.mjs'; log.push('dep'); export let n = 1; export const inc = () => ++n; export default 'd'; export const then = 1;`,
      'leaf.mjs': `log.push('leaf');`,
    });
    assert.strictEqual(typeof ns, 'object');
    assert.strictEqual(Object.prototype.toString.call(ns), '[object Deferred Module]');
    assert.strictEqual(ns.then, undefined);
    assert.strictEqual(Object.isExtensible(ns), false);
    assert.strictEqual(types.isModuleNamespaceObject(ns), true);
    assert.strictEqual(types.isProxy(ns), false);
    inspect(ns);
    assert.deepStrictEqual(log, ['main']);

    assert.strictEqual(ns.n, 1);
    assert.deepStrictEqual(log, ['main', 'leaf', 'dep']);
    ns.inc();
    assert.strictEqual(ns.n, 2);
    assert.deepStrictEqual(Object.keys(ns), ['default', 'inc', 'n']);
    assert.strictEqual(Reflect.set(ns, 'n', 9), false);
    assert.strictEqual(Reflect.deleteProperty(ns, 'n'), false);
    assert.strictEqual(ns.n, 2);
  },

  async 'the parts that await run before the importer'() {
    const { ns } = await load({
      'main.mjs': `import defer * as ns from './dep.mjs'; log.push('main'); export { ns };`,
      'dep.mjs': `import { value } from './tla.mjs'; log.push('dep'); export const doubled = value * 2;`,
      'tla.mjs': `log.push('start'); await 0; log.push('end'); export const value = 4;`,
    });
    assert.deepStrictEqual(log, ['start', 'end', 'main']);
    assert.strictEqual(ns.doubled, 8);
    assert.deepStrictEqual(log, ['start', 'end', 'main', 'dep']);
  },

  async 'a module that is still running cannot be forced'() {
    const main = await load({
      'main.mjs': `import './dep.mjs'; import defer * as self from './main.mjs';
        export let error; try { self.error; } catch (caught) { error = caught; }`,
      'dep.mjs': `import defer * as main from './main.mjs';
        try { main.error; } catch (caught) { log.push(caught.name); }`,
    });
    assert.deepStrictEqual(log, ['TypeError']);
    assert.strictEqual(main.error.name, 'TypeError');
  },

  async 'errors are kept, and loading ones are not deferred'() {
    for (const name of ['bad.mjs', 'bad.cjs']) {
      const { ns } = await load({
        'main.mjs': `import defer * as ns from './${name}'; export { ns };`,
        [name]: `log.push('bad'); throw new RangeError('boom');`,
      });
      const first = thrown(() => ns.x);
      assert.strictEqual(first.message, 'boom');
      assert.strictEqual(thrown(() => ns.y), first);
      assert.deepStrictEqual(log, ['bad']);
    }

    for (const [name, source, expected] of [
      ['syntax.mjs', 'let let = 1;', 'SyntaxError'],
      ['syntax.cjs', 'module.exports = {', 'SyntaxError'],
      ['link.mjs', `import { nope } from './link.mjs';`, 'SyntaxError'],
    ]) {
      const error = await load({ 'main.mjs': `import defer * as ns from './${name}';`, [name]: source }).catch(caught => caught);
      assert.strictEqual(error.name, expected, `${name}: ${error.message}`);
    }
  },

  async 'CommonJS, JSON and built-in modules can be deferred'() {
    const main = await load({
      'main.mjs': `import defer * as cjs from './dep.cjs'; import defer * as json from './data.json' with { type: 'json' };
        import defer * as os from 'node:os'; export { cjs, json, os };`,
      'dep.cjs': `log.push('cjs'); exports.x = 1;`,
      'data.json': `{ "k": 1 }`,
    });
    assert.deepStrictEqual(log, []);
    assert.strictEqual(main.cjs.x, 1);
    assert.strictEqual(main.cjs.default.x, 1);
    assert.deepStrictEqual(log, ['cjs']);
    assert.strictEqual(main.json.default.k, 1);
    assert.strictEqual(typeof main.os.platform, 'function');
  },

  async 'import.defer() shares the namespace of the declaration'() {
    const main = await load({
      'main.mjs': `import defer * as ns from './dep.mjs'; export { ns }; export const load = () => import.defer('./dep.mjs');`,
      'dep.mjs': `import './tla.mjs'; log.push('dep'); export const x = 1;`,
      'tla.mjs': `await 0; log.push('tla');`,
    });
    const ns = await main.load();
    assert.strictEqual(ns, main.ns);
    assert.deepStrictEqual(log, ['tla']);
    assert.strictEqual(ns.x, 1);
    assert.deepStrictEqual(log, ['tla', 'dep']);

    const missing = await import.defer('./does-not-exist.mjs').catch(error => error);
    assert.strictEqual(missing.code, 'ERR_MODULE_NOT_FOUND');
  },

  async 'defer stays an ordinary name'() {
    const main = await load({
      'main.mjs': `import defer from './dep.mjs'; import { defer as other } from './dep.mjs'; export { defer, other };`,
      'dep.mjs': `export default 1; export const defer = 2;`,
    });
    assert.strictEqual(main.defer, 1);
    assert.strictEqual(main.other, 2);
    for (const source of [`import defer x from './a';`, `import defer { x } from './a';`, `import d\\u0065fer * as x from './a';`]) {
      const error = await load({ 'main.mjs': source }).catch(caught => caught);
      assert.strictEqual(error.name, 'SyntaxError', source);
    }
  },

  async 'vm callbacks learn the phase'() {
    const seen = [];
    const importModuleDynamically = (specifier, referrer, attributes, phase) => {
      seen.push([specifier, attributes.type, phase]);
      return import('node:os');
    };
    await new vm.Script(`import.defer('a', { with: { type: 'json' } })`, { importModuleDynamically }).runInThisContext();
    await new vm.Script(`import('b')`, { importModuleDynamically }).runInThisContext();
    assert.deepStrictEqual(seen, [['a', 'json', 'defer'], ['b', undefined, 'evaluation']]);
  },
};

(async () => {
  try {
    for (const [name, run] of Object.entries(tests)) {
      try {
        await run();
      } catch (error) {
        error.message = `${name}: ${error.message}`;
        throw error;
      }
    }
  } finally {
    fs.rmSync(root, { recursive: true, force: true });
  }
  console.log('import defer ok');
})();
