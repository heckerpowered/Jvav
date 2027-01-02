// Reference transcript computed solely with Node's OpenSSL operations.
// Noise rev. 34 KK, X25519, ChaChaPoly, SHA-256, no handshake payloads.
const {createHash, createPrivateKey, createPublicKey, diffieHellman, hkdfSync, createCipheriv} = require('node:crypto')
const empty = Buffer.alloc(0)
function key(start) {
    const seed = Buffer.from(Array.from({length: 32}, (_, i) => start + i))
    const der = Buffer.concat([Buffer.from('302e020100300506032b656e04220420', 'hex'), seed])
    const privateKey = createPrivateKey({key: der, type: 'pkcs8', format: 'der'})
    const publicKey = createPublicKey(privateKey)
    return {privateKey, publicKey, raw: publicKey.export({format: 'der', type: 'spki'}).subarray(-32)}
}

function encrypt(key, n, aad, data) {
    const nonce = Buffer.alloc(12)
    nonce.writeBigUInt64LE(BigInt(n), 4)
    const cipher = createCipheriv('chacha20-poly1305', key, nonce, {authTagLength: 16})
    cipher.setAAD(aad, {plaintextLength: data.length})
    return Buffer.concat([cipher.update(data), cipher.final(), cipher.getAuthTag()])
}

let chain = Buffer.from('Noise_KK_25519_ChaChaPoly_SHA256')
let hash = chain
function mix(data) {
    hash = createHash('sha256').update(hash).update(data).digest()
}
function agree(local, peer) {
    const input = diffieHellman({privateKey: local.privateKey, publicKey: peer.publicKey})
    const pair = Buffer.from(hkdfSync('sha256', input, chain, empty, 64))
    chain = pair.subarray(0, 32)
    return pair.subarray(32)
}

const initiator = key(0), responder = key(32), e1 = key(64), e2 = key(96)
mix(Buffer.from('v1/聊天'))
mix(initiator.raw)
mix(responder.raw)
mix(e1.raw)
agree(e1, responder)
const tag1 = encrypt(agree(initiator, responder), 0, hash, empty)
mix(tag1)
mix(e2.raw)
agree(e2, e1)
const tag2 = encrypt(agree(e2, initiator), 0, hash, empty)
mix(tag2)
const keys = Buffer.from(hkdfSync('sha256', empty, chain, empty, 64))
const transcript = createHash('sha256')
for (let i = 0; i < 258; i++) {
    const data = i === 0 ? empty : Buffer.from('你好，Jvav')
    transcript.update(encrypt(keys.subarray(0, 32), i, empty, data))
    transcript.update(encrypt(keys.subarray(32), i, empty, data))
}
process.stdout.write(Buffer.concat([e1.raw, tag1, e2.raw, tag2, hash, transcript.digest()]))
