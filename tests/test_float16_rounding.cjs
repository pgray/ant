// Doubles convert to Float16 in one step. Going through Float32 rounds twice.
const assert = require('assert');

const array = new Float16Array(1);
const view = new DataView(new ArrayBuffer(2));
const cases = [
  [1.00048828125, 1], // halfway, ties to even
  [1.0004882812500002, 1.0009765625],
  [1.00146484375, 1.001953125],
  [1.0014648437499998, 1.0009765625],
  [65519.99999999999, 65504],
  [65520, Infinity],
  [-65520, -Infinity],
  [2.980232238769531e-8, 0], // half of the smallest subnormal
  [2.980232238769532e-8, 5.960464477539063e-8],
  [0.00006103515624999999, 0.00006103515625],
  [-0, -0],
  [NaN, NaN],
  [5e-324, 0],
  [1.7976931348623157e308, Infinity],
];
for (const [input, expected] of cases) {
  array[0] = input;
  view.setFloat16(0, input);
  assert(Object.is(array[0], expected), `Float16Array ${input}: ${array[0]}`);
  assert(Object.is(view.getFloat16(0), expected), `setFloat16 ${input}: ${view.getFloat16(0)}`);
  assert(Object.is(Math.f16round(input), expected), `f16round ${input}: ${Math.f16round(input)}`);
}

console.log('ok');
