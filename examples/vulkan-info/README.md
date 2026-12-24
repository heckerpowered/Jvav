# Vulkan device information

List physical devices without opening a window. The [program](src/main.jvav) uses the [Vulkan package](../../packages/vulkan/src/) and needs no C headers or link-time Vulkan library.

From the repository root with a local build, run

```sh
build/lakers --project examples/vulkan-info run --offline --locked
```

On macOS with MoltenVK and the Vulkan loader installed under `/usr/local/lib`, supply the library directory if the loader is outside the default search path.

```sh
DYLD_FALLBACK_LIBRARY_PATH=/usr/local/lib build/lakers --project examples/vulkan-info run --offline --locked
```

The example uses `app.dependency(path: "../../packages/vulkan")` so it follows the sources in this checkout and works offline. In another project, run `heli add vulkan` or put `app.package("vulkan")` in `build.jvav` and run `heli install`. Both forms fetch the package from Git on first use. Add `import vulkan` to your source.

## Reading the result

`enumerate_devices()` creates a temporary instance, reads [physical device properties](https://docs.vulkan.org/refpages/latest/refpages/source/VkPhysicalDeviceProperties.html) and destroys the instance. The returned strings and numbers remain valid. The API version belongs to each device and may differ from the loader version. On macOS the query requests [portability enumeration](https://docs.vulkan.org/refpages/latest/refpages/source/VK_KHR_portability_enumeration.html) for MoltenVK.

- A loader error means the program could not resolve the shared library or a required entry point. Check that the process can load `vulkan-1.dll`, `libvulkan.so.1` or `libvulkan.1.dylib` on the target system.
- A nonzero `VkResult` reports a native failure. For `VK_ERROR_INCOMPATIBLE_DRIVER` (-9), check that `vulkaninfo --summary` can access the driver in the same environment.
- A successful result may contain zero devices. The example prints the count before listing devices in loader order.
