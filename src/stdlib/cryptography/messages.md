# Signed encrypted messages

Use [`std.cryptography.messages`](messages.jvav) for a sequence of application messages to one or more recipients on hosted native targets. The sender signs each encrypted packet with Ed25519. Each recipient authenticates the sender and keeps its own replay window. The format is specific to Jvav. For an authenticated network connection, use the [TLS client](../network/README.md).

## Send and receive

The example keeps both parties in one process so the trusted public keys and stream identifier are available directly.

```jvav
import std.cryptography
import std.cryptography.messages
import std.memory.buffer

fun read_message(): string {
    val signer = try ed25519.create()
    val recipient = try hybrid_encryption.create()
    val sender = try message_sender.create(signer)
    val receiver = try message_receiver.create(recipient, try signer.public_key(), sender.stream_id())
    val aad = "orders/v1".to_utf8()
    val packet = try sender.encrypt(recipient.public_key, "order 42", aad)
    val plaintext = try receiver.decrypt(packet, aad)
    return try plaintext.to_utf8()
}
```

Before exchanging packets across processes, authenticate the recipient's [hybrid public key and suite](README.md#public-key-encryption) and the sender's 32-byte Ed25519 public key. Use a dedicated signing key for this protocol. Share the sender's fresh 32-byte `stream_id()` with every recipient through an authenticated setup that rejects old stream identifiers. For example, pin it during a fresh authenticated connection. A replayable setup message would allow old packets to become acceptable again.

Keep one `message_sender` for the stream and one `message_receiver` for each recipient and sender pair in the stream. The receiver copies both pins at creation and retains the recipient key pair. The sender retains its signing key. Keep these keys and the input arrays unchanged during use. Clearing the signing or decryption key disables further operations that need that key. Previously obtained public keys remain usable.

Send the complete returned `byte[]`. The optional associated data (`aad`) defaults to empty bytes. Provide exactly the same bytes at both ends. Use it to bind public application context, such as a message type or resource identifier. The result of `decrypt` is a [`secret_bytes`](bytes.jvav) whose last owner wipes the shared storage. Converting it to a string creates an independent copy.

## Share one packet

Import `std.collections` for a vector of 1–255 distinct recipient public keys. Each can use its own supported hybrid suite. Pass the resulting packet unchanged to both recipients.

```jvav
import std.collections
import std.cryptography
import std.cryptography.messages

fun send_both(sender: message_sender, alice: hybrid_public_key, bob: hybrid_public_key, data: byte[]): byte[] {
    val recipients = vector<hybrid_public_key>()
    recipients.push_back(alice)
    recipients.push_back(bob)
    return try sender.encrypt(recipients, data)
}
```

The sender encrypts the body once with a fresh 32-byte AES key. Each recipient gets a separate [hybrid packet](README.md#jvav-hybrid-packet-version-1) containing that key. Every recipient can read the same plaintext and share it with others. The packet exposes its length, sequence number, recipient count, stable recipient public key fingerprints, wrapping suites and a digest of the external context. Treat associated data as public. Compromise of any recipient private key can expose recorded packets for that recipient. Ed25519 supplies classical sender authentication.

## Replay and failure handling

The first sequence number is 1. Numbers are shared across all recipients and associated data on the stream. A failed encryption can leave a gap. A receiver accepts an unseen number up to 63 positions behind its highest accepted number. Older and duplicate numbers are rejected. A larger authenticated number advances the window only after the signature, local key packet and body tag have all passed. The window follows the [sliding-window pattern in RFC 4303 §3.4.3](https://www.rfc-editor.org/rfc/rfc4303.html#section-3.4.3). It provides no clock-based expiry or delivery guarantee.

Copies of a receiver reference share its window. Creating another receiver starts with empty history. If a restart loses that history, establish a fresh stream before receiving further messages. Keep separate streams for independent traffic whose sequence gaps could exceed the window.

| Error | Handling |
| --- | --- |
| `authentication_failed` | Discard the packet. This includes malformed framing, unexpected sender or stream, missing recipient, mismatched associated data, failed authentication and replay. The receive window is unchanged. |
| `invalid_key` | Check local key material, cleared aliases and duplicate recipient keys. |
| `invalid_length` | Check the stream identifier length, recipient count and packet size. Start a new stream if the unsigned 64-bit sender sequence is exhausted. |
| `invalid_argument` | Serialize calls to encrypt on one sender or decrypt on one receiver. Overlapping calls are rejected. |
| `random_failed` | No packet was produced. Retry only once the system random source is available. |

## Packet version 1

Integers are unsigned and big-endian. Text in the specification denotes UTF-8 bytes without a terminator. The complete packet must fit in a `byte[]` of at most 2,147,483,647 bytes. Apply an application-specific transport size limit before buffering.

| Field in wire order | Encoding |
| --- | --- |
| Domain and version | The 19 bytes of `Jvav signed message` followed by one byte equal to 1 |
| Context | SHA-256 of `Jvav message context` concatenated with the 32-byte signing public key, 32-byte stream identifier and external associated data |
| Sequence | 8 bytes, nonzero |
| Recipient count | 1 byte, nonzero |
| Recipient directory | One 32-byte SHA-256 digest of the raw ML-KEM public key per recipient, in caller order |
| Encrypted keys | For each directory entry, a 2-byte length followed by that recipient's hybrid version 1 packet containing the 32-byte content key |
| Body | 12-byte random nonce, AES-256-GCM ciphertext of the original byte length, 16-byte tag |
| Signature | 64-byte [Ed25519](https://www.rfc-editor.org/rfc/rfc8032.html#section-5.1) signature on all preceding packet bytes |

The associated data for each encrypted key is SHA-256 of the packet prefix through the entire recipient directory. The associated data for the body is the complete prefix through all encrypted keys, including their lengths. The signature uses the original bytes from the domain through the body tag. The receiver selects its key by fingerprint and checks the hybrid suite against its local configuration.
