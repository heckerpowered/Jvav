#!/usr/bin/env python3
"""Regenerate the names and selectors needed for optional GPU format queries."""
import argparse
from collections import defaultdict
from pathlib import Path
import re
from xml.etree import ElementTree as ET

DEST = Path(__file__).resolve().parents[2] / "src/stdlib/system/desktop"

# The names shared by the three APIs use the same spelling as the public enum.
VK_NAMES = {
    "sampled_image": "sampled",
    "storage_image": "storage",
    "storage_image_atomic": "storage_atomic",
    "uniform_texel_buffer": "texel_buffer",
    "color_attachment_blend": "blend",
    "blit_src": "blit_source",
    "blit_dst": "blit_destination",
    "sampled_image_filter_linear": "linear_filter",
    "sampled_image_filter_cubic": "cubic_filter",
    "transfer_src": "transfer_source",
    "transfer_dst": "transfer_destination",
    "sampled_image_filter_minmax": "minmax_filter",
    "sampled_image_ycbcr_conversion_linear_filter": "ycbcr_conversion_linear_filter",
    "sampled_image_ycbcr_conversion_separate_reconstruction_filter": "ycbcr_separate_reconstruction_filter",
    "sampled_image_ycbcr_conversion_chroma_reconstruction_explicit": "ycbcr_explicit_reconstruction",
    "sampled_image_ycbcr_conversion_chroma_reconstruction_explicit_forceable": "ycbcr_forceable_reconstruction",
    "disjoint": "disjoint_planes",
    "sampled_image_depth_comparison": "sampled_depth_comparison",
    "copy_image_indirect_dst": "copy_image_indirect_destination",
}


def available(node):
    return all("vulkan" in node.get(key, "vulkan").split(",") for key in ("api", "supported"))


def vk_formats(root):
    values = {}
    aliases = {}
    owners = defaultdict(set)
    for e in root.findall("enums[@name='VkFormat']/enum"):
        if not available(e) or not e.get("value"):
            continue
        name = e.get("name")
        values[name] = int(e.get("value"))
        owners[name].add("1.0")
    for group in [*root.findall("feature"), *root.findall("extensions/extension")]:
        if not available(group):
            continue
        for req in group.findall("require"):
            if not available(req):
                continue
            for e in req.findall("enum[@extends='VkFormat']"):
                if not available(e):
                    continue
                name = e.get("name")
                if e.get("alias"):
                    aliases[name] = e.get("alias")
                elif e.get("value"):
                    values[name] = int(e.get("value"), 0)
                elif e.get("offset"):
                    ext = int(e.get("extnumber", group.get("number")))
                    values[name] = 1000000000 + (ext - 1) * 1000 + int(e.get("offset"))
                owners[name].add(group.get("name") if group.tag == "extension" else group.get("number"))
    for alias, base in aliases.items():
        while base in aliases:
            base = aliases[base]
        owners[base].update(owners[alias])
    for name, value in sorted(values.items(), key=lambda p: p[1]):
        if value == 0:
            continue
        conditions = []
        for owner in sorted(owners[name]):
            if owner.startswith("VK_"):
                conditions.append(f'report.advertised("{owner}")')
            else:
                major, minor = map(int, owner.split("."))
                conditions.append(f"api >= {hex(major << 22 | minor << 12)}")
        guard = "" if "1.0" in owners[name] else " || ".join(conditions)
        yield value, name, guard


def vk_bits(root):
    bits = {}
    for e in [*root.findall("enums[@name='VkFormatFeatureFlagBits2']/enum"), *root.findall(".//enum[@extends='VkFormatFeatureFlagBits2']")]:
        if not e.get("bitpos") or "RESERVED" in e.get("name") or not available(e):
            continue
        name = e.get("name").removeprefix("VK_FORMAT_FEATURE_2_").split("_BIT")[0].lower()
        bits[int(e.get("bitpos"))] = VK_NAMES.get(name, name)
    lines = ["", "fun record_vulkan_format_bits(item: mut gpu_format_report, optimal: uint64, linear: uint64, buffer: uint64, wide: bool, explicit_transfer: bool) {"]
    for bit, name in sorted(bits.items()):
        aspect = "optimal"
        if name in ("texel_buffer", "storage_texel_buffer", "storage_texel_buffer_atomic", "vertex_buffer", "acceleration_structure_vertex_buffer", "acceleration_structure_radius_buffer"):
            aspect = "buffer"
        elif name == "linear_color_attachment":
            aspect = "linear"
        guard = "if (wide) " if bit >= 31 else ""
        if name in ("transfer_source", "transfer_destination"):
            guard = "if (explicit_transfer) "
        lines.append(f"    {guard}item.record(gpu_format_feature.{name}, ({aspect} & {hex(1 << bit)}) != 0)")
    return [*lines, "}"]


def dxgi_formats(header):
    names = dict((int(code, 0), name) for name, code in re.findall(r"\b(DXGI_FORMAT_\w+)\s*=\s*(0x[\da-fA-F]+|\d+)", header.read_text()))
    # DirectX-Headers also defines these formats beyond the MinGW header.
    names.setdefault(189, "DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE")
    names.setdefault(190, "DXGI_FORMAT_SAMPLER_FEEDBACK_MIP_REGION_USED_OPAQUE")
    names.setdefault(191, "DXGI_FORMAT_A4B4G4R4_UNORM")
    return [(code, name, "") for code, name in sorted(names.items()) if 0 < code < 0xffffffff]


def metal_formats(header):
    names = re.findall(r"^\s*(MTLPixelFormat\w+)\s+.*?=\s*(\d+)", header.read_text(), re.M)
    return [(int(code), name, "") for name, code in names if name not in ("MTLPixelFormatInvalid", "MTLPixelFormatUnspecialized")]


def emit(api, os, items, params, args, probe, extra=(), notice=""):
    lines = [f"#if target.{os}", "namespace std.system.graphics.detail", "", "import std.system.graphics", "",
             "// Generated by tools/hardware/gpu_formats.py."]
    if notice:
        lines.append(notice.rstrip())
    lines.extend(extra)
    calls = []
    for i in range(0, len(items), 32):
        function = f"{api}_formats_{i // 32}"
        lines.extend(["", f"private fun {function}({params}) {{"])
        calls.append(f"    {function}({args})")
        for value, name, condition in items[i:i + 32]:
            guard = f"if ({condition}) " if condition else ""
            lines.append(f'    {guard}{probe}, {value}, "{name}")')
        lines.append("}")
    lines.extend(["", f"fun collect_{api}_formats({params}) {{", *calls, "}", "#endif"])
    (DEST / f"gpu_{api}_formats.jvav").write_text("\n".join(lines) + "\n")
    print(f"{api}: {len(items)} named formats")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--registry", type=Path)
    parser.add_argument("--metal", type=Path)
    parser.add_argument("--dxgi", type=Path)
    options = parser.parse_args()
    if options.registry:
        root = ET.parse(options.registry).getroot()
        props = (DEST.parents[3] / "packages/vulkan/src/properties.jvav").read_text()
        notice = props[props.index("// Copyright"):props.index("namespace vulkan")]
        emit("vulkan", "desktop", list(vk_formats(root)), "report: mut gpu_report, api: uint32, reader: vulkan_format_reader", "report, api, reader", "reader.read(report", vk_bits(root), notice)
    if options.metal:
        emit("metal", "darwin", metal_formats(options.metal), "report: mut gpu_report, family: int", "report, family", "metal_format(report, family")
    if options.dxgi:
        emit("d3d12", "windows", dxgi_formats(options.dxgi), "report: mut gpu_report, device: d3d_queries", "report, device", "d3d_format(report, device")


if __name__ == "__main__":
    main()
