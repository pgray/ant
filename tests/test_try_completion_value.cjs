const assert = require('node:assert');

// `finally` does not replace the completion value
for (const [source, value] of [
  ['1; try { 2 } finally { 3 }', 2],
  ['1; try { throw 1 } catch { 4 } finally { 3 }', 4],
  ['1; try { throw 1 } catch { } finally { 3 }', undefined],
  ['try { 1; throw 1 } catch { }', undefined],
  ['do { try { 5; continue } finally { 6 } } while (0)', 5],
  ['l: try { 1 } finally { 7; break l }', 7],
]) assert.strictEqual((0, eval)(source), value, source);

console.log('ok');
