// Independent local Node/OpenSSL encoder and decoder for the Jvav message test.
const assert = require('node:assert/strict')
const crypto = require('node:crypto')
if (!crypto.encapsulate || !crypto.decapsulate) process.exit(0)

const concat = (...items) => Buffer.concat(items)
const hash = (...items) => crypto.createHash('sha256').update(concat(...items)).digest()
const bytes = (...items) => Buffer.from(items)
const key = (prefix, size) => crypto.createPrivateKey({
    key: concat(Buffer.from(prefix, 'hex'), Buffer.alloc(size)), format: 'der', type: 'pkcs8'
})
const raw = (pub, size) => pub.export({format: 'der', type: 'spki'}).subarray(-size)
const signer = key('302e020100300506032b657004220420', 32)
const sender = crypto.createPublicKey(signer)
const recipients = [[1, 800, 768, 2], [2, 1184, 1088, 1], [3, 1568, 1568, 1]].map(([id, size, kem, cipher]) => {
    const secret = key('3054020100300b060960864801650304040' + id + '04428040', 64)
    const pub = crypto.createPublicKey(secret)
    const encoded = raw(pub, size)
    const algorithm = cipher === 1 ? 'aes-256-gcm' : 'chacha20-poly1305'
    return {secret, pub, encoded, kem, algorithm, suite: bytes(1, id, cipher)}
})
const plaintext = Buffer.from('00ff10cafe01', 'hex')

function header(stream, sequence) {
    const context = hash(Buffer.from('Jvav message context'), raw(sender, 32), stream, Buffer.from('app\0context'))
    const counter = Buffer.alloc(8)
    counter.writeBigUInt64BE(sequence)
    return concat(Buffer.from('Jvav signed message'), bytes(1), context, counter, bytes(3), ...recipients.map(r => hash(r.encoded)))
}

function derive(recipient, ciphertext, sharedKey) {
    const info = hash(Buffer.from('Jvav hybrid_encryption'), recipient.suite, ciphertext, recipient.encoded)
    return Buffer.from(crypto.hkdfSync('sha256', sharedKey, Buffer.alloc(0), info, 32))
}

function open(algorithm, key, data, aad) {
    const cipher = crypto.createDecipheriv(algorithm, key, data.subarray(0, 12), {authTagLength: 16})
    cipher.setAAD(aad)
    cipher.setAuthTag(data.subarray(-16))
    return concat(cipher.update(data.subarray(12, -16)), cipher.final())
}

function seal(algorithm, key, data, aad) {
    const nonce = crypto.randomBytes(12)
    const cipher = crypto.createCipheriv(algorithm, key, nonce, {authTagLength: 16})
    cipher.setAAD(aad)
    return concat(nonce, cipher.update(data), cipher.final(), cipher.getAuthTag())
}

function receive(fixture) {
    const expected = header(fixture.subarray(0, 32), 1n)
    const data = fixture.subarray(32, -64)
    assert(crypto.verify(null, data, sender, fixture.subarray(-64)))
    assert.deepEqual(data.subarray(0, expected.length), expected)
    let offset = expected.length
    const keys = recipients.map(r => {
        const length = data.readUInt16BE(offset)
        assert.equal(length, r.kem + 63)
        const wrapped = data.subarray(offset + 2, offset + 2 + length)
        offset += 2 + length
        assert.deepEqual(wrapped.subarray(0, 3), r.suite)
        const ct = wrapped.subarray(3, 3 + r.kem)
        const kek = derive(r, ct, crypto.decapsulate(r.secret, ct))
        return open(r.algorithm, kek, wrapped.subarray(3 + r.kem), hash(expected))
    })
    for (const cek of keys) {
        assert.equal(cek.length, 32)
        assert.deepEqual(open('aes-256-gcm', cek, data.subarray(offset), data.subarray(0, offset)), plaintext)
    }
}

function send() {
    const stream = crypto.randomBytes(32)
    const prefix = header(stream, 0xffffffffffffffffn)
    const cek = crypto.randomBytes(32)
    const wrapped = recipients.map(r => {
        const {ciphertext, sharedKey} = crypto.encapsulate(r.pub)
        const kek = derive(r, ciphertext, sharedKey)
        const packet = concat(r.suite, ciphertext, seal(r.algorithm, kek, cek, hash(prefix)))
        const length = Buffer.alloc(2)
        length.writeUInt16BE(packet.length)
        return concat(length, packet)
    })
    const aad = concat(prefix, ...wrapped)
    const data = concat(aad, seal('aes-256-gcm', cek, plaintext, aad))
    return concat(stream, data, crypto.sign(null, data, signer))
}

receive(require('node:fs').readFileSync(0))
process.stdout.write(send())
