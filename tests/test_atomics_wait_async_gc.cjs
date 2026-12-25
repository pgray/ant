const assert = require('node:assert');
const { Worker } = require('node:worker_threads');

const view = new Int32Array(new SharedArrayBuffer(4096));
const COUNT = 400;

const clearStack = (depth) => depth && clearStack(depth - 1);
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

// Fill the slots of anything collected with promises nobody resolves.
function churn(strays) {
  const kept = [];
  for (let i = 0; i < 40000; i++) {
    const stray = new Promise(() => {});
    stray.then((value) => strays.push(value));
    kept.push(stray);
  }
  return kept;
}

function wait(results, timeout) {
  for (let i = 0; i < COUNT; i++) {
    const { value } = Atomics.waitAsync(view, i, 0, timeout);
    value.then((result) => results.push(result));
  }
}

const all = (value) => new Array(COUNT).fill(value);

async function drain(results) {
  for (let i = 0; i < 200 && results.length < COUNT; i++) await sleep(5);
}

async function notified() {
  const results = [], strays = [];
  wait(results);
  clearStack(500);
  for (let i = 0; i < COUNT; i++) assert.strictEqual(Atomics.notify(view, i), 1);
  // settled but not delivered yet: neither woken nor counted again
  for (let i = 0; i < COUNT; i++) assert.strictEqual(Atomics.notify(view, i), 0);
  const kept = churn(strays);
  await drain(results);
  assert.deepStrictEqual(results, all('ok'));
  assert.deepStrictEqual(strays, []);
  return kept.length;
}

async function timedOut() {
  const results = [], strays = [];
  wait(results, 1);
  clearStack(500);
  const kept = churn(strays);
  await drain(results);
  assert.deepStrictEqual(results, all('timed-out'));
  assert.deepStrictEqual(strays, []);
  for (let i = 0; i < COUNT; i++) assert.strictEqual(Atomics.notify(view, i), 0);
  return kept.length;
}

async function notifyCount() {
  const order = [];
  for (let i = 0; i < 3; i++) Atomics.waitAsync(view, 0, 0).value.then(() => order.push(i));
  assert.strictEqual(Atomics.notify(view, 0, 1), 1);
  assert.strictEqual(Atomics.notify(view, 0, 1), 1);
  assert.strictEqual(Atomics.notify(view, 0, 5), 1);
  assert.strictEqual(Atomics.notify(view, 0), 0);
  await sleep(20);
  assert.strictEqual(order.length, 3);
}

// Workers terminated with waiters pending and settling, notified from here.
async function terminated() {
  const source = `
    const { workerData, parentPort } = require('node:worker_threads');
    const view = new Int32Array(workerData);
    for (let i = 0; i < 200; i++) Atomics.waitAsync(view, i, 0, i % 2 ? 5 : undefined).value.then(() => {});
    parentPort.postMessage('ready');
    setInterval(() => {}, 1000);
  `;
  for (let round = 0; round < 4; round++) {
    const worker = new Worker(source, { eval: true, workerData: view.buffer });
    await new Promise((resolve, reject) => {
      worker.once('message', resolve);
      worker.once('error', reject);
    });
    const exit = worker.terminate();
    for (let i = 0; i < 200; i++) Atomics.notify(view, i);
    await exit;
    for (let i = 0; i < 200; i++) assert.strictEqual(Atomics.notify(view, i), 0);
  }
}

(async () => {
  await notified();
  await timedOut();
  await notifyCount();
  await terminated();
  console.log('ok');
})().catch((error) => {
  console.error(error);
  process.exit(1);
});
