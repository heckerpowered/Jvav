"""Generate Jvav bindings from Vulkan-Headers' registry/vk.xml and video.xml."""

import argparse
from functools import lru_cache
import math
from pathlib import Path
import re
from textwrap import dedent
import xml.etree.ElementTree as ET

SRC = Path(__file__).parent / "src"
# These two WSI extensions also have trampolines in the desktop loader.
LOADER_EXTENSIONS = {"VK_KHR_surface", "VK_KHR_swapchain"}
GLOBAL_COMMANDS = {
    "vkEnumerateInstanceVersion", "vkEnumerateInstanceExtensionProperties",
    "vkEnumerateInstanceLayerProperties", "vkCreateInstance",
}
GLOBAL_QUERIES = {
    "vkEnumerateInstanceExtensionProperties": "enumerate_instance_extensions",
    "vkEnumerateInstanceLayerProperties": "enumerate_instance_layers",
}
SCALARS = {
    "uint8_t": "uint8", "uint16_t": "uint16", "uint32_t": "uint32", "uint64_t": "uint64",
    "int8_t": "int8", "int16_t": "int16", "int32_t": "int", "int64_t": "int64",
    "size_t": "usize", "int": "int", "char": "char", "float": "float", "double": "double", "void": "void",
    # Native handles and platform types in the desktop 64-bit ABI. Opaque
    # pointees stay opaque so importing vulkan never needs a second SDK.
    "HINSTANCE": "void*", "HWND": "void*", "HMONITOR": "void*", "HANDLE": "void*",
    "SECURITY_ATTRIBUTES": "void", "DWORD": "uint32", "LPCWSTR": "view char16*",
    "Display": "void", "VisualID": "uintptr", "Window": "uintptr", "RROutput": "uintptr",
    "xcb_connection_t": "void", "xcb_visualid_t": "uint32", "xcb_window_t": "uint32",
    "wl_display": "void", "wl_surface": "void", "ubm_device": "void", "ubm_surface": "void",
    "IDirectFB": "void", "IDirectFBSurface": "void", "_screen_context": "void",
    "_screen_window": "void", "_screen_buffer": "void", "zx_handle_t": "uint32",
    "GgpStreamDescriptor": "int", "GgpFrameToken": "uint64",
    "ANativeWindow": "void", "AHardwareBuffer": "void", "CAMetalLayer": "void",
    "IOSurfaceRef": "void*", "MTLDevice_id": "void*", "MTLCommandQueue_id": "void*",
    "MTLBuffer_id": "void*", "MTLTexture_id": "void*", "MTLSharedEvent_id": "void*",
    "OHNativeWindow": "void", "OHBufferHandle": "void", "OH_NativeBuffer": "void",
}


def vulkan(nodes):
    return (node for node in nodes if "vulkan" in node.get("api", "vulkan").split(","))


def name(node):
    return node.get("name") or node.findtext("name") or node.findtext("proto/name")


class Registry:
    def __init__(self, path):
        api = ET.parse(path)
        video = ET.parse(path.with_name("video.xml"))
        self.types = {}
        self.groups = {}
        for source in (api, video):
            self.types.update((name(t), t) for t in vulkan(source.findall("types/type")))
            self.groups.update((name(g), g) for g in source.findall("enums"))
        self.commands = {name(c): c for c in vulkan(api.findall("commands/command"))}
        self.constants = {name(e): e for e in self.groups["API Constants"].findall("enum")}
        self.records = {}
        self.functions = {}
        self.values = {}
        self.version = self.types["VK_HEADER_VERSION"].find("name").tail.strip()
        self.core_version = list(vulkan(api.findall("feature")))[-1].get("number")

        for feature in vulkan(api.findall("feature")):
            self.require(feature, "Vulkan " + feature.get("number"))
        for source in (video, api):
            for extension in source.findall("extensions/extension"):
                if "vulkan" in extension.get("supported", "").split(","):
                    self.require(extension, name(extension))

    def require(self, feature, section):
        for block in vulkan(feature.findall("require")):
            for item in vulkan(block):
                key = name(item)
                if item.tag == "type":
                    self.include(key)
                elif item.tag == "command" and key not in self.functions:
                    command = self.commands[key]
                    if command.get("alias"):
                        command = self.commands[command.get("alias")]
                    params = list(vulkan(command.findall("param")))
                    first = params[0].findtext("type")
                    device = first in ("VkDevice", "VkQueue", "VkCommandBuffer")
                    if feature.get("type") == "instance" or key == "vkGetDeviceProcAddr":
                        device = False
                    self.functions[key] = (section, command, "device" if device else "instance")
                    for arg in [command.find("proto"), *params]:
                        self.include(arg.findtext("type"))
                elif item.tag == "enum":
                    if key in self.constants:
                        item = self.constants[key]
                    if any(k in item.attrib for k in ("value", "bitpos", "offset", "alias")):
                        group = item.get("extends", "API Constants")
                        self.values[key] = (group, item, feature.get("number"))

    def include(self, key):
        if key in SCALARS or key in self.records:
            return
        node = self.types[key]
        category = node.get("category")
        if category in ("define", "include"):
            if key.startswith("VK_STD_") and "_API_VERSION_" in key:
                major, minor, patch = map(int, key.split("_API_VERSION_")[1].split("_"))
                value = str((major << 22) | (minor << 12) | patch)
                self.values[key] = ("API Constants", ET.Element("enum", value=value), None)
            return
        self.records[key] = node
        if node.get("alias"):
            self.include(node.get("alias"))
        elif category == "enum":
            for entry in vulkan(self.groups[key].findall("enum")):
                self.values[name(entry)] = (key, entry, None)
        elif category == "bitmask":
            bits = node.get("bitvalues") or node.get("requires")
            if bits:
                self.include(bits)
            self.include(node.findtext("type"))
        else:
            for field in vulkan(node):
                if field.tag in ("member", "proto", "param"):
                    self.include(field.findtext("type"))

    def number(self, key):
        _, entry, extension = self.values[key]
        if entry.get("alias"):
            return self.number(entry.get("alias"))
        if "bitpos" in entry.attrib:
            return hex(1 << int(entry.get("bitpos")))
        if "offset" in entry.attrib:
            index = int(entry.get("extnumber", extension))
            value = 1_000_000_000 + (index - 1) * 1000 + int(entry.get("offset"))
            return entry.get("dir", "") + str(value)
        value = entry.attrib["value"]
        if value.startswith("VK_STD_"):
            return self.number(value)
        return {"(~0U)": "0xffffffff", "(~1U)": "0xfffffffe", "(~2U)": "0xfffffffd",
                "(~0ULL)": "0xffffffffffffffff", "1000.0F": "1000.0f"}.get(value, value)

    def enum_type(self, group):
        node = self.groups[group]
        if node.get("type") != "bitmask":
            return "int"
        return "uint" + node.get("bitwidth", "32")

    def constant(self, key):
        group, entry, _ = self.values[key]
        value = self.number(key)
        if value.startswith('"'):
            return f'constexpr val {key}: view char* = c{value}'
        if group == "API Constants":
            kind = SCALARS[entry.get("type", "uint32_t")]
        else:
            kind = self.enum_type(group)
        return f"constexpr val {key}: {kind} = {value}"

    def field_type(self, field):
        base = field.findtext("type")
        # Match the original opaque allocator parameter for all commands.
        if base == "VkAllocationCallbacks" and field.tag == "param":
            base = "void"
        prefix = "view " if "const" in (field.text or "") else ""
        pointers = "*" * (field.find("type").tail or "").count("*")
        suffix = field.find("name").tail or ""
        for dimension in field.findall("enum"):
            suffix += dimension.text + dimension.tail
        bounds = re.findall(r"\[(\w+)\]", suffix)
        # C parameters decay to pointers. Jvav fixed arrays use one dimension.
        if not bounds:
            suffix = ""
        elif field.tag == "param":
            suffix = "*"
        else:
            count = math.prod(int(b if b.isdecimal() else self.number(b), 0) for b in bounds)
            suffix = f"[{count}]"
        return prefix + SCALARS.get(base, base) + pointers + suffix

    def canonical(self, key):
        while key in self.records and self.records[key].get("alias"):
            key = self.records[key].get("alias")
        return key

    @lru_cache(None)
    def defaults(self, key):
        """Only offer named construction if all fields have a usable default."""
        if key in ("VkPhysicalDeviceSparseProperties", "VkQueueFamilyProperties"):
            return None
        node = self.records[key]
        result = {}
        for field in vulkan(node.findall("member")):
            kind = self.field_type(field)
            base = self.canonical(field.findtext("type"))
            record = self.records.get(base)
            category = record.get("category") if record is not None else None
            if kind.endswith("]") or ":" in (field.find("name").tail or ""):
                return None
            if name(field) == "sType" and field.get("values"):
                value = field.get("values")
            elif kind.endswith("*") or category in ("handle", "funcpointer") or base == "VkRemoteAddressNV":
                value = "null"
            elif category == "union":
                return None
            elif category == "struct":
                if self.defaults(base) is None:
                    return None
                value = base + "()"
            elif kind in ("float", "double"):
                value = "0.0f" if kind == "float" else "0.0"
            else:
                value = "0"
            result[name(field)] = value
        return result

    def fields(self, node):
        defaults = self.defaults(name(node)) if node.get("category") == "struct" else None
        # Vulkan and StdVideo use consecutive little-endian 32-bit bit fields.
        offset = word = 0
        for field in vulkan(node.findall("member")):
            tail = (field.find("name").tail or "").strip()
            if not tail.startswith(":"):
                offset = 0
                initial = " = " + defaults[name(field)] if defaults else ""
                yield f"    var {name(field)}: {self.field_type(field)}{initial}"
                continue
            width = int(tail[1:])
            if not offset or offset + width > 32:
                word += 1
                offset = 0
                yield f"    var bits{word}: uint32"
            yield f"    var {name(field)} at bits{word}[{offset}..{offset + width - 1}]"
            offset += width

        # A fixed array or union cannot be supplied as a field default.
        # Keep the native layout and initialize the record in addressable storage.
        if not defaults:
            for field in vulkan(node.findall("member")):
                if name(field) == "sType" and field.get("values"):
                    key = name(node)
                    yield ""
                    yield f"    static fun calloc(): {key} {{"
                    yield f"        var storage: {key}[1] = {{}}"
                    yield f"        storage[0].sType = {field.get('values')}"
                    yield "        unsafe { return native_output(&storage[0]) }"
                    yield "    }"

    def parameters(self, node):
        return ", ".join(f"{name(p)}: {self.field_type(p)}" for p in vulkan(node.findall("param")))

    def signature(self, node):
        return f'extern "system" ({self.parameters(node)}) -> {self.field_type(node.find("proto"))}'

    def declaration(self, key):
        node = self.records[key]
        category = node.get("category")
        if node.get("alias"):
            target = node.get("alias")
        elif category in ("struct", "union"):
            return f"{category} {key} {{\n" + "\n".join(self.fields(node)) + "\n}"
        elif category == "handle":
            target = "void*"
        elif category in ("basetype", "bitmask"):
            base = node.findtext("type")
            target = SCALARS.get(base, base) + "*" * node.find("type").tail.count("*")
        elif category == "enum":
            target = self.enum_type(key)
        elif category == "funcpointer":
            target = self.signature(node)
        else:
            raise ValueError(key)
        return f"using {key} = {target}"

    def command(self, key):
        _, node, _ = self.functions[key]
        result = self.field_type(node.find("proto"))
        suffix = "" if result == "void" else ": " + result
        return f"    fun {key}({self.parameters(node)}){suffix}"

    def method(self, key):
        """Bind the owner, access input records in place and derive simple array counts."""
        _, node, level = self.functions[key]
        params = list(vulkan(node.findall("param")))
        types = {name(p): self.field_type(p) for p in params}
        args = {p: p for p in types}
        checks = []
        first = name(params[0])
        if types[first] == "Vk" + level.capitalize():
            del types[first]
            args[first] = "this.handle"

        # Leave byte sizes, in/out counts, optional parallel arrays and pointer
        # graphs explicit. Only combine arrays with an unambiguous element count.
        for count in params:
            n = name(count)
            if types.get(n) != "uint32" or not n.endswith("Count"):
                continue
            arrays = [p for p in params if p.get("len") == n]
            if not arrays or any(p.get("optional", "").startswith("true") or
                                 types[name(p)].count("*") != 1 or "void" in types[name(p)] for p in arrays):
                continue
            length = name(arrays[0]) + ".length"
            limit = f"{length} > uint32.max_value as usize"
            if count.get("optional") != "true":
                limit = f"{length} == 0 || " + limit
            checks.append(f"if ({limit}) throw vulkan_argument_error.invalid_count")
            del types[n]
            args[n] = length + " as uint32"
            for p in arrays:
                field = name(p)
                if p is not arrays[0]:
                    checks.append(f"if ({field}.length != {length}) throw vulkan_argument_error.length_mismatch")
                types[field] = f"span<{types[field][:-1]}>"
                args[field] = field + ".data"

        signature = []
        for p in params:
            field = name(p)
            if field not in types or field == "pAllocator":
                continue
            kind = types[field]
            base = self.records.get(self.canonical(p.findtext("type")))
            if (base is not None and base.get("category") == "struct" and kind.startswith("view ")
                    and kind.count("*") == 1 and not p.get("len") and not p.get("optional")
                    and "VkDeferredOperationKHR" not in types.values()):
                signature.append(f"view {field}: {kind[5:-1]}")
                args[field] = "&" + field
            else:
                signature.append(f"{field}: {kind}")
        if "pAllocator" in types:
            signature.append("pAllocator: view void* = null")

        result = self.field_type(node.find("proto"))
        if key in GLOBAL_QUERIES:
            return dedent(self.output_method(key, params, signature, args, result))
        suffix = "" if result == "void" else ": " + result
        call = "entry_point(" + ", ".join(args.values()) + ")"
        if result != "void":
            call = "return " + call
        body = [f"    unsafe fun {key}({', '.join(signature)}){suffix} {{"]
        body.extend("        " + check for check in checks)
        body.extend(["        unsafe {", f"            val entry_point = this.entries.{key}",
                     "            if (entry_point == null) throw vulkan_error.missing_entry_point",
                     f"            {call}", "        }", "    }"])
        overload = self.output_method(key, params, signature, args, result) if not checks else None
        if overload:
            body.extend(["", overload])
        return "\n".join(body)

    def output_method(self, key, params, signature, args, result):
        """Keep the original pointer methods for custom allocators and pNext chains."""
        out = params[-1]
        kind = out.findtext("type")
        record = self.records.get(self.canonical(kind))
        if record is None or self.field_type(out) != kind + "*" or not signature:
            return None
        category = record.get("category")
        prefix = list(args.values())[:-1]
        declaration = signature[:-1]
        if "pAllocator" in args:
            if params[-2].findtext("type") != "VkAllocationCallbacks":
                return None
            declaration = declaration[:-1]
            prefix[-1] = "null"
        tag = next((m.get("values") for m in vulkan(record.findall("member")) if name(m) == "sType"), None)
        start = ["        unsafe {", f"            val entry_point = this.entries.{key}",
                 "            if (entry_point == null) throw vulkan_error.missing_entry_point"]
        if key in GLOBAL_QUERIES:
            start = ["        unsafe {"]
        if out.get("len"):
            count = params[-2]
            if (out.get("len") != name(count) or self.field_type(count) != "uint32*" or
                    out.get("optional") != "true" or result not in ("void", "VkResult") or
                    not key.startswith(("vkGet", "vkEnumerate")) or
                    any(p.get("len") == name(count) for p in params[:-2])):
                return None
            declaration = declaration[:-1]
            prefix = prefix[:-1]
            return_type = f"enumeration_result<{kind}>"
            target = key if key in GLOBAL_QUERIES else "entry_point"
            call = target + "(" + ", ".join(prefix + ["&count"]) + ", "
            if key == "vkEnumerateDeviceExtensionProperties":
                declaration[-1] += " = null"
            allocate = ["val capacity = count as usize", f"val pool = allocator<{kind}>()",
                        "val data = pool.allocate(capacity)"]
            if tag:
                allocate += [f"fill_bytes(data as void* as byte*, 0, capacity * sizeof({kind}))",
                             f"val output = span<{kind}>(data, capacity)",
                             f"for (var i: usize = 0; i < capacity; i += 1) output[i].sType = {tag}"]
            if result == "void":
                start += ["            var count: uint32 = 0",
                          f"            {call}null)",
                          f"            if (count == 0) return {return_type}(VK_SUCCESS, null, 0, 0)",
                          *("            " + line for line in allocate),
                          f"            {call}data)",
                          f"            return {return_type}(VK_SUCCESS, data, capacity, count as usize)"]
            else:
                start += ["            var status: VkResult = VK_SUCCESS",
                          "            for (var attempt = 0; attempt < 4; attempt += 1) {",
                          "                var count: uint32 = 0",
                          f"                status = {call}null)",
                          "                if (status == VK_INCOMPLETE) continue",
                          "                if (status != VK_SUCCESS || count == 0) break",
                          *("                " + line for line in allocate),
                          f"                status = {call}data)",
                          f"                if (status == VK_SUCCESS) return {return_type}(status, data, capacity, count as usize)",
                          "                pool.deallocate(data, capacity)",
                          "                if (status != VK_INCOMPLETE) break",
                          "            }",
                          f"            return {return_type}(status, null, 0, 0)"]
        elif (category == "handle" and result == "VkResult" and
              (key.startswith("vkCreate") or key == "vkAllocateMemory") and
              "VkDeferredOperationKHR" not in (p.findtext("type") for p in params)):
            return_type = f"handle_result<{kind}>"
            call = ", ".join(prefix + ["&output"])
            start += [f"            var output: {kind} = null",
                      f"            val status = entry_point({call})",
                      f"            if (status != VK_SUCCESS) return {return_type}(status, null)",
                      f"            return {return_type}(status, output)"]
        elif (key.startswith("vkGet") and not out.get("optional") and
              ((result == "void" and category in ("handle", "struct")) or
               (result == "VkResult" and kind in ("VkBool32", "VkSurfaceCapabilitiesKHR", "VkSurfaceCapabilities2KHR",
                                                  "VkImageFormatProperties", "VkImageFormatProperties2",
                                                  "VkDisplayPlaneCapabilitiesKHR", "VkDisplayPlaneCapabilities2KHR")))):
            return_type = kind if result == "void" else f"query_result<{kind}>"
            call = ", ".join(prefix + ["&output[0]"])
            start.append(f"            var output: {kind}[1] = {{}}")
            if tag:
                start.append(f"            output[0].sType = {tag}")
            if result == "void":
                start += [f"            entry_point({call})", "            val value = native_output(&output[0])", "            return value"]
            else:
                start += [f"            val status = entry_point({call})",
                          "            if (status != VK_SUCCESS) {",
                          f"                var empty: {kind}[1] = {{}}",
                          "                val zero = native_output(&empty[0])", f"                return {return_type}(status, zero)",
                          "            }",
                          "            val value = native_output(&output[0])", f"            return {return_type}(status, value)"]
        else:
            return None
        method = GLOBAL_QUERIES.get(key, key)
        qualifier = "" if key in GLOBAL_QUERIES and not declaration else "unsafe "
        return "\n".join([f"    {qualifier}fun {method}({', '.join(declaration)}): {return_type} {{",
                          *start, "        }", "    }"])

    def scoped_factories(self):
        """Pair single-object device factories with their native release commands."""
        for key, (_, node, level) in self.functions.items():
            if level != "device" or not (key.startswith("vkCreate") or key == "vkAllocateMemory"):
                continue
            params = list(vulkan(node.findall("param")))
            if len(params) != 4 or params[0].findtext("type") != "VkDevice":
                continue
            _, info, allocator, output = params
            kind = output.findtext("type")
            if (allocator.findtext("type") != "VkAllocationCallbacks" or output.get("len") or
                    self.records[self.canonical(kind)].get("category") != "handle"):
                continue
            destroy = key.replace("vkCreate", "vkDestroy").replace("vkAllocate", "vkFree")
            if destroy not in self.functions:
                destroy = "vkDestroy" + kind[2:]
            if destroy not in self.functions:
                continue
            release = self.functions[destroy][1]
            if [self.field_type(p) for p in vulkan(release.findall("param"))] != ["VkDevice", kind, "view void*"]:
                continue
            yield f'''    unsafe fun {key}(view info: {info.findtext("type")}): handle_result<{kind}> {{
        unsafe {{
            val destroy = this.device.commands().{destroy}
            if (destroy == null) throw vulkan_error.missing_entry_point
            val result = this.device.{key}(info)
            if (result.status == VK_SUCCESS) this.adopt(result.handle, destroy)
            return result
        }}
    }}'''


def scoped_resources(registry):
    return '''import std.collections

using device_release = extern "system" (VkDevice, void*, view void*) -> void
struct device_resource(val handle: void*, val destroy: device_release)

/**
 * Owns default-allocator resources on one live device. Copies share the list.
 * Finish GPU work before release or the last reference goes out of scope.
 * The caller retains ownership of the device. Externally synchronize access to this scope.
 */
class device_resources(val device: device_dispatch) {
    private val pending = vector<device_resource>()

    /** Transfer a live handle once. Supply its matching default-allocator destroy command. */
    unsafe fun adopt(handle: void*, destroy: device_release) {
        if (handle == null) throw vulkan_argument_error.null_handle
        if (destroy == null) throw vulkan_error.missing_entry_point
        this.pending.push_back(device_resource(handle, destroy))
    }

    /** Destroy in reverse acquisition order. The empty scope can be reused. */
    fun release() {
        while (this.pending.size() != 0) {
            val item = this.pending.pop_back()
            val destroy = item.destroy
            unsafe { destroy(this.device.handle, item.handle, null) }
        }
    }

    ~device_resources() { this.release() }

''' + "\n\n".join(registry.scoped_factories()) + "\n}"


def bound_dispatch(registry, level):
    handle = "Vk" + level.capitalize()
    wrapper = level + "_dispatch"
    table = level + "_commands"
    methods = []
    for key, (section, _, scope) in registry.functions.items():
        if scope == level and key not in GLOBAL_COMMANDS:
            methods.append(registry.method(key))
    return f'''import std.memory
import std.memory.allocator

/** Refer to a live {handle}. The caller owns the native handle and must keep it alive during use. */
unsafe fun bind_{level}(handle: {handle}): {wrapper} {{
    if (handle == null) throw vulkan_argument_error.null_handle
    val pool = allocator<{table}>()
    val entries = pool.allocate(1)
    unsafe {{
        try {{
            load_{level}_commands(handle, entries)
        }} catch {{
            pool.deallocate(entries, 1)
            throw vulkan_error.missing_entry_point
        }}
        return {wrapper}(handle, entries)
    }}
}}

/** Copies share a command table. Releasing the last copy frees only the table. */
class {wrapper} {{
    val handle: {handle}
    private val entries: {table}*

    friend(bind_{level}) private {wrapper}(handle: {handle}, entries: {table}*) {{
        this.handle = handle
        this.entries = entries
    }}

    ~{wrapper}() {{
        unsafe {{ allocator<{table}>().deallocate(this.entries, 1) }}
    }}

    /** Access the raw entry points for capability checks or calls with the original C signature. */
    unsafe fun commands(): view {table}* = this.entries

''' + "\n\n".join(methods) + "\n}"


def dispatch(registry, level):
    handle = "Vk" + level.capitalize()
    lookup = "vkGet" + level.capitalize() + "ProcAddr"
    fields = [f"/** Non-owning references to entry points for one {handle}. Unsupported commands can be null. */",
              f"struct {level}_commands {{"]
    loads = [f"/** Fill every slot. Use the table only with this {level} and its children. */",
             f"unsafe fun load_{level}_commands({level}: {handle}, table: {level}_commands*) {{", "    unsafe {"]
    previous = None
    for key, (section, _, scope) in registry.functions.items():
        if scope != level:
            continue
        if section != previous:
            fields.append("    // " + section)
            previous = section
        fields.append(f"    var {key}: PFN_{key}")
        # The Vulkan loader erases the prototype. Restore it in the matching
        # native function pointer slot without converting the address to an integer.
        owner = "null" if key in GLOBAL_COMMANDS else level
        loads.append(f'        *(&table.{key} as void* as PFN_vkVoidFunction*) = {lookup}({owner}, c"{key}")')
    return "\n".join(fields + ["}", ""] + loads + ["    }", "}"])


def generate(registry):
    # Preserve the documented entry points and layouts of the original package.
    api = (SRC / "vulkan.jvav").read_text()
    properties = (SRC / "properties.jvav").read_text()
    existing = set(re.findall(r"\b(?:val|using|struct|fun) (\w+)", api + properties))
    license_text = properties[properties.index("// Copyright"):properties.index("namespace vulkan")]
    header = f"// Generated by generate.py from Vulkan-Headers {registry.core_version}.{registry.version}.\n" + license_text
    header += "namespace vulkan\n\n"

    aliases, records = [], []
    for key in registry.records:
        if key in existing:
            continue
        decl = registry.declaration(key)
        (aliases if decl.startswith("using ") else records).append(decl)

    major, minor = map(int, registry.core_version.split("."))
    version = (major << 22) | (minor << 12) | int(registry.version)
    constants = [f"constexpr val VK_HEADER_VERSION: uint32 = {registry.version}",
                 f"constexpr val VK_HEADER_VERSION_COMPLETE: uint32 = {version:#010x}"]
    previous = None
    for key in sorted(registry.values, key=lambda k: registry.values[k][0]):
        if key in existing:
            continue
        group = registry.values[key][0]
        if previous != group:
            constants.extend(["", "// " + group])
            previous = group
        constants.append(registry.constant(key))

    imports = [api[api.index("#if target.windows"):api.index("#endif") + len("#endif")]]
    prototypes = []
    previous = None
    for key, (section, node, _) in registry.functions.items():
        prototypes.append(f"using PFN_{key} = {registry.signature(node)}")
        if key in existing or not (section.startswith("Vulkan ") or section in LOADER_EXTENSIONS):
            continue
        if section != previous:
            imports.extend(["", "    // " + section])
            previous = section
        imports.append(registry.command(key))
    imports.append("}")

    for file, body in {
        "types": "\n".join(aliases) + "\n\n" + "\n\n".join(records),
        "constants": "\n".join(constants),
        "commands": "\n".join(imports),
        "prototypes": "\n".join(prototypes),
        "instance_commands": dispatch(registry, "instance"),
        "device_commands": dispatch(registry, "device"),
        "loader_queries": "import std.memory.allocator\n\n" + "\n\n".join(registry.method(key) for key in GLOBAL_QUERIES),
        "instance_dispatch": bound_dispatch(registry, "instance"),
        "device_dispatch": bound_dispatch(registry, "device"),
        "device_resources": scoped_resources(registry),
    }.items():
        if file in ("types", "instance_dispatch", "device_dispatch"):
            body = "import vulkan.detail\n\n" + body
        (SRC / (file + ".jvav")).write_text(header + body + "\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("registry", type=Path)
    generate(Registry(parser.parse_args().registry))
