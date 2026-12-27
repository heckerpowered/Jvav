# Generating native system modules

KDJ builds from the checked-in [Jvav modules](../../src/stdlib/system/). Only maintainers refreshing them need the headers and target export lists. For examples see the [native sysroot guide](../../docs/native-sysroots.md). Windows has its own generator.

Use Python 3.10 or newer, Clang, matching Python `clang.cindex` bindings and libclang, and `llvm-nm`. Put the tool binaries on PATH and the bindings and shared library on their respective search paths. Run at the repository root. Select one or more platforms. Linux requires both roots together.

```sh
python3 tools/native_sysroot/generate.py \
    --linux-x64 "$GLIBC_AMD64" --linux-arm64 "$GLIBC_ARM64" \
    --macos "$(xcrun --sdk macosx --show-sdk-path)" \
    --ios "$(xcrun --sdk iphoneos --show-sdk-path)" \
    --android "$NDK_SYSROOT" --edk2 "$EDK2/MdePkg/Include" \
    --layouts /tmp/jvav-layouts.json
```

- Linux uses Debian 12 multiarch roots with libc6, libc6-dev (2.36-9+deb12u14) and linux-libc-dev (6.1.176-1). Each root contains `usr/include/<arch>-linux-gnu` and `lib/<arch>-linux-gnu`.
- macOS and iOS use the SDK headers and TAPI v4 exports and reexports from libSystem. Use the iPhoneOS device SDK. Each generation reflects its input SDK, so review availability before changing deployment targets.
- Android uses the LLVM toolchain sysroot from [NDK r27d](https://developer.android.com/ndk/guides/other_build_systems). Include the target header directories and the API 28 stubs for both architectures.
- UEFI uses [EDK II stable202405](https://github.com/tianocore/edk2/tree/edk2-stable202405/MdePkg/Include). See the [notices](../../src/stdlib/system/uefi/EDK2-LICENSE.txt).

The header, record and constant lists in `generate.py` define coverage. Clang supplies declarations, enum values and field offsets. Each dual-architecture platform keeps declarations shared by both architectures. Unsupported by-value types and unrepresentable layouts are skipped. Pointers to opaque records use `void*`. Firmware tables preserve unsupported callback slots as opaque pointers. Function signatures omit unsupported callbacks and va_list. No SDK binaries are included in KDJ.

Use `--output DIR` for a separate tree. Each selected platform replaces its own generated files in `DIR/<platform>/headers` and removes obsolete files bearing the generator banner. The optional layout JSON maps each record to size, alignment and field offsets in bytes, in declaration order. The [build-time indexer](../../src/mamba/tools/compile_system_imports.py) reads the checked-in import declarations. Keep its syntax in sync with the generator.

The indexer also reads [macOS framework exports](../../src/stdlib/system/darwin/frameworks.tsv) for links without an SDK. Each row starts with the framework's install name from its SDK stub, followed by tab-separated symbols without the Mach-O leading underscore. Include only exports or reexports available on both supported macOS architectures at the minimum deployment target.
