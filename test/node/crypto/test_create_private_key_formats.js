// createPrivateKey({key, format, type}) and KeyObject.export() format coverage.
const crypto = require('node:crypto');
const assert = require('node:assert');

const { privateKey, publicKey } = crypto.generateKeyPairSync('rsa', {
  modulusLength: 1024,
});

const pkcs1Der = privateKey.export({ format: 'der', type: 'pkcs1' });
const pkcs8Der = privateKey.export({ format: 'der', type: 'pkcs8' });
const pkcs1Pem = privateKey.export({ format: 'pem', type: 'pkcs1' });
const pkcs8Pem = privateKey.export({ format: 'pem', type: 'pkcs8' });
const spkiDer = publicKey.export({ format: 'der', type: 'spki' });

assert.ok(pkcs1Der.length > 0 && pkcs8Der.length > 0, 'export produced empty DER');
assert.strictEqual(pkcs1Der[0], 0x30, 'pkcs1 DER must start with a SEQUENCE tag');
assert.strictEqual(spkiDer[0], 0x30, 'spki DER must start with a SEQUENCE tag');
assert.ok(typeof pkcs1Pem === 'string' && pkcs1Pem.includes('-----BEGIN'), 'pem export must be a string');

// PKCS#1 DER round-trip.
const fromPkcs1 = crypto.createPrivateKey({ key: pkcs1Der, format: 'der', type: 'pkcs1' });
assert.strictEqual(fromPkcs1.type, 'private');
assert.strictEqual(fromPkcs1.asymmetricKeyType, 'rsa');
assert.strictEqual(fromPkcs1.asymmetricKeyDetails.modulusLength, 1024);

// PKCS#8 DER round-trip.
const fromPkcs8 = crypto.createPrivateKey({ key: pkcs8Der, format: 'der', type: 'pkcs8' });
assert.strictEqual(fromPkcs8.type, 'private');

// PEM input with an explicit format.
const fromPem = crypto.createPrivateKey({ key: pkcs8Pem, format: 'pem', type: 'pkcs8' });
assert.strictEqual(fromPem.type, 'private');
const fromPkcs1Pem = crypto.createPrivateKey({ key: pkcs1Pem, format: 'pem', type: 'pkcs1' });
assert.strictEqual(fromPkcs1Pem.type, 'private');

// An explicit type must reject data in a different encoding.
assert.throws(
  () => crypto.createPrivateKey({ key: pkcs1Der, format: 'der', type: 'pkcs8' }),
  'pkcs8 type accepted pkcs1 data'
);

// Public keys.
const pub = crypto.createPublicKey({ key: spkiDer, format: 'der', type: 'spki' });
assert.strictEqual(pub.type, 'public');
assert.strictEqual(pub.asymmetricKeyDetails.modulusLength, 1024);

// privateDecrypt with RSA_NO_PADDING must return a full-modulus block.
const rawBlock = Buffer.alloc(128, 0);
rawBlock[0] = 0x00;
rawBlock[1] = 0x02;
rawBlock[127] = 0x41;
const encrypted = crypto.publicEncrypt(
  { key: publicKey, padding: crypto.constants.RSA_NO_PADDING },
  rawBlock
);
assert.strictEqual(encrypted.length, 128, 'RSA_NO_PADDING encrypt must produce a full block');
const decrypted = crypto.privateDecrypt(
  { key: privateKey, padding: crypto.constants.RSA_NO_PADDING },
  encrypted
);
assert.strictEqual(decrypted.length, 128, 'RSA_NO_PADDING decrypt must return a full block');
assert.ok(decrypted.equals(rawBlock), 'RSA_NO_PADDING round-trip mismatch');

console.log('OK: createPrivateKey/export formats + RSA_NO_PADDING');
