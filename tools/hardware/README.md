# Updating the hardware catalogs

The standard library ships the generated source. A normal build needs no registry, compiler headers or separate graphics SDK for catalog generation. Run the commands from the checkout root with paths to the upstream files. Keep the old generated sources in place. The generators use them to preserve the spelling and ordinal of existing enum cases.

## CPUs

```sh
python3 tools/native_instructions/target_features.py "$LLVM_INCLUDE"
python3 tools/hardware/cpu_features.py
```

The first command reads the installed LLVM TargetParser headers and updates the two architecture-specific `cpu_feature` enums and Mamba's mapping in `target_feature_names.inc`. The current snapshot uses LLVM 23. Keep architecture spellings in `SPELLINGS` when the public name differs from the LLVM feature. These switches describe the compilation target.

For host detection, append the runtime case to [hardware.jvav](../../src/stdlib/system/hardware/hardware.jvav) and add the applicable probes under [system/hardware](../../src/stdlib/system/hardware). Keep CPUID vendor, leaf, subleaf and register-state requirements together. On AArch64, track [Linux HWCAP](https://github.com/torvalds/linux/blob/master/arch/arm64/include/uapi/asm/hwcap.h), Darwin sysctl keys and Windows processor feature identifiers independently. Preserve an unknown answer where a host has no probe. The second command updates the case documentation and count from those probes.

## GPUs

```sh
python3 tools/hardware/gpu_features.py "$VK_XML"
python3 tools/hardware/gpu_formats.py --registry "$VK_XML" --metal "$METAL_HEADERS/MTLPixelFormat.h" --dxgi "$DXGI_HEADERS/dxgiformat.h"
```

- `VK_XML` points to [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers/blob/main/registry/vk.xml) `registry/vk.xml` (currently 1.4.363). The feature generator reads public Vulkan device requirements, aliases, promotions, features and properties. Keep any new ABI layout rules in the generator. Queue, heap, memory type, subgroup and cross-backend mappings live in [gpu_vulkan.jvav](../../src/stdlib/system/desktop/gpu_vulkan.jvav). A driver can advertise names beyond the registry snapshot. They remain visible through `extensions()`.
- Add Metal family, selector and limit probes to [gpu_metal.jvav](../../src/stdlib/system/desktop/gpu_metal.jvav). Keep per-format family guarantees aligned with Apple's [Metal feature tables](https://developer.apple.com/metal/Metal-Feature-Set-Tables.pdf). The older [October 2025 table](https://github.com/kibiyuru/MetalFeatures/blob/main/MetalFeatureSetTables.md) includes the Mac2 column for Intel and AMD devices. A new SDK declaration alone cannot establish support on an older device.
- Add Direct3D 12 feature queries to [gpu_d3d12.jvav](../../src/stdlib/system/desktop/gpu_d3d12.jvav) using the matching structures from [DirectX-Headers](https://github.com/microsoft/DirectX-Headers/blob/main/include/directx/d3d12.idl). Preserve the distinction between a failed query and a zero result.
- The feature generator expands bitmasks of Vulkan limits and properties by field so a bit reported for one operation cannot set a different capability. It collects backend-specific cases from these probes, merges the common names and updates `gpu_features.jvav` and `gpu_vulkan_features.jvav`. The format generator accepts each input independently. It emits the corresponding `gpu_*_formats.jvav` catalogs. Use the same Vulkan registry revision for features and formats.
- Native capabilities can overlap. An extension name, a feature bit, a backend tier and a portable operation can all be useful answers about one facility. The size of the enum measures the number of available queries. Several queries can refer to the same underlying device function.
