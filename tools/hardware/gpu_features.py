#!/usr/bin/env python3
"""Regenerate the desktop feature catalogue and Vulkan feature queries.

Pass Vulkan-Headers' registry/vk.xml. The checked-in sources do not require the
SDK to build. Keep feature ordinals stable when adding SDKs or backend flags.
"""
import argparse
from collections import defaultdict
from pathlib import Path
import re
from xml.etree import ElementTree as ET

DEST = Path(__file__).resolve().parents[2] / "src/stdlib/system/desktop"
COMMON = """
graphics_pipeline compute_shader geometry_shader tessellation mesh_shader task_shader
ray_tracing ray_query ray_tracing_pipeline acceleration_structure ray_tracing_motion_blur
variable_rate_shading fragment_shader_interlock fragment_shader_barycentric
conservative_rasterization programmable_sample_positions multiview
sparse_resources sparse_textures indirect_draw indirect_draw_count
sampler_anisotropy texture_compression_bc texture_compression_etc2 texture_compression_astc
shader_float16 shader_float64 shader_int8 shader_int16 shader_int64
subgroup_operations subgroup_matrix texture_atomics buffer_int64_atomics
depth_bounds depth_clamp dual_source_blend independent_blend logic_op
unified_memory cache_coherent_uma low_power headless removable
msaa_2x msaa_4x msaa_8x msaa_16x msaa_32x msaa_64x
""".split()


def snake(name):
    name = re.sub(r"([A-Z]+)([A-Z][a-z])", r"\1_\2", name)
    name = re.sub(r"([a-z0-9])([A-Z])", r"\1_\2", name)
    return re.sub(r"_+", "_", name).lower()


def vulkan(node):
    return "vulkan" in node.get("api", "vulkan").split(",") and "vulkan" in node.get("supported", "vulkan").split(",")


def enum_values(root):
    values = {}
    for parent in [*root.findall("feature"), *root.findall("extensions/extension")]:
        for entry in parent.findall("require/enum[@extends='VkStructureType']"):
            name = entry.get("name")
            if entry.get("value"):
                values[name] = int(entry.get("value"), 0)
            elif entry.get("offset"):
                ext = int(entry.get("extnumber", parent.get("number")))
                values[name] = 1000000000 + 1000 * (ext - 1) + int(entry.get("offset"))
    return values


def owners(root):
    aliases = {t.get("name"): t.get("alias") for t in root.findall("types/type[@alias]")}
    result = defaultdict(set)
    for parent in [*root.findall("feature"), *root.findall("extensions/extension")]:
        if not vulkan(parent):
            continue
        for group in parent.findall("require"):
            if not vulkan(group):
                continue
            for t in group.findall("type"):
                if not vulkan(t):
                    continue
                key = t.get("name")
                owner = parent.get("name") if parent.tag == "extension" else parent.get("number")
                result[aliases.get(key, key)].add(owner)
    return result


def version(text):
    major, minor = map(int, text.split("."))
    return hex((major << 22) | (minor << 12))


def feature_blocks(root):
    supported = owners(root)
    tags = enum_values(root)
    blocks = {}
    names = defaultdict(set)
    promoted = {}
    for t in root.findall("types/type"):
        name = t.get("name")
        if not vulkan(t) or "VkPhysicalDeviceFeatures2" not in t.get("structextends", "").split(",") or not supported[name]:
            continue
        header, pointer, *members = [m for m in t.findall("member") if vulkan(m)]
        if pointer.findtext("name") != "pNext" or any(m.findtext("type") != "VkBool32" for m in members):
            raise ValueError(f"Review the new layout of {name}")
        fields = [m.findtext("name") for m in members]
        blocks[name] = (tags[header.get("values")], fields)
        if re.fullmatch(r"VkPhysicalDeviceVulkan\d+Features", name):
            for field in fields:
                promoted[field] = min(supported[name])
        else:
            for field in fields:
                names[field].add(name)
    offset = 30  # Two 64-bit header words and the 55 Vulkan 1.0 booleans, padded.
    for name, (tag, fields) in sorted(blocks.items()):
        core = sorted(k for k in supported[name] if k[0].isdigit())
        extensions = sorted(k for k in supported[name] if k.startswith("VK_"))
        tests = [f'report.advertised("{ext}")' for ext in extensions]
        if core:
            tests.insert(0, f"api >= {version(core[0])}")
        condition = " || ".join(tests)
        aggregate = name.startswith("VkPhysicalDeviceVulkan")
        if core and not aggregate and all(f in promoted for f in fields):
            # A promoted individual structure and its aggregate must not coexist.
            last = max(promoted[f] for f in fields)
            if last == core[0]:
                if not extensions:
                    continue
                condition = " || ".join(tests[1:])
            condition = f"api < {version(last)} && ({condition})"
        if not condition:
            raise ValueError(name)
        flags = []
        for field in fields:
            # Preserve distinct vendor specifications even if a spelling is reused.
            suffix = ""
            if len(names[field]) > 1 and not core:
                suffix = "_" + extensions[0].split("_")[1].lower()
            flags.append("vk_" + snake(field) + suffix)
        yield name, offset, tag, flags, condition
        offset += 2 + (len(flags) + 1) // 2


def registry_extensions(root):
    return sorted(e.get("name") for e in root.findall("extensions/extension") if vulkan(e) and e.get("type") == "device")


def limits(root):
    # Offsets in VkPhysicalDeviceProperties on LP64 and LLP64. Do not infer
    # formats from type names or return signed/floating bounds as magnitudes.
    cursor = 296
    for kind in ("VkPhysicalDeviceLimits", "VkPhysicalDeviceSparseProperties"):
        for m in root.find(f"types/type[@name='{kind}']").findall("member"):
            if not vulkan(m):
                continue
            name, t = m.findtext("name"), m.findtext("type")
            if t in ("size_t", "VkDeviceSize"):
                width = 8
            elif t in ("VkBool32", "uint32_t", "VkSampleCountFlags", "int32_t", "float"):
                width = 4
            else:
                raise ValueError(f"Unknown ABI for {t}")
            cursor = (cursor + width - 1) & -width
            count = int((re.findall(r"\[(\d+)\]", "".join(m.itertext())) or [1])[0])
            for i in range(count):
                key = name if count == 1 else f"{name}[{i}]"
                yield key, t, cursor
                cursor += width
        cursor = (cursor + 7) & -8
    if cursor > 1024:
        raise ValueError("Enlarge native VkPhysicalDeviceProperties storage")


def group_calls(lines, groups, name, params, args, unsafe=False):
    calls = []
    prefix = "unsafe " if unsafe else ""
    for i in range(0, len(groups), 32):
        function = f"{name}_{i // 32}"
        calls.append(f"{function}({args})")
        lines.append(f"\nprivate {prefix}fun {function}({params}) {{")
        pad = "    "
        if unsafe:
            lines.append("    unsafe {")
            pad += "    "
        for block in groups[i:i + 32]:
            lines.extend(pad + line for line in block)
        if unsafe:
            lines.append("    }")
        lines.append("}")
    return calls


def property_layout(root, t):
    """Scalar property offsets for the standard 64-bit desktop ABIs."""
    traits = {node.get("name", node.findtext("name")): node for node in root.findall("types/type") if vulkan(node)}
    sizes = {"VK_UUID_SIZE": 16, "VK_LUID_SIZE": 8, "VK_MAX_DRIVER_NAME_SIZE": 256, "VK_MAX_DRIVER_INFO_SIZE": 256}
    cursor = 16
    members = []
    for m in t.findall("member")[2:]:
        if not vulkan(m):
            continue
        kind, field = m.findtext("type"), m.findtext("name")
        pointer = "*" in (m.find("type").tail or "")
        if pointer:
            # Count-only query. Input pointers and capacities start at zero.
            width = align = 8
        elif kind in ("VkDeviceSize", "uint64_t", "int64_t", "size_t") or traits[kind].findtext("type") == "VkFlags64":
            width = align = 8
        elif kind in ("char", "uint8_t"):
            width = align = 1
        elif kind == "VkConformanceVersion":
            width, align = 4, 1
        elif kind == "VkExtent2D":
            width, align = 8, 4
        elif kind in ("uint32_t", "float", "VkBool32") or traits[kind].get("category") in ("enum", "bitmask"):
            width = align = 4
        else:
            raise ValueError(f"Unknown ABI for {kind}")
        dim = re.search(r"\[(\w+)\]", (m.find("name").tail or "") + (m.findtext("enum") or "") + (m.find("enum").tail if m.find("enum") is not None else ""))
        count = 1
        if dim:
            length = dim.group(1)
            count = int(length) if length.isdigit() else sizes[length]
        cursor = (cursor + align - 1) & -align
        if not pointer and kind not in ("char", "uint8_t", "VkConformanceVersion"):
            for i in range(count):
                key = field if count == 1 else f"{field}[{i}]"
                offset = cursor + i * width
                if kind == "VkExtent2D":
                    members.extend([(key + ".width", "uint32_t", offset, 4), (key + ".height", "uint32_t", offset + 4, 4)])
                else:
                    members.append((key, kind, offset, width))
        cursor += count * width
    return (cursor + 7) // 8, members


# One flag stored in two fields can have different meanings, for example
# depth vs. stencil resolve modes. Keep the field name in the public spelling.
MASK_PREFIX = {
    "VkSampleCountFlags": "VK_SAMPLE_COUNT_",
    "VkShaderStageFlags": "VK_SHADER_STAGE_",
    "VkResolveModeFlags": "VK_RESOLVE_MODE_",
    "VkQueueFlags": "VK_QUEUE_",
    "VkMemoryDecompressionMethodFlagsEXT": "VK_MEMORY_DECOMPRESSION_METHOD_",
    "VkIndirectCommandsInputModeFlagsEXT": "VK_INDIRECT_COMMANDS_INPUT_MODE_",
    "VkOpticalFlowGridSizeFlagsNV": "VK_OPTICAL_FLOW_GRID_SIZE_",
    "VkImageUsageFlags": "VK_IMAGE_USAGE_",
    "VkBufferUsageFlags": "VK_BUFFER_USAGE_",
    "VkPhysicalDeviceSchedulingControlsFlagsARM": "VK_PHYSICAL_DEVICE_SCHEDULING_CONTROLS_",
}


def property_masks(root, fields, lines, docs):
    bits = defaultdict(dict)
    for kind in MASK_PREFIX:
        native = kind.replace("Flags", "FlagBits")
        for item in root.findall(f'enums[@name="{native}"]/enum[@bitpos]'):
            if vulkan(item):
                bits[native][int(item.get("bitpos"))] = item.get("name")
    for parent in [*root.findall("feature"), *root.findall("extensions/extension")]:
        if not vulkan(parent):
            continue
        for group in parent.findall("require"):
            if not vulkan(group):
                continue
            for item in group.findall("enum[@extends][@bitpos]"):
                if vulkan(item):
                    bits[item.get("extends")].setdefault(int(item.get("bitpos")), item.get("name"))
    names = []
    groups = []
    for field, kind in sorted(fields.items()):
        if kind not in MASK_PREFIX:
            continue
        key = snake(field.replace(".", "_"))
        key = key.replace("supported_", "").replace("sample_counts", "samples").replace("shader_stages", "stage")
        key = key.replace("_stages", "_stage").replace("_modes", "_mode").replace("_grid_sizes", "_grid")
        key = key.removesuffix("_flags").removesuffix("_methods")
        if kind == "VkQueueFlags":
            # These properties constrain one operation, independently of the
            # operations supported by the queue family itself.
            key = {"supportedQueues": "copy_memory_indirect_queue", "QCOM.supportedQueues": "qcom_perf_hint_queue"}[field]
        elif kind == "VkOpticalFlowGridSizeFlagsNV":
            key = "optical_flow_" + key
        rows = [f'if (val mask = report.limit("{field}")) {{']
        for position, flag in sorted(bits[kind.replace("Flags", "FlagBits")].items()):
            if "_RESERVED_" in flag:
                continue
            tail = flag.removeprefix(MASK_PREFIX[kind])
            tail = re.sub(r"_BIT(?:_[A-Z0-9]+)?$", "", tail).lower()
            if kind == "VkSampleCountFlags":
                tail += "x"
            feature = "vk_" + key + "_" + tail
            if feature in names:
                raise ValueError(f"Colliding property mask name {feature}")
            docs[feature].append(f"{field} & {flag}")
            names.append(feature)
            rows.append(f'    report.record(gpu_feature.{feature}, (mask & {hex(1 << position)}) != 0)')
        if len(rows) > 1:
            groups.append([*rows, "}"])
    calls = group_calls(lines, groups, "read_property_masks", "report: mut gpu_report", "report")
    lines += ["", "fun record_vulkan_property_masks(report: mut gpu_report) {", *("    " + call for call in calls), "}"]
    return names


def property_queries(root, lines, docs, fields):
    supported = owners(root)
    tags = enum_values(root)
    flags = set()
    prepare, collect = [], []
    # Separate vendor limits from cross-vendor properties of the same name,
    # including all components of vectors. Promoted properties keep one name.
    layouts = {}
    sources = defaultdict(set)
    for t in root.findall("types/type"):
        name = t.get("name")
        if not vulkan(t) or "VkPhysicalDeviceProperties2" not in t.get("structextends", "").split(",") or not supported[name]:
            continue
        layouts[name] = property_layout(root, t)
        for key, _, _, _ in layouts[name][1]:
            sources[key].add(name)
    start = 130  # header + 1024 bytes reserved for VkPhysicalDeviceProperties
    for t in root.findall("types/type"):
        name = t.get("name")
        if not vulkan(t) or "VkPhysicalDeviceProperties2" not in t.get("structextends", "").split(",") or not supported[name]:
            continue
        tag = tags[t.find("member").get("values")]
        count, members = layouts[name]
        if not members:
            continue
        core = sorted(k for k in supported[name] if k[0].isdigit())
        tests = [f'report.advertised("{ext}")' for ext in sorted(supported[name]) if ext.startswith("VK_")]
        if core:
            tests.insert(0, f"api >= {version(core[0])}")
        condition = " || ".join(tests)
        if core and not name.startswith("VkPhysicalDeviceVulkan"):
            aggregate = max("1.2", core[0])
            if aggregate == core[0]:
                if len(tests) == 1:
                    continue
                condition = " || ".join(tests[1:])
            condition = f"api < {version(aggregate)} && ({condition})"
        prepare.append([f"// {name}", f"if ({condition}) attach_vulkan_features(data, {start}, {tag})"])
        # Preserve the separate NV/EXT limits of similarly named properties.
        block = [f"// {name}", f"if (wide[{start}] != 0) {{"]
        for key, kind, offset, width in members:
            native = f"{name}.{key}"
            vendor = re.search(r"(?:Properties|Properties2)([A-Z][A-Z0-9]*)$", name)
            if vendor and len(sources[key]) > 1 and vendor[1] not in ("KHR", "EXT"):
                key = vendor[1] + "." + key
            if name == "VkPhysicalDeviceSubgroupProperties" and key != "subgroupSize":
                key = "subgroup" + key[0].upper() + key[1:]
            fields[key] = kind
            index = start * 8 + offset
            field = f"wide[{index // 8}]" if width == 8 else f"words[{index // 4}]"
            if kind == "VkBool32":
                flag = "vk_property_" + snake(key.replace(".", "_"))
                flags.add(flag)
                docs[flag].append(native)
                block.append(f"    report.record(gpu_feature.{flag}, {field} != 0)")
            else:
                if kind == "float":
                    block.append(f'    report.add_bound("{key}", vulkan_float({field}))')
                    continue
                value = field if width == 8 else field + " as uint64"
                valid = f"if ({field} <= 0x7fffffffffffffff) " if kind == "int64_t" else ""
                block.append(f'    {valid}report.add_limit("{key}", {value})')
        collect.append([*block, "}"])
        start += count
    before = group_calls(lines, prepare, "build_properties", "report: mut gpu_report, api: uint32, data: uint64*", "report, api, &data[0]", True)
    after = group_calls(lines, collect, "read_properties", "report: mut gpu_report, wide: uint64*, words: uint32*", "report, &data[0], words", True)
    lines += [
        "",
        "unsafe fun query_vulkan_properties(report: mut gpu_report, api: uint32, device: void*, query: vk_get_info) {",
        f"    var data: uint64[{start}] = {{}}",
        "    data[0] = 1000059001",
        "    unsafe {",
        *("        " + call for call in before),
        "        query(device, &data[0] as void*)",
        "        val words = &data[0] as void* as uint32*",
        *("        " + call for call in after),
        "    }",
        "}",
    ]
    return sorted(flags)


def vk_source(root, license_text, docs):
    lines = ["#if target.desktop", "namespace std.system.graphics.detail", "", "import std.system.graphics", "import std.memory", "", license_text.rstrip()]
    # A raw pointer subscript supplies a value. Give bit_cast an addressable
    # parameter and retain the signed/float bit pattern before widening.
    lines += ["", "private inline fun vulkan_float(bits: uint32): double = bit_cast<float>(bits) as double",
              "private inline fun vulkan_int(bits: uint32): double = bit_cast<int>(bits) as double"]
    blocks = list(feature_blocks(root))
    fields = {}
    enums = [("Vulkan extended device properties", property_queries(root, lines, docs, fields))]
    extensions = registry_extensions(root)
    for extension in extensions:
        docs[extension.lower()].append(f"Vulkan device extension {extension}")
    vk_extensions = [e.lower() for e in extensions]
    enums.append(("Vulkan device extension names", vk_extensions))
    queries = [[f'report.record(gpu_feature.{e.lower()}, report.advertised("{e}"))'] for e in extensions]
    calls = group_calls(lines, queries, "device_extensions", "report: mut gpu_report", "report")
    lines += ["", "fun record_vulkan_extensions(report: mut gpu_report) {", *("    " + c for c in calls), "}"]

    props, prop_flags = [], []
    for name, kind, offset in limits(root):
        fields[name] = kind
        if kind == "VkBool32":
            flag = "vk_" + snake(name)
            prop_flags.append(flag)
            group = "VkPhysicalDeviceSparseProperties" if name.startswith("residency") else "VkPhysicalDeviceLimits"
            docs[flag].append(f"{group}.{name}")
            props.append([f"report.record(gpu_feature.{flag}, words[{offset // 4}] != 0)"])
        elif kind in ("float", "int32_t"):
            scalar = "float" if kind == "float" else "int"
            props.append([f'report.add_bound("{name}", vulkan_{scalar}(words[{offset // 4}]))'])
        else:
            expr = f"wide[{offset // 8}]" if kind in ("size_t", "VkDeviceSize") else f"words[{offset // 4}] as uint64"
            props.append([f'report.add_limit("{name}", {expr})'])
    enums.append(("Vulkan physical device properties", prop_flags))
    enums.append(("Vulkan property masks", property_masks(root, fields, lines, docs)))
    lines += ["", "unsafe fun record_vulkan_limits(report: mut gpu_report, wide: uint64*) {", "    unsafe {", "        val words = wide as void* as uint32*"]
    lines.extend("        " + p[0] for p in props)
    lines += ["    }", "}"]

    base = root.find("types/type[@name='VkPhysicalDeviceFeatures']")
    base_flags = ["vk_" + snake(m.findtext("name")) for m in base.findall("member") if vulkan(m)]
    for m in base.findall("member"):
        if vulkan(m):
            field = m.findtext("name")
            docs["vk_" + snake(field)].append("VkPhysicalDeviceFeatures." + field)
    if len(base_flags) != 55:
        raise ValueError("Review VkPhysicalDeviceFeatures2 base layout")
    enums.append(("Vulkan 1.0 features", base_flags))
    lines += ["", "unsafe fun record_vulkan_core(report: mut gpu_report, words: uint32*) {", "    unsafe {"]
    lines.extend(f"        report.record(gpu_feature.{flag}, words[{i}] != 0)" for i, flag in enumerate(base_flags))
    lines += ["    }", "}"]

    prepare, collect, flags = [], [], set()
    for name, start, tag, fields, condition in blocks:
        prepare.append([f"// {name}", f"if ({condition}) attach_vulkan_features(data, {start}, {tag})"])
        members = [m.findtext("name") for m in root.find(f"types/type[@name='{name}']").findall("member") if vulkan(m)][2:]
        body = [f"// {name}", f"if (words[{2 * start}] != 0) {{"]
        for i, (field, member) in enumerate(zip(fields, members, strict=True)):
            docs[field].append(f"{name}.{member}")
            body.append(f"    report.record(gpu_feature.{field}, words[{2 * start + 4 + i}] != 0)")
        collect.append([*body, "}"])
        flags.update(fields)
    enums.append(("Vulkan feature bits, including promoted core features", sorted(flags)))
    before = group_calls(lines, prepare, "build_chain", "report: mut gpu_report, api: uint32, data: uint64*", "report, api, &data[0]", True)
    after = group_calls(lines, collect, "read_chain", "report: mut gpu_report, words: uint32*", "report, words", True)
    _, start, _, fields, _ = blocks[-1]
    capacity = start + 2 + (len(fields) + 1) // 2
    lines += [
        "",
        "// VkPhysicalDeviceFeatures2 and all aligned pNext nodes live in this one frame.",
        "// Only read attached nodes. Storage reserved for absent extensions has no",
        "// sType, so unqueried feature bits cannot overwrite unknown with false.",
        "unsafe fun query_vulkan_features(report: mut gpu_report, api: uint32, device: void*, query: vk_get_info) {",
        f"    var data: uint64[{capacity}] = {{}}",
        "    data[0] = 1000059000",
        "    unsafe {",
        *("        " + call for call in before),
        "        query(device, &data[0] as void*)",
        "        record_vulkan_core(report, &data[2] as void* as uint32*)",
        "        val words = &data[0] as void* as uint32*",
        *("        " + call for call in after),
        "    }",
        "}",
        "#endif",
    ]
    return enums, "\n".join(lines) + "\n"


def native_docs(docs, source, backend):
    selectors = dict(re.findall(r'val (\w+) = sel_registerName\(c"([^"]+)"\)', source))
    query = ""
    for line in source.splitlines():
        if line.startswith(("private fun ", "fun ")):
            query = ""
        if m := re.search(r"// (D3D12_(?:FEATURE_)?[A-Z0-9_]+)", line):
            query = m[1].replace("D3D12_OPTIONS", "D3D12_FEATURE_D3D12_OPTIONS")
        if m := re.search(r'metal_property\(.*?gpu_feature\.(\w+), c"([^"]+)"', line):
            docs[m[1]].append("MTLDevice." + m[2])
        if m := re.search(r"report\.copy_feature\(gpu_feature\.(\w+), gpu_feature\.(\w+)\)", line):
            docs[m[1]].append(m[2])
        if m := re.search(r"report\.record\(gpu_feature\.(\w+), (.+)\)$", line):
            name, expr = m.groups()
            if name in COMMON:
                docs[name].append(backend)
            elif name.startswith("metal_"):
                if match := re.search(r"test\(device, (\w+), (\d+)\)", expr):
                    docs[name].append(f"MTLDevice.{selectors[match[1]]} {match[2]}")
                elif match := re.fullmatch(r"(metal4 && )?apple(\d+)", expr):
                    docs[name].append(("Metal 4 and " if match[1] else "") + f"Apple GPU family {match[2]} or later")
                elif expr in ("mac2", "metal3 && mac2"):
                    docs[name].append(("Metal 3 and " if expr.startswith("metal3") else "") + "Mac GPU family 2")
                elif "read_write_texture_tier" in name:
                    docs[name].append("MTLDevice.readWriteTextureSupport")
                elif "argument_buffers_tier" in name:
                    docs[name].append("MTLDevice.argumentBuffersSupport")
            elif name.startswith("d3d12_"):
                if name.startswith("d3d12_shader_model_"):
                    docs[name].append("D3D12_FEATURE_SHADER_MODEL")
                elif name.startswith("d3d12_root_signature_"):
                    docs[name].append("D3D12_FEATURE_ROOT_SIGNATURE")
                elif name.startswith("d3d12_feature_level_"):
                    docs[name].append("D3D12_FEATURE_FEATURE_LEVELS")
                elif query:
                    docs[name].append(query)
            elif name.startswith("vk_memory_heap_"):
                docs[name].append("VkMemoryHeap.flags")
            elif name.startswith("vk_memory_property_"):
                docs[name].append("VkMemoryType.propertyFlags")
            elif name.startswith(("vk_queue_video_decode_", "vk_queue_video_encode_")):
                docs[name].append("VkQueueFamilyVideoPropertiesKHR.videoCodecOperations")
            elif name.startswith("vk_queue_global_priority_"):
                docs[name].append("VkQueueFamilyGlobalPriorityProperties.priorities")
            elif name == "vk_queue_query_result_status":
                docs[name].append("VkQueueFamilyQueryResultStatusPropertiesKHR.queryResultStatusSupport")
            elif name == "vk_queue_transfer":
                docs[name].append("Transfer operations including implicit graphics and compute support")
            elif name.startswith("vk_queue_"):
                docs[name].append("VkQueueFamilyProperties.queueFlags")
            elif name.startswith("vk_subgroup_op_"):
                docs[name].append("VkPhysicalDeviceSubgroupProperties.supportedOperations")
        if "d3d_queues(report, device," in line:
            for name in re.findall(r"gpu_feature\.(\w+)", line):
                doc = "D3D12_FEATURE_COMMAND_QUEUE_PRIORITY" if name.endswith("_priority") else "D3D12_FEATURE_FENCE_BARRIERS"
                docs[name].append(doc)
        if "d3d_texture(report, device," in line:
            for name in re.findall(r"gpu_feature\.(\w+)", line):
                docs[name].append("D3D12_FEATURE_FORMAT_SUPPORT")


def catalogue(groups, notice, docs):
    path = DEST / "gpu_features.jvav"
    assigned = set()
    ordered = []
    if path.exists():
        block = path.read_text().split("enum gpu_feature {", 1)[1].split("}", 1)[0]
        block = re.sub(r"/\*.*?\*/", "", block, flags=re.S)
        current = re.sub(r"//.*", "", block)
        previous = re.findall(r"\b[a-z][a-z0-9_]*\b", current)
        expected = list(dict.fromkeys(f for _, names in groups for f in names))
        if previous != expected:
            # Retain ordinals, even when an SDK retires a feature or promotes it.
            for part in block.split("// ")[1:]:
                title, names = part.split("\n", 1)
                entries = re.findall(r"\b[a-z][a-z0-9_]*\b", names)
                ordered.append((title, entries))
                assigned.update(entries)
    for title, names in groups:
        additions = [n for n in dict.fromkeys(names) if n not in assigned]
        if additions:
            ordered.append((title, additions))
            assigned.update(additions)

    lines = ["#if target.desktop", "namespace std.system.graphics", "", notice.rstrip(), "",
             "/** Capabilities reported by the active graphics API. Backend-prefixed entries",
             " * identify native feature bits, tiers, families and extension advertisements. */",
             "enum gpu_feature {"]
    for title, entries in ordered:
        if lines[-1].endswith(","):
            lines.append("")
        lines.append("    // " + title)
        for item in entries:
            refs = list(dict.fromkeys(docs[item]))
            if refs:
                lines.append("    /** " + ", ".join(refs) + ". */")
            lines.append(f"    {item},")
    lines[-1] = lines[-1].rstrip(",")
    lines.extend(["}", "", f"constexpr val gpu_feature_count: usize = {len(assigned)}", "#endif"])
    path.write_text("\n".join(lines) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("registry", type=Path)
    root = ET.parse(parser.parse_args().registry).getroot()
    revision = "".join(root.find('.//type[name="VK_HEADER_VERSION"]').itertext()).split()[-1]
    props = (DEST.parents[3] / "packages/vulkan/src/properties.jvav").read_text()
    license_text = props[props.index("// Copyright"):props.index("namespace vulkan")]
    notice = f"// Generated by tools/hardware/gpu_features.py from Vulkan-Headers revision {revision}.\n" + license_text
    docs = defaultdict(list)
    vk_groups, code = vk_source(root, notice, docs)
    groups = [("Common capabilities", COMMON)]
    for prefix, label in [("metal", "Metal"), ("d3d12", "Direct3D 12")]:
        native = (DEST / f"gpu_{prefix}.jvav").read_text()
        features = list(dict.fromkeys(re.findall(r"\bgpu_feature\.(" + prefix + r"_[a-z0-9_]+)", native)))
        native_docs(docs, native, label)
        groups.append((label, features))
    probes = (DEST / "gpu_vulkan.jvav").read_text()
    native_docs(docs, probes, "Vulkan")
    masks = list(dict.fromkeys(re.findall(r"\bgpu_feature\.(vk_(?:subgroup_op|queue|memory_heap|memory_property)_[a-z0-9_]+)", probes)))
    groups += vk_groups + [("Vulkan memory types, heaps and queue operations", masks)]
    owners = {}
    for label, names in groups:
        for name in names:
            if name in owners:
                raise ValueError(f"{name} names both {owners[name]} and {label}")
            owners[name] = label
    catalogue(groups, notice, docs)
    (DEST / "gpu_vulkan_features.jvav").write_text(code)


if __name__ == "__main__":
    main()
