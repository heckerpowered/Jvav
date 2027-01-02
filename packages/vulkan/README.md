# Vulkan for Jvav

Run `heli add vulkan` and add `import vulkan` to your host sources. The checked-in bindings target 64-bit Windows, Linux and macOS with the LLVM backend. Applications need a [Vulkan loader](https://github.com/KhronosGroup/Vulkan-Loader) and a compatible driver. Building an application requires neither Vulkan headers nor an import library.

## Discovering devices and extensions

Use `enumerate_devices()` for owned device snapshots, as in [vulkan-info](../../examples/vulkan-info/). The temporary instance is released before return. Use `enumerate_instance_layers()` and `enumerate_instance_extensions()` to inspect the loader. For example, `has_extension(extensions, "VK_KHR_surface")` accepts a normal string. Check each enumeration's `status` before interpreting an empty list.

## Running a compute shader

The managed API owns device handles, host storage and submissions. This example adds one to each word on the GPU. It needs only the Vulkan package, a loader and a suitable driver.

```jvav
import vulkan

fun increment(values: compute_data): VkResult {
    return dispatch_compute(compute_shader.add(1), values)
}

fun main(): int {
    val values = compute_data(3)
    values[0] = 10
    values[1] = 20
    values[2] = 30
    val status = increment(values)
    if (status != VK_SUCCESS) return 1
    // values now contains 11, 21 and 31.
    return 0
}
```

[compute_data](src/shader.jvav) holds zero-initialized unsigned 32-bit words. Copies share storage. All managed dispatch functions also accept an existing writable `span<uint32>`. Choose `compute_shader.fill`, `add`, `subtract`, `multiply`, `bit_or`, `bit_xor` or `bit_and` for a constant operand. Arithmetic wraps modulo 2^32.

### Loading a shader

Compile [Increment.jvav](../../docs/llvm.md#compute) to `increment.comp.spv` with Mamba. The file and in-memory forms both check the program before opening Vulkan.

```jvav
import std.memory
import vulkan

fun increment_file(values: span<uint32>): VkResult {
    return try dispatch_compute_file("increment.comp.spv", values)
}
```

For native-endian SPIR-V words use `dispatch_compute(code, values)` with `code: span<view uint32>`. To translate once, use `compute_shader.from_file(path)` or `compute_shader.from_words(code)`. Both return null for unsupported input. File access errors propagate as `file_error`. Keep the file stable while loading.

The [translator](src/elementwise.jvav) recognizes a bounded subset of SPIR-V 1.0 produced by glslc. It rebuilds the [SPIR-V instructions](https://github.com/KhronosGroup/SPIRV-Headers/blob/main/include/spirv/unified1/spirv.hpp) for a fixed, single-buffer program. Only the rebuilt module goes to the driver. Use a compute `main` with local size (1, 1, 1), one uint32 storage buffer at set 0 binding 0, and a single write to `data[global_id(0)]`. Reads must use that same index. Supported expressions include integer constants, the x index, local variables and the arithmetic and bitwise operations listed above. Loops, branches, arbitrary indexing and additional resources are outside this subset. The decoder accepts up to 65,536 words and an ID bound of 16,384. Different compiler optimizations can produce unsupported instruction sequences.

The managed calls return `VK_ERROR_INITIALIZATION_FAILED` for rejected programs, empty data or a wrong task length. Only `VK_SUCCESS` changes the supplied host data. The automatic path selects the first compute device that fits the dispatch and storage range limits. It requires host-visible storage and handles flushing, invalidation, submission and readback.

### Reusing a device and task

```jvav
import vulkan

fun increment_twice(values: compute_data): VkResult {
    val opened = open_compute_device(minimum_elements: values.length)
    val device = opened.value ?: return opened.status
    val prepared = device.prepare(compute_shader.add(1), values.length)
    val task = prepared.value ?: return prepared.status
    var status = task.upload(values)
    if (status != VK_SUCCESS) return status
    for (var pass = 0; pass < 2; pass += 1) {
        status = task.dispatch()
        if (status != VK_SUCCESS) return status
    }
    return task.download(values)
}
```

Use `open_compute_device(device_index: 0)` to request a zero-based physical device index in the current loader order. Inspect `device.name` and `device.max_elements`. For occasional work use `device.dispatch(shader, values)`. For fixed-length batches `task.run(values)` uploads, executes and reads back under one lock. The prepared task keeps its device, buffer, descriptors, pipeline and recorded commands alive. The last reference releases them in dependency order.

Each staged operation also waits for completion. Upload before the first dispatch or download. After a failed transfer to the device or a failed submission, upload a fresh input before retrying. Copies share state. Coordinate access across a sequence of staged calls and avoid concurrent writes to the host data.

### Native interoperability

The raw methods below expose Vulkan lifetimes and synchronization directly. For compatible trusted code beyond the managed subset, the previous unrestricted paths are available as `dispatch_compute_unchecked(code, values)` and `dispatch_compute_file_unchecked(path, values)` inside an `unsafe` block. They still require a single storage buffer and the same dispatch dimensions. The overload taking an existing native device, physical device, queue family and queue retains its original contract.

## Working with a bound device

If you already have a live `VkDevice`, call `bind_device` once. The returned object remembers the device and its command addresses. For example, this function queries the requirements of a temporary buffer and releases it before returning.

```jvav
import vulkan

unsafe fun storage_requirements(device: device_dispatch, bytes: VkDeviceSize): query_result<VkMemoryRequirements> {
    unsafe {
        val scope = device_resources(device)
        val info = VkBufferCreateInfo(size: bytes, usage: VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)
        val buffer = scope.vkCreateBuffer(info)
        if (buffer.status != VK_SUCCESS) return query_result<VkMemoryRequirements>(buffer.status, VkMemoryRequirements())
        val requirements = device.vkGetBufferMemoryRequirements(buffer.handle)
        scope.release()
        return query_result<VkMemoryRequirements>(VK_SUCCESS, requirements)
    }
}
```

The constructor fills `sType`, clears `pNext` and defaults the sharing mode to exclusive. Supply a positive byte count. The scope uses the default allocator and owns a successfully created buffer. Call `device.vkCreateBuffer(info)` instead to take ownership yourself. The original output-pointer overload also accepts a custom allocator.

### Enumerating and querying

With a live native instance you can query a physical device directly.

```jvav
unsafe {
    val devices = instance.vkEnumeratePhysicalDevices()
    if (devices.status != VK_SUCCESS) return devices.status
    if (devices.items.empty()) return VK_ERROR_FEATURE_NOT_PRESENT
    val physical = devices.items[0]
    val properties = instance.vkGetPhysicalDeviceProperties(physical)
    val families = instance.vkGetPhysicalDeviceQueueFamilyProperties(physical)
    val extensions = instance.vkEnumerateDeviceExtensionProperties(physical)
}
```

An [enumeration_result](src/results.jvav) owns the array behind `items`. Keep the result alive while reading the span. Arrays of handles refer to native objects without acquiring ownership. Count-and-fill calls retry a changing list up to four attempts. Use the explicit pointer overloads for custom output chains through `pNext`.

### Creating and releasing handles

Use [create_instance and create_device](src/creation.jvav) to create and bind in one call. Each result carries a native `status` and a nullable `value`. A failure to load the table after successful creation releases the new handle before raising an exception.

```jvav
unsafe {
    val app = VkApplicationInfo(pApplicationName: c"Viewer", apiVersion: VK_API_VERSION_1_0)
    var info = VkInstanceCreateInfo()
    info.pApplicationInfo = &app
    val result = create_instance(info)
    val instance = result.value ?: return result.status
    // Enumerate physical devices and use the instance here.
    instance.vkDestroyInstance()
}
```

For an existing native handle use `bind_instance(handle)` or `bind_device(handle)`. Both paths give you the same dispatch type. Copies share a table, and the last copy releases the table's memory. **You own the native handle.** Call `device.vkDestroyDevice()` or `instance.vkDestroyInstance()` exactly once after releasing its children, including on early exits. Keep any GPU resources alive until their last submission completes. All copies become unusable after native destruction. If you provided custom allocation callbacks, supply them again at destruction.

For offscreen use, `create_headless_instance()` requests portability enumeration and properties2 where available. `create_queue_device(instance, physical, family)` requests one queue and enables the portability subset when advertised. Get the queue with `device.vkGetDeviceQueue(family, 0)`.

A [device_resources](src/device_resources.jvav) scope releases children in reverse acquisition order on `release()` or when the last copy goes away. Copies share ownership. The caller retains ownership of the device. The scope **does not wait for GPU work**. Unmap memory and finish all uses before release. Never destroy a scoped handle twice. Use `create_buffer(scope, physical, bytes, usage, flags)` for a buffer with dedicated memory. Its result has `status`, `buffer` and `memory` fields. The scope orders buffer destruction before memory release.

### Recording and presenting

Use `allocate_command_buffer(device, pool)` and `allocate_descriptor_set(device, pool, layout)` for single allocations. On success the pool owns the returned `handle`. For synchronous offscreen work, `submit_and_wait(device, queue, command)` submits an executable primary command buffer and waits for its [fence](https://docs.vulkan.org/refpages/latest/refpages/source/vkWaitForFences.html). Record the required memory dependencies first.

For a window, enable the required surface and swapchain extensions. Query `instance.vkGetPhysicalDeviceSurfaceSupportKHR(physical, family, surface)` and `instance.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface)` through `status` and `value`. Formats, present modes and `device.vkGetSwapchainImagesKHR(swapchain)` use `status` and `items`. Use `create_graphics_pipeline(scope, info)` to build one pipeline with a matching render pass or dynamic rendering setup.

The [frame operations](src/presentation.jvav) keep acquisition, submission and presentation separate so the caller can recover at the correct step.

1. Call `acquire_image(device, swapchain, available, timeout_ns)`. A non-null `index` includes the `VK_SUBOPTIMAL_KHR` case. A timeout or out-of-date swapchain yields no image. Delay resetting the frame fence until ready to submit.
2. Record the commands and layout transitions for that image. Call `submit_frame(device, queue, command, available, first_stage, rendered, fence)`. Choose the first pipeline stage that accesses the image. On a failed submission, handle the unsignaled fence before reusing the frame.
3. After successful submission call `present_image(device, present_queue, swapchain, index, rendered)`. Check both acquisition and presentation statuses when deciding to recreate the swapchain. Use a separate binary render-finished semaphore per swapchain image. The submission fence alone does not establish that presentation has consumed its wait.

### Arrays and temporary storage

Methods take spans where the registry specifies a simple array with a 32-bit element count. For example, during command recording with dynamic viewports enabled, pass the viewport storage directly.

```jvav
import std.memory
import vulkan

unsafe fun set_viewport(device: device_dispatch, cmd: VkCommandBuffer, width: float, height: float) {
    var viewport = VkViewport(width: width, height: height, maxDepth: 1.0f)
    unsafe {
        device.vkCmdSetViewport(cmd, 0, span<view VkViewport>(&viewport, 1))
    }
}
```

The binding derives the count, rejects count overflow or a forbidden empty array, and checks lengths of parallel spans such as vertex buffers and offsets. These errors raise `vulkan_argument_error` before the native call. In/out counts, optional parallel arrays and complex pointer graphs retain their explicit parameters. For many temporary records, use a scoped [linear_allocator](../../src/stdlib/memory/linear.jvav) and keep the allocator alive through the last native access.

## Finding a command

The source registry is [Vulkan-Headers 1.4.363](https://github.com/KhronosGroup/Vulkan-Headers/tree/v1.4.363/registry). It covers Vulkan 1.0 through 1.4 and the extensions marked for Vulkan, including provisional definitions. Vulkan SC and disabled registry entries are excluded. Header coverage does not imply runtime support.

| Need | Where to look |
| --- | --- |
| Methods bound to a native handle | [instance_dispatch](src/instance_dispatch.jvav) and [device_dispatch](src/device_dispatch.jvav) |
| Direct loader calls | [Initial declarations](src/vulkan.jvav) and [generated commands](src/commands.jvav) for core Vulkan, KHR surface and swapchain |
| Typed command pointers | [PFN signatures](src/prototypes.jvav), including promoted and extension spellings |
| Instance, physical device and instance extension operations | [instance_commands](src/instance_commands.jvav) |
| Device, queue and command buffer operations | [device_commands](src/device_commands.jvav) |
| Structures, unions, handles and callbacks | [Types](src/types.jvav), [device properties](src/properties.jvav) and [initial declarations](src/vulkan.jvav) |
| Results, flags, formats and extension names | [Constants](src/constants.jvav) and [versions](src/vulkan.jvav) |
| Queue, memory, buffer and shader helpers | [Resources](src/resources.jvav) |
| Discovery and creation | [Loader queries](src/loader_queries.jvav) and [creation](src/creation.jvav) |
| Single-buffer compute, queue submission and presentation | [Compute](src/compute.jvav), [submission](src/submission.jvav) and [presentation](src/presentation.jvav) |

Standalone functions such as `vkCmdDispatch` and `vkCmdDrawIndexed` use the loader directly. Dynamic imports raise an exception when the library or export is missing. Native failures are reported through `VkResult`. Handle positive statuses such as `VK_INCOMPLETE`, `VK_TIMEOUT` and `VK_SUBOPTIMAL_KHR` according to the operation.

### Using an extension

Bound methods check the function pointer and raise `vulkan_error.missing_entry_point` if unavailable. Use `commands()` to check an optional entry in advance or to call the original signature. For example, this helper records a mesh draw in a compatible render pass with a mesh pipeline already bound.

```jvav
import vulkan

unsafe fun draw_mesh(device: device_dispatch, buffer: VkCommandBuffer): bool {
    unsafe {
        if (device.commands().vkCmdDrawMeshTasksEXT == null) return false
        device.vkCmdDrawMeshTasksEXT(buffer, 1, 1, 1)
        return true
    }
}
```

If you prefer to supply your own table storage, pass the raw instance and device handles to the loaders. Each field has the corresponding `PFN_vk...` type.

```jvav
var instance_table: instance_commands[1] = {}
var device_table: device_commands[1] = {}
unsafe {
    load_instance_commands(instance, &instance_table[0])
    load_device_commands(device, &device_table[0])
}
```

Check extension support and enable the extension and its required features **before** loading and calling it. A non-null entry alone cannot establish feature support. For the draw above, enable `VK_EXT_mesh_shader` and its `meshShader` feature. The instance table also contains commands belonging to instance extensions such as `VK_EXT_debug_utils`, even those taking a command buffer.

Follow the lifetime and dispatch rules of [vkGetInstanceProcAddr](https://docs.vulkan.org/refpages/latest/refpages/source/vkGetInstanceProcAddr.html) and [vkGetDeviceProcAddr](https://docs.vulkan.org/refpages/latest/refpages/source/vkGetDeviceProcAddr.html). Use each table only with its owner and that owner's children. Reload it when replacing the owner. A table owns no native resources.

### Buffers and compute

`find_queue_family(physical, VK_QUEUE_COMPUTE_BIT)` returns an optional family index. Request a queue from that family when creating the device. For graphics, separately check presentation support for the window surface. On a device advertising `VK_KHR_portability_subset`, enable it during device creation.

The following example assumes `physical` and its logical `device` are live. It allocates 4096 bytes for 1024 unsigned 32-bit elements.

```jvav
var buffer: VkBuffer = null
var memory: VkDeviceMemory = null
unsafe {
    val flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
    val status = create_buffer(physical, device, 4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                               flags, &buffer, &memory)
    if (status != VK_SUCCESS) return status
    // Use the buffer here. Finish outstanding submissions and unmap before release.
    vkDestroyBuffer(device, buffer, null)
    vkFreeMemory(device, memory, null)
}
```

`create_buffer` uses exclusive sharing, an ordinary Vulkan 1.0 buffer and one allocation per buffer. For device addresses, external memory, protected resources or suballocation, use the raw calls. `find_memory_type` accepts the allowed type bits from the resource requirements, required flags and an optional mask of excluded flags.

To run a [Jvav compute shader](../../docs/llvm.md#vulkan-shaders), pass aligned SPIR-V words as a `span<view uint32>` to `create_compute_pipeline(device, layout, code, &pipeline)`. It selects the emitted entry point `main` and releases its temporary shader module. Supply a matching descriptor set layout at set zero and use the same binding numbers as `buffer_read` and `buffer_write`. Bind the pipeline and descriptors, record `vkCmdDispatch`, add the memory dependencies for subsequent accesses, and submit. Before CPU readback, make shader writes visible to the host and wait for completion. Destroy the pipeline with `vkDestroyPipeline(device, pipeline, null)` after its last use.

### Native representation

- Use `null` for null handles and the default allocator. Match creation and destruction allocators. The allocator parameters accept `view void*` for compatibility with the original package.
- Named constructors initialize the specified `sType` and supply zero or null defaults. Tagged records containing arrays or unions that cannot use field defaults provide a `calloc()` factory, such as `VkRenderingAttachmentInfo.calloc()`. It returns a value with the outer `sType` initialized. Raw zero-filled arrays bypass field defaults. Set each required tag before passing them to Vulkan.
- Keep all referenced arrays, records, strings and callbacks alive for the required native lifetime. A span refers to its backing storage without owning it.
- Multidimensional C arrays use contiguous row-major storage. For example, `VkTransformMatrixKHR.matrix` has 12 floats, indexed by `row * 4 + column`. Named bit fields map onto 32-bit words in little-endian order.
- Platform-specific types use their ABI representation. Opaque native objects are passed by pointer. Declarations for other platforms do not install their window systems or add a new loader target. For desktop windows, [GLFW](../glfw/src/glfw.jvav) supplies the required instance extension names and creates the surface.

## Testing

Run from the repository root. Lakers starts each test in the package directory. The SPIR-V fixtures live alongside their Jvav sources in [test](test/) so running the suite requires no shader compiler.

```sh
build/lakers --project packages/vulkan test --offline
build/lakers --project packages/vulkan test --offline --release
```

To run one group, add its name after `test`, for example `test unit_ --offline`. The groups have different prerequisites.

| Filter | Coverage | Requirements |
| --- | --- | --- |
| `unit_` | Versions, defaults, host storage, argument checks, truncated modules, invalid layouts and indices | No Vulkan loader or GPU |
| `gpu_` | Device selection, integer shaders, repeated submissions, native queries, fences, resources and offscreen triangle pixel readback | Vulkan loader, compute and graphics support, host-visible buffer memory |
| `wsi_` | Surface formats, swapchain images, acquire, submit, present and fence completion | `VK_EXT_headless_surface`, `VK_KHR_surface` and `VK_KHR_swapchain` with presentation on the first graphics queue |

The full run requires all three groups. Missing GPU or surface support fails the corresponding integration tests. To check Vulkan usage with the Khronos validation layer installed, set `VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation` and inspect its diagnostics as well as the test results. On macOS, set `DYLD_FALLBACK_LIBRARY_PATH=/usr/local/lib` if the loader is installed there and outside the normal search path.

For an independent ABI check, supply the Mamba compiler, registry file and matching Vulkan-Headers include directory. The [binding check](test/bindings.py) uses Python 3 and a C11 compiler (`CC`, default `cc`). It compares registry command coverage, regenerates bindings in a temporary directory, then compares Jvav sizes, alignments and ordinary field offsets against `vulkan_core.h`. Bitfield records get size and alignment checks only.

```sh
python3 packages/vulkan/test/bindings.py build/mamba /path/to/registry/vk.xml /path/to/include
```

Rebuild the fixtures after editing their sources with `glslc` on PATH.

```sh
build/mamba --emit-spirv compute packages/vulkan/test/Increment.jvav -o packages/vulkan/test/increment.spv
build/mamba --emit-spirv vertex --entry vertex --shader-f32 packages/vulkan/test/Triangle.jvav -o packages/vulkan/test/triangle.vert.spv
build/mamba --emit-spirv fragment --entry fragment --shader-f32 packages/vulkan/test/Triangle.jvav -o packages/vulkan/test/triangle.frag.spv
```

## Updating the bindings

Run the generator with Python 3 and a matching pair of `vk.xml` and `video.xml` in the same directory.

```sh
python3 packages/vulkan/generate.py /path/to/Vulkan-Headers/registry/vk.xml
```

The generator retains the handwritten declarations in `vulkan.jvav` and `properties.jvav`. It rewrites the files marked as generated. Review any new platform typedefs, bit-field packing, version macros and changes to the handwritten layouts when updating the registry.
