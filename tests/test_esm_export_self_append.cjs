// `x += y` has fast paths for locals, which must not skip the importers of an exported binding.
const assert = require('node:assert');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { pathToFileURL } = require('node:url');

const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'ant-export-append-'));
fs.writeFileSync(path.join(dir, 'source.mjs'), `
export let compound = 'a'; compound += '+';
export let binary = 'a'; binary = binary + '+';
export let template = 'a'; template = \`\${template}+\`;
export let number = 'a'; number += 1;
export let count = 1; count += 5;
export let loop = ''; for (let i = 0; i < 200; i++) loop += 'x';
export let block = 'a'; try { block += 'b'; } finally { block += 'c'; }
export var hoisted = 'a'; hoisted += '+';
let renamed = 'a'; renamed += '+';
export { renamed, renamed as alias };
export let later = 'a';
export function append() { later += '+'; }
`);
fs.writeFileSync(path.join(dir, 'reexport.mjs'), `export * from './source.mjs';`);
fs.writeFileSync(path.join(dir, 'main.mjs'), `
import { compound, binary, template, number, count, loop, block, hoisted, renamed, alias, later, append } from './reexport.mjs';
import * as ns from './source.mjs';
append();
append();
export const values = { compound, binary, template, number, count, loop: loop.length, block, hoisted, renamed, alias, later };
export const namespace = { compound: ns.compound, loop: ns.loop.length, alias: ns.alias, later: ns.later };
`);

import(pathToFileURL(path.join(dir, 'main.mjs')).href)
  .then(({ values, namespace }) => {
    assert.deepStrictEqual(values, {
      compound: 'a+', binary: 'a+', template: 'a+', number: 'a1', count: 6, loop: 200,
      block: 'abc', hoisted: 'a+', renamed: 'a+', alias: 'a+', later: 'a++'
    });
    assert.deepStrictEqual(namespace, { compound: 'a+', loop: 200, alias: 'a+', later: 'a++' });
    console.log('ok');
  })
  .finally(() => fs.rmSync(dir, { recursive: true, force: true }));
