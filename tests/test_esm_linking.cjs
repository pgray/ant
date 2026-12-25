const assert = require('node:assert');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { pathToFileURL } = require('node:url');

const root = fs.mkdtempSync(path.join(os.tmpdir(), 'ant-esm-linking-'));
globalThis.log = [];

let count = 0;
async function load(files, entry = 'main.mjs') {
  const dir = path.join(root, String(count++));
  for (const [name, source] of Object.entries(files)) {
    fs.mkdirSync(path.dirname(path.join(dir, name)), { recursive: true });
    fs.writeFileSync(path.join(dir, name), source);
  }
  log.length = 0;
  return import(pathToFileURL(path.join(dir, entry)).href);
}

async function rejects(files, name, message, entry) {
  let error;
  try {
    await load(files, entry);
  } catch (caught) {
    error = caught;
  }
  assert.ok(error, `expected ${name} for ${files[entry ?? 'main.mjs']}`);
  assert.strictEqual(error.name, name, error.message);
  assert.match(error.message, message);
  return error;
}

const tests = {
  async 'missing names fail before anything evaluates'() {
    await rejects({
      'main.mjs': `import './side.mjs'; import { nope } from './dep.mjs'; log.push('main');`,
      'side.mjs': `log.push('side');`,
      'dep.mjs': `log.push('dep'); export const yes = 1;`,
    }, 'SyntaxError', /dep\.mjs' does not provide an export named 'nope'/);
    assert.deepStrictEqual(log, []);

    await rejects({
      'main.mjs': `import value from './dep.mjs';`,
      'dep.mjs': `export const yes = 1;`,
    }, 'SyntaxError', /does not provide an export named 'default'/);

    await rejects({
      'main.mjs': `export { nope } from './dep.mjs';`,
      'dep.mjs': `export const yes = 1;`,
    }, 'SyntaxError', /does not provide an export named 'nope'/);

    await rejects({
      'main.mjs': `import { value } from './star.mjs';`,
      'star.mjs': `export * from './dep.mjs';`,
      'dep.mjs': `export default 1;`,
    }, 'SyntaxError', /does not provide an export named 'value'/);

    await rejects({
      'main.mjs': `import def from './star.mjs';`,
      'star.mjs': `export * from './dep.mjs';`,
      'dep.mjs': `export default 1;`,
    }, 'SyntaxError', /does not provide an export named 'default'/);
  },

  async 'a missing file or a parse error stops evaluation too'() {
    await assert.rejects(load({ 'main.mjs': `import './side.mjs'; import './gone.mjs';`, 'side.mjs': `log.push('side');` }));
    assert.deepStrictEqual(log, []);
    await rejects({
      'main.mjs': `import './side.mjs'; import './bad.mjs';`,
      'side.mjs': `log.push('side');`,
      'bad.mjs': `let let = 1;`,
    }, 'SyntaxError', /./);
    assert.deepStrictEqual(log, []);
  },

  async 'conflicting star exports'() {
    const files = {
      'a.mjs': `export const shared = 'a'; export const own = 1;`,
      'b.mjs': `export const shared = 'b';`,
      'star.mjs': `export * from './a.mjs'; export * from './b.mjs';`,
    };
    await rejects({ ...files, 'main.mjs': `import { shared } from './star.mjs';` }, 'SyntaxError', /conflicting star exports for name 'shared'/);
    const { ns } = await load({ ...files, 'main.mjs': `import * as ns from './star.mjs'; export { ns };` });
    assert.deepStrictEqual(Object.keys(ns), ['own']);

    const same = await load({
      'main.mjs': `import { value } from './star.mjs'; export { value };`,
      'star.mjs': `export * from './one.mjs'; export * from './two.mjs';`,
      'one.mjs': `export { value } from './dep.mjs';`,
      'two.mjs': `export * from './dep.mjs';`,
      'dep.mjs': `export const value = 'same binding';`,
    });
    assert.strictEqual(same.value, 'same binding');

    const own = await load({ ...files, 'main.mjs': `export * from './star.mjs'; export const shared = 'mine';` });
    assert.strictEqual(own.shared, 'mine');
  },

  async 'exports stay live through every re-export'() {
    const { ns, star, direct, bump } = await load({
      'main.mjs': `
        import * as ns from './named.mjs'; import * as star from './star.mjs';
        import { renamed } from './named.mjs'; import { bump } from './dep.mjs';
        const direct = () => renamed;
        export { ns, star, direct, bump };`,
      'named.mjs': `export { count as renamed, count as default, fn } from './dep.mjs';`,
      'star.mjs': `export * from './named.mjs'; export * from './dep.mjs';`,
      'dep.mjs': `
        export let count = 0; export var late; export function fn() { return 'old'; }
        export function bump() {
          count++; [late] = [count * 10]; fn = () => 'new';
          for (count of [count + 1]); return count;
        }`,
    });
    assert.deepStrictEqual([ns.renamed, ns.default, star.renamed, star.count, star.late, direct(), ns.fn()], [0, 0, 0, 0, undefined, 0, 'old']);
    assert.strictEqual(bump(), 2);
    assert.deepStrictEqual([ns.renamed, ns.default, star.renamed, star.count, star.late, direct(), ns.fn()], [2, 2, 2, 2, 10, 2, 'new']);
    assert.deepStrictEqual(Object.keys(star), ['bump', 'count', 'fn', 'late', 'renamed']);
    assert.deepStrictEqual(Object.getOwnPropertyDescriptor(star, 'count'), { value: 2, writable: true, enumerable: true, configurable: false });
  },

  async 'imports are not initialized before their module runs'() {
    const result = await load({
      'main.mjs': `import { probe } from './b.mjs'; export { probe }; export let later = 'later'; export default class { static who = 'main' }; export function hoisted() { return 'hoisted'; }; export var plain = 1;`,
      'b.mjs': `
        import Main, { later, hoisted, plain } from './main.mjs'; import * as main from './main.mjs';
        const attempt = (fn) => { try { return fn(); } catch (error) { return error.name + ': ' + error.message; } };
        const early = [
          () => later, () => typeof later, () => Main, () => main.later, () => main.default,
          () => Object.keys(main), () => Object.getOwnPropertyDescriptor(main, 'later'),
          () => hoisted(), () => plain, () => 'later' in main, () => Reflect.ownKeys(main).length, () => delete main.nothing,
        ].map(attempt);
        export const probe = { early, now: () => [later, Main.who, main.later, Object.keys(main).length] };`,
    });
    const tdz = (name) => `ReferenceError: Cannot access '${name}' before initialization`;
    const early = result.probe.early.map((value) => typeof value === 'string' ? value.replace(/ReferenceError.*/, 'ReferenceError') : value);
    assert.match(result.probe.early[0], /^ReferenceError/);
    assert.strictEqual(tdz('later'), result.probe.early[0]);
    assert.deepStrictEqual(early, [
      'ReferenceError', 'ReferenceError', 'ReferenceError', 'ReferenceError', 'ReferenceError',
      'ReferenceError', 'ReferenceError', 'hoisted', undefined, true, 6, true,
    ]);
    assert.deepStrictEqual(result.probe.now(), ['later', 'main', 'later', 5]);
  },

  async 'a leaf on a cycle uses what its barrel re-exports'() {
    const { seen, now } = await load({
      'main.mjs': `import './index.mjs'; export * from './a.mjs';`,
      'index.mjs': `export { seen } from './a.mjs'; export { fn, Class, value, default as def } from './b.mjs'; export * as ns from './n.mjs'; export * from './s.mjs';`,
      'a.mjs': `import { fn, Class, value, def, ns, star, late } from './index.mjs';
        const probe = read => { try { return read(); } catch (error) { return error.name; } };
        const all = () => [() => fn(), () => typeof Class, () => value, () => def(), () => ns.f(), () => ns.k, () => star(), () => late].map(probe);
        export const seen = all(); export const now = () => all();`,
      'b.mjs': `export function fn() { return 'fn'; } export class Class {} export let value = 1; value += 1; export default function () { return 'def'; }`,
      'n.mjs': `export function f() { return 'f'; } export const k = 'k';`,
      's.mjs': `export function star() { return 'star'; } export const late = 'late';`,
    });
    const tdz = 'ReferenceError';
    assert.deepStrictEqual(seen, ['fn', tdz, tdz, 'def', 'f', tdz, 'star', tdz]);
    assert.deepStrictEqual(now(), ['fn', 'function', 2, 'def', 'f', 'k', 'star', 'late']);
  },

  async 'mutual recursion across a cycle'() {
    const { even, odd } = await load({
      'main.mjs': `import { odd } from './odd.mjs'; export function even(n) { return n === 0 || odd(n - 1); } export { odd };`,
      'odd.mjs': `import { even } from './main.mjs'; export function odd(n) { return n !== 0 && even(n - 1); } log.push(odd(3), even(3));`,
    });
    assert.deepStrictEqual([log, even(10), odd(10)], [[true, false], true, false]);

    const self = await load({ 'main.mjs': `import * as self from './main.mjs'; import { fn as same } from './main.mjs'; export function fn() { return 7; } export const value = self.fn() + same();` });
    assert.strictEqual(self.value, 14);
  },

  async 'default export names and hoisting'() {
    const names = await load({
      'main.mjs': ['fn', 'gen', 'cls', 'arrow', 'paren', 'named', 'anon', 'static'].map((name) => `export { default as ${name} } from './${name}.mjs';`).join('\n'),
      'fn.mjs': `import self from './fn.mjs'; if (self() !== 1) throw new Error('not hoisted'); export default function () { return 1; }`,
      'gen.mjs': `export default function* () {}`,
      'cls.mjs': `export default class {}`,
      'arrow.mjs': `export default () => {};`,
      'paren.mjs': `export default (function () {});`,
      'named.mjs': `export default function given() {}`,
      'anon.mjs': `export default (class {});`,
      'static.mjs': `export default class { static name() { return 'own'; } }`,
    });
    for (const key of ['fn', 'gen', 'cls', 'arrow', 'paren', 'anon']) assert.strictEqual(names[key].name, 'default', key);
    assert.strictEqual(names.named.name, 'given');
    assert.strictEqual(names.static.name(), 'own');

    const live = await load({ 'main.mjs': `export default function f() {} f = 2; export { v as default2 }; let v = 1; v = 3;` });
    assert.deepStrictEqual([live.default, live.default2], [2, 3]);
    const fixed = await load({ 'main.mjs': `let value = 1; export default value; value = 2;` });
    assert.strictEqual(fixed.default, 1);
    assert.strictEqual((await load({ 'main.mjs': `import u from './u.mjs'; export const kind = typeof u;`, 'u.mjs': `export default undefined;` })).kind, 'undefined');
  },

  async 'early errors'() {
    for (const source of [
      `export const a = 1; export { a };`, `export default 1; export default 2;`, `var x; export { x as default }; export default 1;`,
      `export { missing };`, `export { missing as other };`, `export * as a from './dep.mjs'; export const a = 1;`,
      `export { Array };`, `import { a } from './dep.mjs'; let a;`, `export { 'a' };`,
    ]) await rejects({ 'main.mjs': source, 'dep.mjs': `export const a = 1;` }, 'SyntaxError', /./);
  },

  async 'top-level await keeps dependency order'() {
    await load({
      'main.mjs': `import './a.mjs'; import './b.mjs'; import './c.mjs'; log.push('main');`,
      'a.mjs': `import './slow.mjs'; log.push('a');`,
      'b.mjs': `log.push('b1'); await 0; log.push('b2');`,
      'c.mjs': `log.push('c');`,
      'slow.mjs': `log.push('slow1'); await new Promise((resolve) => setTimeout(resolve, 5)); log.push('slow2');`,
    });
    assert.deepStrictEqual(log, ['slow1', 'b1', 'c', 'b2', 'slow2', 'a', 'main']);

    const cycle = await load({
      'main.mjs': `import { other } from './b.mjs'; log.push('main'); export const value = other + 1; export function late() { return value; }`,
      'b.mjs': `import { late } from './main.mjs'; await 0; log.push('b'); export const other = 1; export const call = () => late();`,
    });
    assert.deepStrictEqual([log, cycle.value], [['b', 'main'], 2]);
  },

  async 'evaluation errors are cached'() {
    const dir = path.join(root, 'cached');
    fs.mkdirSync(dir);
    fs.writeFileSync(path.join(dir, 'throws.mjs'), `globalThis.runs = (globalThis.runs ?? 0) + 1; throw { runs };`);
    fs.writeFileSync(path.join(dir, 'user.mjs'), `import './throws.mjs'; log.push('user');`);
    fs.writeFileSync(path.join(dir, 'later.mjs'), `await 0; throw new Error('later');`);
    log.length = 0;
    const attempt = (name) => import(pathToFileURL(path.join(dir, name)).href).then(() => assert.fail('must reject'), (error) => error);
    const first = await attempt('throws.mjs');
    assert.strictEqual(await attempt('throws.mjs'), first);
    assert.strictEqual(await attempt('user.mjs'), first);
    assert.deepStrictEqual([first.runs, runs, log], [1, 1, []]);
    const [one, two] = await Promise.all([attempt('later.mjs'), attempt('later.mjs')]);
    assert.strictEqual(one, two);
    assert.strictEqual(await attempt('later.mjs'), one);
  },

  async 'a failed link stays failed'() {
    const dir = path.join(root, 'retry');
    fs.mkdirSync(dir);
    fs.writeFileSync(path.join(dir, 'main.mjs'), `import { gone } from './dep.mjs'; globalThis.linkRuns = 'main';`);
    fs.writeFileSync(path.join(dir, 'dep.mjs'), `globalThis.linkRuns = 'dep';`);
    const url = pathToFileURL(path.join(dir, 'main.mjs')).href;
    await assert.rejects(import(url), { name: 'SyntaxError' });
    await assert.rejects(import(url), { name: 'SyntaxError' });
    assert.strictEqual(globalThis.linkRuns, undefined);
  },
};

const interop = {
  async 'names from CommonJS, JSON and built-ins'() {
    const { result } = await load({
      'main.mjs': `
        import cjs, { named } from './dep.cjs'; import { again } from './through.mjs'; import data from './data.json' with { type: 'json' };
        import fs, { readFileSync } from 'node:fs'; import * as all from './through.mjs';
        export const result = [named, cjs.named, again, data.key, fs.readFileSync === readFileSync, all.named];`,
      'through.mjs': `export * from './dep.cjs'; export { named as again } from './dep.cjs';`,
      'dep.cjs': `exports.named = 'cjs';`,
      'data.json': `{ "key": "json" }`,
    });
    assert.deepStrictEqual(result, ['cjs', 'cjs', 'cjs', 'json', true, 'cjs']);
  },

  async 'import() keeps the error of a CommonJS module, require() runs it again'() {
    const file = path.join(root, 'throws.cjs');
    fs.writeFileSync(file, `globalThis.throwRuns = (globalThis.throwRuns ?? 0) + 1; throw new Error('run ' + throwRuns);`);
    const first = await import(pathToFileURL(file).href).catch(error => error);
    assert.strictEqual(await import(pathToFileURL(file).href).catch(error => error), first);
    assert.strictEqual(globalThis.throwRuns, 1);
    assert.throws(() => require(file), error => error !== first);
    assert.strictEqual(globalThis.throwRuns, 2);
  },
};

const antOnly = {
  async 'type-only imports survive stripping'() {
    const { result } = await load({
      'main.ts': `
        import { Shape, make } from './shapes.ts'; import Props from './shapes.ts'; import { Named } from './named.js';
        export { Shape } from './shapes.ts'; export { Shape as Alias, make } from './shapes.ts';
        const shape: Shape = make(); let props: Props | Named | undefined;
        export const result = [shape.size, props];`,
      'shapes.ts': `export interface Shape { size: number } interface Props {} export type { Props as default }; export const make = (): Shape => ({ size: 3 });`,
      'named.js': `export const other = 1;`,
      'package.json': `{ "type": "module" }`,
    }, 'main.ts');
    assert.deepStrictEqual(result, [3, undefined]);

    await assert.rejects(load({
      'main.ts': `import { nothing } from './shapes.ts'; console.log(nothing);`,
      'shapes.ts': `export interface nothing {}`,
      'package.json': `{ "type": "module" }`,
    }, 'main.ts'), SyntaxError);
  },

  async 'lazy names on dynamic modules'() {
    const { ok, use } = await load({
      'main.mjs': `import { absent } from './dep.cjs'; import { alsoAbsent } from 'node:fs'; import { key } from './data.json'; export const ok = key; export const use = () => absent;`,
      'dep.cjs': `exports.named = 'cjs';`,
      'data.json': `{ "key": "json" }`,
    });
    assert.strictEqual(ok, 'json');
    assert.throws(use, SyntaxError);
  },
};

(async () => {
  const suite = process.versions.ant ? { ...tests, ...interop, ...antOnly } : { ...tests, ...interop };
  let failed = 0;
  for (const [name, run] of Object.entries(suite)) {
    try {
      await run();
    } catch (error) {
      failed++;
      console.error(`${name}: ${error.stack ?? error}`);
    }
  }
  fs.rmSync(root, { recursive: true, force: true });
  if (failed) process.exit(1);
  console.log('esm linking: ok');
})();
