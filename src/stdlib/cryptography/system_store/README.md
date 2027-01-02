# OS-protected application secrets

Import `std.cryptography` and `std.cryptography.system_store` on hosted LLVM targets. The store saves small binary values such as a wrapping key or an application token. Each call is synchronous and can block. Use a worker thread.

On macOS, iOS, Linux and Windows, use the same service and name for all operations.

```jvav
import std.cryptography
import std.cryptography.system_store

fun save_token(value: secret_bytes) {
    try system_store.save("org.example.mail", "refresh-token", value)
}

fun read_token(): secret_bytes? =
    try system_store.load("org.example.mail", "refresh-token")

fun sign_out(): bool =
    try system_store.remove("org.example.mail", "refresh-token")
```

* Use a stable application identifier for the service. Both names must be nonempty and contain no NUL. They are case-sensitive UTF-8 without normalization. The provider receives the prefix `org.jvav.system_store.v1.` and the lowercase SHA-256 digest of the service, a zero byte and the name. Names are public metadata. Choose a unique service to avoid overwriting another application's entries.
* `save` creates or replaces one entry. It accepts zero through `max_secret_bytes` (65,536) bytes inclusive, subject to smaller provider limits. The caller retains the input. An explicit `clear()` on any alias makes that value ineligible for storage.
* `load` returns an independent `secret_bytes` or `null` when absent. An empty secret is present. Clear the returned value when finished. Provider buffers and copies in application code have their own lifetimes.
* `remove` returns `true` after deletion, or `false` when absent. It does not revoke tokens, erase backups, clear copies already returned, or prevent restoring an older value.

Handle failures separately from absence. A store failure never switches to an unprotected file or another provider. Serialize changes to the same entry. These operations provide no transaction spanning multiple calls.

| `store_error` | Meaning |
| --- | --- |
| `invalid_name`, `invalid_length`, `cleared_secret` | Check the supplied names, value length and lifetime. |
| `unavailable`, `locked` | The configured service, session, permissions or wrapping key may be unavailable. A locked provider can require the user to unlock it separately. |
| `invalid_data` | A record is malformed, ambiguous or could not be authenticated. |
| `read_failed`, `write_failed`, `remove_failed` | The provider failed the corresponding operation. A failed update can have an uncertain outcome. Retain the original value until a write succeeds. |

## Platform requirements

**Apple.** Link Security and CoreFoundation. Use a signed app entitled to the data protection keychain. The [Keychain implementation](keychain.jvav) stores a generic password, accessible only when unlocked on this device. It requests noninteractive access and performs an update before adding a missing entry. See Apple's [data protection keychain](https://developer.apple.com/documentation/security/ksecusedataprotectionkeychain), [accessibility](https://developer.apple.com/documentation/security/ksecattraccessiblewhenunlockedthisdeviceonly) and [item update](https://developer.apple.com/documentation/security/updating-and-deleting-keychain-items) documentation.

**Linux.** The [Secret Service implementation](linux.jvav) requires a desktop session bus, a trusted Secret Service provider, an unlocked default collection and libsecret with GLib and GObject. The provider determines storage protection and access by other processes. A missing collection, a plain transfer session or an explicitly locked item fails. The code does not create or unlock collections. The service can still request consent for [creation](https://gnome.pages.gitlab.gnome.org/libsecret/type_func.Item.create_sync.html) or [deletion](https://gnome.pages.gitlab.gnome.org/libsecret/method.Item.delete_sync.html). Link the object with the target's native development libraries.

```sh
cc main.o $(pkg-config --libs libsecret-1 gobject-2.0 glib-2.0) -o demo
```

**Windows.** The [CNG implementation](windows.jvav) requires Windows 8 or newer with NCrypt, Advapi32 and Kernel32. Link Bcrypt for the standard random generator. [DPAPI-NG](https://learn.microsoft.com/en-us/windows/win32/api/ncryptprotect/nf-ncryptprotect-ncryptprotectsecret) protects the entry identifier and value with the [`LOCAL=user` descriptor](https://learn.microsoft.com/en-us/windows/win32/seccng/protection-descriptors) and silent operation. Only the protected blob goes into a binary value under `HKCU\Software\Jvav\SystemStore\v1`. Other processes running as that user can also use this provider. Use the process user's profile without impersonation.

## Android JNI

Pass the [current thread's `JNIEnv*`](https://developer.android.com/training/articles/perf-jni#javavm-and-jnienv) and a valid application `Context` reference as the first two arguments. The [JNI adapter](android_jni.jvav) uses both only for this call. Enter with no pending exception. Exceptions from the adapter's Java calls are translated to store errors. The function returning to Java must handle any Jvav errors.

```jvav
import std.cryptography
import std.cryptography.system_store

unsafe fun read_token(env: void*, context: void*): secret_bytes? {
    unsafe { return try system_store.load(env, context, "org.example.mail", "refresh-token") }
}
```

The [Android provider](android_keystore.jvav) uses the Android API 28 target and a non-exportable AES-256 key under alias `org.jvav.system_store.v1`. [Android Keystore](https://developer.android.com/privacy-and-security/keystore) performs AES-GCM with a provider-generated 12-byte IV, a 16-byte tag and the entry identifier as associated data. Hardware backing depends on the device. The service never exports the wrapping key. The loaded application value is available to the calling process.

* Use one process per preferences file. A Java monitor serializes first use and updates. The [preferences editor](https://developer.android.com/reference/android/content/SharedPreferences.Editor) commits the Base64-encoded IV, ciphertext and tag to private preferences named `org.jvav.system_store.v1`. A failed commit may have changed the [in-memory view](https://developer.android.com/reference/android/content/SharedPreferences).
* Exclude `org.jvav.system_store.v1.xml` from [app backup and device transfer](https://developer.android.com/identity/data/autobackup). Restored records may outlive their Keystore key. The adapter refuses to create a replacement while records remain. Deleting a record preserves the wrapping key for other entries.

## Offline regression checks

From the repository root, run the following with an LLVM-enabled compiler, a C compiler, `nm` and a JDK 11 or newer.

```sh
python3 src/mamba/tests/crypto/verify_system_store.py build/mamba
python3 src/mamba/tests/crypto/verify_system_store.py build/mamba --cross
```

The first command runs in-memory provider doubles and JVM JNI checks on the host. The second compiles objects for the supported macOS, iOS, Windows, Linux and Android architectures. Neither command opens an actual credential store. Object compilation does not establish link compatibility, runtime service availability, signing entitlements or device behavior.
