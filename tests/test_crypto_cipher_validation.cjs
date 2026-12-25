const assert = require('node:assert/strict');
const crypto = require('node:crypto');

const hasCode = (code) => (error) => {
  assert.equal(error.code, code);
  return true;
};

const invalidKey = hasCode('ERR_CRYPTO_INVALID_KEYLEN');
const invalidIv = hasCode('ERR_CRYPTO_INVALID_IV');
const invalidTag = hasCode('ERR_CRYPTO_INVALID_AUTH_TAG');
const invalidState = hasCode('ERR_CRYPTO_INVALID_STATE');
const invalidType = hasCode('ERR_INVALID_ARG_TYPE');

const layouts = {
  'aes-128-cbc': [16, 16], 'aes-192-cbc': [24, 16], 'aes-256-cbc': [32, 16],
  'aes-128-ctr': [16, 16], 'aes-192-ctr': [24, 16], 'aes-256-ctr': [32, 16],
  'aes-128-ofb': [16, 16], 'aes-192-ofb': [24, 16], 'aes-256-ofb': [32, 16],
  'aes-128-ecb': [16, 0], 'aes-192-ecb': [24, 0], 'aes-256-ecb': [32, 0],
  'aes-128-gcm': [16, 12], 'aes-192-gcm': [24, 12], 'aes-256-gcm': [32, 12],
  'des-ede-cbc': [16, 8], 'des-ede3-cbc': [24, 8],
};
const available = crypto.getCiphers();

function keyAndIvLengths() {
  for (const [name, [keyLen, ivLen]] of Object.entries(layouts)) {
    if (!available.includes(name)) continue;
    const key = Buffer.alloc(keyLen, 1);
    const iv = ivLen ? Buffer.alloc(ivLen, 2) : null;

    for (const create of [crypto.createCipheriv, crypto.createDecipheriv]) {
      create(name, key, iv);
      for (const len of [0, 1, keyLen - 1, keyLen + 1, keyLen * 2])
        assert.throws(() => create(name, Buffer.alloc(len, 1), iv), invalidKey, `${name} key ${len}`);

      if (ivLen) {
        assert.throws(() => create(name, key, null), invalidIv, `${name} null iv`);
        assert.throws(() => create(name, key, Buffer.alloc(0)), invalidIv, `${name} empty iv`);
      }
      if (name.endsWith('-gcm')) for (const len of [1, 8, 16, 128]) create(name, key, Buffer.alloc(len, 2));
      else for (const len of [1, ivLen + 1, 32]) {
        assert.throws(() => create(name, key, Buffer.alloc(len, 2)), invalidIv, `${name} iv ${len}`);
      }
    }
  }

  const key = Buffer.alloc(16);
  assert.throws(() => crypto.createCipheriv('aes-128-cbc', key), invalidType);
  assert.throws(() => crypto.createCipheriv('aes-128-cbc', key, 5), invalidType);
  assert.throws(() => crypto.createCipheriv('aes-128-cbc', undefined, key), invalidType);
  assert.throws(() => crypto.createCipheriv('nope', key, key), hasCode('ERR_CRYPTO_UNKNOWN_CIPHER'));

  const text = crypto.createCipheriv('aes-128-cbc', '0123456789abcdef', '0123456789abcdef');
  assert.equal(text.final('hex'), 'ed47fee0545c3fa7dd070d44b86e98d9');
}

const key = Buffer.alloc(32, 1);
const iv = Buffer.alloc(12, 2);
const aad = Buffer.from('aad');
const encrypt = (options) => crypto.createCipheriv('aes-256-gcm', key, iv, options);
const decrypt = (options) => crypto.createDecipheriv('aes-256-gcm', key, iv, options);
const ciphertext = Buffer.from('74b3aa3b2f23', 'hex');
const fullTag = Buffer.from('ea188d0e0e41f02acde34ec6e11eef5a', 'hex');

function seal(options) {
  const cipher = encrypt(options);
  assert.equal(cipher.setAAD(aad), cipher);
  assert.deepEqual(Buffer.concat([cipher.update('secret'), cipher.final()]), ciphertext);
  return cipher.getAuthTag();
}

function open(tag, options, data = ciphertext) {
  const decipher = decrypt(options);
  decipher.setAAD(aad);
  if (tag) assert.equal(decipher.setAuthTag(tag), decipher);
  const text = decipher.update(data, undefined, 'utf8');
  return text + decipher.final('utf8');
}

function gcmTagLengths() {
  const padded = Buffer.concat([fullTag, Buffer.alloc(4)]);
  assert.deepEqual(seal(), fullTag);

  for (let len = 0; len <= 17; len++) {
    const tag = padded.subarray(0, len);
    const authTagLength = len;
    if (len === 4 || len === 8 || (len >= 12 && len <= 16)) {
      assert.deepEqual(seal({ authTagLength }), tag);
      assert.equal(open(tag), 'secret');
      assert.equal(open(tag, { authTagLength }), 'secret');
    } else {
      assert.throws(() => open(tag), invalidTag, `tag ${len}`);
      assert.throws(() => encrypt({ authTagLength }), invalidTag);
      assert.throws(() => decrypt({ authTagLength }), invalidTag);
    }
  }

  assert.throws(() => open(fullTag.subarray(0, 12), { authTagLength: 16 }), invalidTag);
  for (const authTagLength of [-1, 1.5, NaN, '16', 2 ** 32, {}])
    assert.throws(() => encrypt({ authTagLength }), hasCode('ERR_INVALID_ARG_VALUE'));
  for (const options of [null, {}, { authTagLength: null }]) assert.deepEqual(seal(options), fullTag);
}

function gcmAuthentication() {
  const failure = (error) => error.name === 'Error' && /unable to authenticate data/.test(error.message);
  assert.throws(() => open(null), failure);
  assert.throws(() => decrypt().final(), failure);
  assert.throws(() => open(Buffer.alloc(16)), failure);
  assert.throws(() => open(fullTag, undefined, Buffer.from('75b3aa3b2f23', 'hex')), failure);

  const decipher = decrypt();
  assert.throws(() => decipher.setAuthTag(Buffer.alloc(1)), invalidTag);
  decipher.setAAD('616164', { encoding: 'hex' });
  decipher.setAuthTag(fullTag.toString('hex'), 'hex');
  assert.throws(() => decipher.setAuthTag(fullTag), invalidState);
  assert.equal(decipher.update(ciphertext, undefined, 'utf8') + decipher.final('utf8'), 'secret');
}

function operationStates() {
  for (const name of ['aes-128-cbc', 'aes-128-ctr', 'aes-128-ecb']) {
    const nonce = name.endsWith('ecb') ? null : Buffer.alloc(16);
    for (const create of [crypto.createCipheriv, crypto.createDecipheriv]) {
      const make = () => create(name, Buffer.alloc(16), nonce);
      assert.throws(() => make().setAAD(Buffer.alloc(64)), invalidState);
    }
    assert.throws(() => crypto.createDecipheriv(name, Buffer.alloc(16), nonce).setAuthTag(fullTag), invalidState);
    const cipher = crypto.createCipheriv(name, Buffer.alloc(16), nonce);
    assert.throws(() => cipher.getAuthTag(), invalidState);
    cipher.final();
    assert.throws(() => cipher.getAuthTag(), invalidState);
  }

  assert.throws(() => encrypt().getAuthTag(), invalidState);
  for (const value of [undefined, null, 5, {}]) {
    assert.throws(() => encrypt().setAAD(value), invalidType);
    assert.throws(() => decrypt().setAuthTag(value), invalidType);
  }

  const started = encrypt();
  started.update('a');
  assert.throws(() => started.setAAD(aad), invalidState);
  started.final();
  for (const call of [() => started.setAAD(aad), () => started.setAutoPadding(), () => started.final()])
    assert.throws(call, invalidState);
}

keyAndIvLengths();
gcmTagLengths();
gcmAuthentication();
operationStates();

console.log('crypto:cipher:validation:ok');
