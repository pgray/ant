const assert = require('node:assert');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { pathToFileURL } = require('node:url');

if (typeof WebAssembly === 'undefined') {
  console.log('skipped: built without WebAssembly');
  process.exit(0);
}

const root = fs.mkdtempSync(path.join(os.tmpdir(), 'ant-esm-source-'));
// (module (func (export "add") (param i32 i32) (result i32) local.get 0 local.get 1 i32.add))
const add = Buffer.from('0061736d0100000001070160027f7f017f030201000707010361646400000a09010700200020016a0b', 'hex');

let count = 0;
async function load(files) {
  const dir = path.join(root, String(count++));
  fs.mkdirSync(dir);
  for (const [name, source] of Object.entries(files)) fs.writeFileSync(path.join(dir, name), source);
  return import(pathToFileURL(path.join(dir, 'main.mjs')).href);
}

const tests = {
  async 'the source of a .wasm file is a WebAssembly.Module'() {
    const main = await load({
      'main.mjs': `import source add from './add.wasm'; import { add as same } from './again.mjs'; import * as again from './again.mjs';
        export { add, same, again }; export const load = () => import.source('./add.wasm');`,
      'again.mjs': `import source add from './add.wasm'; export { add };`,
      'add.wasm': add,
    });
    assert.ok(main.add instanceof WebAssembly.Module);
    assert.strictEqual(main.same, main.add);
    assert.strictEqual(main.again.add, main.add);
    assert.strictEqual(await main.load(), main.add);
    assert.deepStrictEqual(WebAssembly.Module.exports(main.add), [{ name: 'add', kind: 'function' }]);
    assert.strictEqual(new WebAssembly.Instance(main.add).exports.add(2, 3), 5);
  },

  async 'data URLs'() {
    const main = await load({ 'main.mjs': `import source empty from 'data:application/wasm;base64,AGFzbQEAAAA='; export { empty };` });
    assert.ok(main.empty instanceof WebAssembly.Module);
  },

  async 'modules without a source fail before anything runs'() {
    for (const [name, expected, code] of [
      ['dep.mjs', 'SyntaxError', 'ERR_SOURCE_PHASE_NOT_DEFINED'],
      ['bad.wasm', 'CompileError', undefined],
      ['missing.wasm', 'Error', 'ERR_MODULE_NOT_FOUND'],
    ]) {
      const error = await load({
        'main.mjs': `import './side.mjs'; import source x from './${name}';`,
        'side.mjs': `globalThis.ran = true;`,
        'dep.mjs': `globalThis.ran = true;`,
        'bad.wasm': 'nope',
      }).catch(caught => caught);
      assert.strictEqual(error.name, expected, `${name}: ${error.message}`);
      assert.strictEqual(error.code, code);
      assert.strictEqual(globalThis.ran, undefined);
    }
  },

  async 'source and from stay ordinary names'() {
    const dep = `export default 1; export const source = 2;`;
    const main = await load({
      'main.mjs': `import source from './dep.mjs'; import { source as named } from './dep.mjs';
        import source from from './empty.wasm'; import source source2 from './empty.wasm'; export { source, named, from, source2 };`,
      'dep.mjs': dep,
      'empty.wasm': Buffer.from('0061736d01000000', 'hex'),
    });
    assert.strictEqual(main.source, 1);
    assert.strictEqual(main.named, 2);
    assert.ok(main.from instanceof WebAssembly.Module);
    assert.strictEqual(main.source2, main.from);

    for (const source of [
      `import source x, { source } from './dep.mjs';`,
      `import source { source } from './dep.mjs';`,
      `import source * as x from './dep.mjs';`,
      `import s\\u006furce x from './dep.mjs';`,
    ]) {
      const error = await load({ 'main.mjs': source, 'dep.mjs': dep }).catch(caught => caught);
      assert.strictEqual(error.name, 'SyntaxError', source);
      assert.strictEqual(error.code, undefined, source);
    }
  },

  '%AbstractModuleSource%'() {
    const Abstract = Object.getPrototypeOf(WebAssembly.Module);
    assert.strictEqual(Abstract.name, 'AbstractModuleSource');
    assert.strictEqual(Object.getPrototypeOf(WebAssembly.Module.prototype), Abstract.prototype);
    assert.throws(() => new Abstract(), TypeError);
    const { get } = Object.getOwnPropertyDescriptor(Abstract.prototype, Symbol.toStringTag);
    assert.strictEqual(get.call(new WebAssembly.Module(add)), 'WebAssembly.Module');
    assert.strictEqual(get.call(Abstract.prototype), undefined);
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
  console.log('import source ok');
})();
