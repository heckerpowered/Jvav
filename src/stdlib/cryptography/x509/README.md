# X.509 certificates and PKCS #10 requests

Import `std.cryptography` and `std.cryptography.x509` on hosted native targets. This example creates a local issuing authority, verifies a signed request, issues a server certificate and checks it against an independent root bundle. The example keeps both keys in one process. A real requester sends only the CSR to the issuer.

```jvav
import std.cryptography
import std.cryptography.x509
import std.time

fun issue_and_check(): bool {
    val now = timestamp.now().unix_seconds
    val signer = try ed25519.create()
    val root_policy = certificate_options(now, now + 31536000, certificate_purpose.authority, path_length: 0)
    val root = try certificate.create_self_signed(certificate_subject("Example CA"), signer, root_policy)

    val server_key = try ecdsa.create()
    val proposed = certificate_subject("api.example.test")
    try proposed.add_dns_name("api.example.test")
    val request = try certificate_request.create(proposed, server_key)
    val received = try certificate_request.from_pem(try request.export_pem())
    if (!received.verify()) return false

    val approved = certificate_subject("api.example.test")
    try approved.add_dns_name("api.example.test")
    val leaf = try root.issue(received, approved, signer, certificate_options(now, now + 86400))
    val roots = certificate_bundle()
    roots.add(root)
    val chain = certificate_bundle()
    chain.add(leaf)
    return chain.verify_server("api.example.test", roots, now) == certificate_status.success
}
```

## Issuance

The request signature proves possession of the signing key. Verify the requester's right to every name and purpose independently. `issue` checks the signature again and copies only the public key from the request. The approved subject and certificate options supply all issued names and extensions. The issuer must be a CA authorized to sign certificates, the signing key must match it, and the issued interval must fit within its validity. The caller is responsible for the issuer's trust path. The wire formats follow [RFC 2986](https://www.rfc-editor.org/rfc/rfc2986#section-4), [RFC 5280](https://www.rfc-editor.org/rfc/rfc5280#section-4) and [RFC 7468](https://www.rfc-editor.org/rfc/rfc7468#section-7).

- The subject supports a nonempty common name, optional organization and organizational unit, and an optional uppercase two-letter country. Add up to 256 names with `add_dns_name` or `add_ip_address`. Use ASCII DNS labels or an initial wildcard such as `*.example.test`, and 4 or 16 network-order bytes for IP addresses. Server certificates require a SAN. The common name never supplies a TLS identity.
- Validity uses inclusive Unix seconds from 1950 through 9999. A fresh positive serial is generated for each issuance unless you pass a minimal unsigned big-endian `serial_number`. Ensure explicit serials are unique for the issuer and fit within 20 DER content bytes including the sign octet.
- `certificate_purpose.server` is the default. The other choices are `client`, `code_signing` and `authority`. End entities receive digitalSignature and a single extended key usage. Authorities receive keyCertSign and cRLSign. An authority's optional `path_length` limits subordinate CAs, with zero allowing only end entities.
- The subject key identifier uses [RFC 7093 method 4](https://www.rfc-editor.org/rfc/rfc7093#section-2) with SHA-256. Issued certificates reuse the issuer's subject key identifier when available. Self-signed certificates omit the authority key identifier.

| Key | Generated signature |
| --- | --- |
| Ed25519 | [Ed25519](https://www.rfc-editor.org/rfc/rfc8410#section-6) |
| ECDSA | P-256/SHA-256, P-384/SHA-384 or P-521/SHA-512 |
| RSA | RSASSA-PSS with SHA-256, MGF1-SHA-256 and 32 salt bytes |
| ML-DSA | [ML-DSA-44, 65 or 87](https://www.rfc-editor.org/rfc/rfc9881#section-3), empty context |

## Import, inspection and trust

`certificate`, `certificate_request` and `certificate_bundle` provide `from_der`, `from_pem`, `export_der` and `export_pem`. DER is a byte array. PEM output is text, and input accepts text or bytes. A single object requires one complete DER sequence or one matching PEM block. Bundles accept concatenated certificates in input order. Imports and exported bytes use independent storage. On desktop, `std.cryptography.x509.files` adds `load_certificate(path)`, `load_certificate_request(path)` and `load_certificate_bundle(path)` with automatic DER or PEM detection.

- Inspect either a request or a certificate with `common_name()`, `dns_names()`, `ip_addresses()`, `export_subject_name()` and `export_public_key_info()`. The last two return DER. Use [key_format](../KEY_FORMATS.md) for typed public-key imports. Read a CSR's DER extensions with `export_requested_extensions()`. Unknown attributes and unprocessed extension payloads carry no authorization.
- A certificate provides `not_before`, `not_after`, `is_ca`, `valid_at(unix_seconds)`, `serial_number()`, `subject_key_identifier()` and the SHA-256 `fingerprint()`. `verify_signature(issuer)` checks the exact issuer name and the signature. `matches_dns_name` and `matches_ip_address` only check SANs.
- Bundle references share mutations. Use `add`, `size`, `get`, `remove_at` and `find_by_fingerprint`. For TLS, keep the leaf first and append each intermediate in order. Pass trusted CA certificates separately. `verify_server` and `verify_server_ip` return a `certificate_status` and accept an optional Unix second, defaulting to the current clock.
- This uses the existing [TLS certificate profile](../../network/tls/README.md#certificate-profile). It checks up to 16 peer certificates, exact encoded issuer names, signatures, validity, usage, path length and supported DNS/IP name constraints. It performs no network fetches, path discovery or revocation checking. Unsupported algorithms, non-v3 certificates and unsupported critical extensions can prevent import.

Malformed certificates and requests raise `certificate_error.invalid_certificate` or `invalid_request`. Invalid policies and issuance failures use `invalid_name`, `invalid_validity`, `invalid_serial`, `invalid_usage`, `invalid_issuer` or `invalid_signature`. Single-block PEM framing, key operations and entropy failures propagate `crypto_error`. File errors propagate unchanged.

For the desktop TLS client, pass the DER from a trusted bundle to `std.network.certificates.from_der(roots.export_der())`. This keeps trust selection explicit and uses the same TLS validation code.
