const assert = require('node:assert');

// bound length and name
const target = function () {};
const boundLength = value => {
  Object.defineProperty(target, 'length', { configurable: true, value });
  return target.bind(null, 1).length;
};
assert.strictEqual(boundLength(2 ** 40), 2 ** 40 - 1);
assert.strictEqual(boundLength(Infinity), Infinity);
assert.strictEqual(boundLength(-Infinity), 0);
assert.strictEqual(boundLength(3.7), 2);
assert.strictEqual(boundLength('5'), 0);
Object.defineProperty(target, 'length', { configurable: true, get: () => 4 });
assert.strictEqual(target.bind(null, 1).length, 3);
Object.defineProperty(target, 'name', { configurable: true, get() { throw new RangeError('name'); } });
assert.throws(() => target.bind(), RangeError);

// there is one %ThrowTypeError%
const thrower = Object.getOwnPropertyDescriptor(Function.prototype, 'caller');
const strictArgs = (function () { 'use strict'; return arguments; })();
const callee = Object.getOwnPropertyDescriptor(strictArgs, 'callee');
assert.strictEqual(thrower.get, thrower.set);
assert.strictEqual(thrower.get, callee.get);
assert.strictEqual(Object.getOwnPropertyDescriptor(Function.prototype, 'arguments').get, callee.get);
assert.strictEqual(Object.isFrozen(callee.get), true);
assert.throws(() => (() => {}).caller, TypeError);
assert.strictEqual((function () {}).caller, null);

// revocation functions are anonymous
const { revoke } = Proxy.revocable({}, {});
assert.deepStrictEqual([revoke.length, revoke.name], [0, '']);
assert.deepStrictEqual(Reflect.ownKeys(Function).slice(0, 2), ['length', 'name']);
assert.deepStrictEqual(Reflect.ownKeys(Proxy).slice(0, 2), ['length', 'name']);

// OrdinaryHasInstance runs a "prototype" accessor
{
  const { get } = Object.getOwnPropertyDescriptor({ get f() { return 1; } }, 'f');
  Object.defineProperty(get, 'prototype', { get() { throw new RangeError('prototype'); } });
  assert.throws(() => get[Symbol.hasInstance]({}), RangeError);
}

console.log('function intrinsics ok');
