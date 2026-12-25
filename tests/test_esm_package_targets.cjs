const assert = require('node:assert');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { createRequire } = require('node:module');

const root = fs.realpathSync(fs.mkdtempSync(path.join(os.tmpdir(), 'ant-package-targets-')));
process.on('exit', () => fs.rmSync(root, { recursive: true, force: true }));

function write(file, source) {
  const target = path.join(root, file);
  fs.mkdirSync(path.dirname(target), { recursive: true });
  fs.writeFileSync(target, typeof source === 'string' ? source : JSON.stringify(source));
  return target;
}

function pkg(name, manifest, files = {}) {
  write(`node_modules/${name}/package.json`, { name, ...manifest });
  for (const [file, source] of Object.entries(files)) write(`node_modules/${name}/${file}`, source);
}

write('secret.cjs', 'module.exports = "secret";');
write('node_modules/secret/index.js', 'module.exports = "secret package";');
write('package.json', {
  name: 'app',
  imports: {
    '#dep': 'dual',
    '#dep/*': 'dual/*',
    '#builtin': 'fs',
    '#own': './own.cjs',
    '#own/*': './own/*.cjs',
    '#escape': './../secret.cjs',
    '#parent': '../secret.cjs',
    '#absolute': '/secret.cjs',
    '#url': 'https://example.invalid/x.js',
    '#blocked': { node: null, default: './own.cjs' },
    '#skipped': { unknown: null, default: './own.cjs' },
  },
});
write('own.cjs', 'module.exports = "own";');
write('own/a.cjs', 'module.exports = "own a";');

pkg('dual', {
  exports: {
    '.': { import: './index.mjs', require: './index.cjs' },
    './sub': { import: './index.mjs', require: './index.cjs' },
  },
}, {
  'index.mjs': 'export default "import";',
  'index.cjs': 'module.exports = "require";',
});

pkg('evil', {
  exports: {
    './dots': './../secret/index.js',
    './deep': './lib/../../secret/index.js',
    './encoded': './lib/%2e%2e/%2E./secret/index.js',
    './backslash': './lib\\..\\..\\secret\\index.js',
    './nested': './node_modules/secret/index.js',
    './upper': './NODE_MODULES/secret/index.js',
    './bare': 'secret',
    './parent': '../secret/index.js',
    './number': 1,
    './lib/*': './lib/*',
    './fallback': ['./../secret/index.js', './lib/ok.js'],
    './nulls': [null, './lib/ok.js'],
  },
}, { 'lib/ok.js': 'module.exports = "ok";' });

pkg('gated', {
  exports: {
    '.': './lib/index.js',
    './lib/*': './lib/*',
    './lib/private/*': null,
    './lib/internal.js': null,
    './cond': { require: null, import: null, default: './lib/index.js' },
    './nested': { node: { unknown: './missing.js' }, default: './lib/index.js' },
    './missing': './lib/missing.js',
    './twice/*': './lib/*/*.js',
  },
}, {
  'lib/index.js': 'module.exports = "index";',
  'lib/internal.js': 'module.exports = "internal";',
  'lib/private/a.js': 'module.exports = "private";',
  'lib/x/x.js': 'module.exports = "twice";',
});

pkg('mixed', { exports: { '.': './index.js', import: './index.js' } }, { 'index.js': '' });
pkg('nullish', { exports: null }, { 'index.js': 'module.exports = "nullish";' });
pkg('nomain', { exports: { './x': './x.js' } }, { 'x.js': 'module.exports = "x";' });

const parent = write('entry.cjs', '');
const load = createRequire(parent);
const importer = write('entry.mjs', 'export default specifier => import(specifier);');

const NOT_EXPORTED = 'ERR_PACKAGE_PATH_NOT_EXPORTED';
const NOT_DEFINED = 'ERR_PACKAGE_IMPORT_NOT_DEFINED';
const BAD_TARGET = 'ERR_INVALID_PACKAGE_TARGET';
const BAD_SPECIFIER = 'ERR_INVALID_MODULE_SPECIFIER';

const cases = [
  ['#dep', 'import', 'require'],
  ['#dep/sub', 'import', 'require'],
  ['#own', 'own'],
  ['#own/a', 'own a'],
  ['#skipped', 'own'],
  ['evil/fallback', 'ok'],
  ['evil/nulls', 'ok'],
  ['evil/lib/ok.js', 'ok'],
  ['gated', 'index'],
  ['gated/lib/index.js', 'index'],
  ['gated/nested', 'index'],
  ['gated/twice/x', 'twice'],
  ['nullish', 'nullish'],

  ['#escape', { code: BAD_TARGET }],
  ['#parent', { code: BAD_TARGET }],
  ['#absolute', { code: BAD_TARGET }],
  ['#url', { code: BAD_TARGET }],
  ['#blocked', { code: NOT_DEFINED, name: 'TypeError' }],
  ['#nope', { code: NOT_DEFINED, name: 'TypeError' }],
  ['#own/../../secret', { code: BAD_SPECIFIER, name: 'TypeError' }],
  ['evil/dots', { code: BAD_TARGET }],
  ['evil/deep', { code: BAD_TARGET }],
  ['evil/encoded', { code: BAD_TARGET }],
  ['evil/backslash', { code: BAD_TARGET }],
  ['evil/nested', { code: BAD_TARGET }],
  ['evil/upper', { code: BAD_TARGET }],
  ['evil/bare', { code: BAD_TARGET, message: 'targets must start with "./"' }],
  ['evil/parent', { code: BAD_TARGET }],
  ['evil/number', { code: BAD_TARGET }],
  ['evil/lib/../../secret/index.js', { code: BAD_SPECIFIER, name: 'TypeError' }],
  ['evil/lib/node_modules/x.js', { code: BAD_SPECIFIER, name: 'TypeError' }],
  ['gated/lib/private/a.js', { code: NOT_EXPORTED }],
  ['gated/lib/internal.js', { code: NOT_EXPORTED }],
  ['gated/cond', { code: NOT_EXPORTED }],
  ['gated/absent', { code: NOT_EXPORTED, message: `Package subpath './absent' is not defined by "exports" in ` }],
  ['gated/missing', { code: 'ERR_MODULE_NOT_FOUND' }, { code: 'MODULE_NOT_FOUND' }],
  ['nomain', { code: NOT_EXPORTED, message: 'No "exports" main defined in ' }],
  ['mixed', { code: 'ERR_INVALID_PACKAGE_CONFIG' }],
];

function check(label, expected, outcome) {
  if (typeof expected === 'string') {
    assert.strictEqual(outcome.error, undefined, `${label}: ${outcome.error}`);
    assert.strictEqual(outcome.value, expected, label);
    return;
  }
  assert.ok(outcome.error, `${label} should fail, got ${outcome.value}`);
  assert.strictEqual(outcome.error.code, expected.code, `${label}: ${outcome.error}`);
  assert.strictEqual(outcome.error.name, expected.name ?? 'Error', label);
  if (expected.message) assert.ok(outcome.error.message.includes(expected.message), `${label}: ${outcome.error.message}`);
}

(async () => {
  const { default: importFrom } = await import(importer);
  for (const [specifier, imported, required = imported] of cases) {
    const viaRequire = {};
    try { viaRequire.value = load(specifier); } catch (error) { viaRequire.error = error; }
    check(`require ${specifier}`, required, viaRequire);

    const viaImport = {};
    try { viaImport.value = (await importFrom(specifier)).default; } catch (error) { viaImport.error = error; }
    check(`import ${specifier}`, imported, viaImport);
  }

  assert.strictEqual(typeof load('#builtin').readFileSync, 'function');
  assert.strictEqual(typeof (await importFrom('#builtin')).readFileSync, 'function');
  console.log('ok');
})().catch(error => {
  console.error(error);
  process.exit(1);
});
