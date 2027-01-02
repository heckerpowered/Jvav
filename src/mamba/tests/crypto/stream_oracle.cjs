// Independent reference for the Jvav stream profiles using local Node/OpenSSL only.
const crypto = require('node:crypto')
function reference(algorithm, key, header, data, aad) {
    const isAES = algorithm.startsWith('aes')
    const hkdf = (ikm, salt, info, n) => Buffer.from(crypto.hkdfSync('sha256', ikm, salt, info, n))
    const nonce = Buffer.alloc(12)
    if (isAES) {
        if (header[0] !== key.length + 8) throw new Error('header size')
        key = hkdf(key, header.subarray(1, 1 + key.length), aad, key.length)
        header.copy(nonce, 0, key.length + 1)
    } else {
        const info = crypto.createHash('sha256').update('Jvav ChaCha20-Poly1305 stream v1').update(aad).digest()
        const fileKey = hkdf(key, header.subarray(0, 16), info, 16)
        key = hkdf(fileKey, header.subarray(16), 'payload', 32)
    }
    const parts = [header]
    let count = 0
    do {
        const size = isAES ? 4080 - (count === 0 ? header.length : 0) : 65536
        const chunk = data.subarray(0, size)
        data = data.subarray(chunk.length)
        nonce.writeUInt32BE(count++, 7)
        nonce[11] = data.length ? 0 : 1
        const writer = crypto.createCipheriv(algorithm, key, nonce, { authTagLength: 16 })
        parts.push(writer.update(chunk), writer.final(), writer.getAuthTag())
    } while (data.length)
    return Buffer.concat(parts)
}

const fixtures = JSON.parse(require('node:fs').readFileSync(0, 'utf8'))
let checked = 0
for (const [size, op, kem, encoded, length] of fixtures) {
    const algorithm = op === 0 ? 'aes-' + (size * 8) + '-gcm' : 'chacha20-poly1305'
    let wire = Buffer.from(encoded, 'hex')
    let key = Buffer.from(Array.from({length: size}, (_, i) => i))
    const data = Buffer.alloc(length)
    let aad = Buffer.from('file\0label')
    if (kem === 0) {
        for (let i = 0; i < length; ++i) data[i] = i & 255
    } else {
        if (!crypto.decapsulate) continue
        const [id, ctSize, pkSize] = {512: [1, 768, 800], 768: [2, 1088, 1184], 1024: [3, 1568, 1568]}[kem]
        // PKCS#8 private key containing only a 64-byte all-zero test seed.
        const prefix = Buffer.from('3054020100300b060960864801650304040' + id + '04428040', 'hex')
        const privateKey = crypto.createPrivateKey({key: Buffer.concat([prefix, Buffer.alloc(64)]), format: 'der', type: 'pkcs8'})
        const publicKey = crypto.createPublicKey(privateKey).export({format: 'der', type: 'spki'}).subarray(-pkSize)
        const encapsulation = wire.subarray(0, ctSize)
        wire = wire.subarray(ctSize)
        const label = 'Jvav hybrid stream v1ML-KEM-' + kem + (op === 0 ? 'AES-256-GCM' : 'ChaCha20-Poly1305')
        const info = crypto.createHash('sha256').update(label).update(encapsulation).update(publicKey).digest()
        key = Buffer.from(crypto.hkdfSync('sha256', crypto.decapsulate(privateKey, encapsulation), Buffer.alloc(0), info, 32))
        data[length - 1] = 1
        aad = Buffer.from('document')
    }
    const header = wire.subarray(0, op === 0 ? size + 8 : 32)
    const expected = reference(algorithm, key, header, data, aad)
    if (!wire.equals(expected)) throw new Error('Stream mismatch ' + [algorithm, kem, length])
    ++checked
}
console.log('Node/OpenSSL stream comparisons passed for ' + checked + ' of ' + fixtures.length + ' fixtures')
