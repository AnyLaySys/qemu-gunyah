#!/usr/bin/env python3

import argparse
import os
import re
import struct
import sys

FDT_MAGIC = 0xD00DFEED
FDT_BEGIN_NODE = 0x01
FDT_END_NODE = 0x02
FDT_PROP = 0x03
FDT_NOP = 0x04
FDT_END = 0x09

FDT_VERSION = 17
FDT_LAST_COMP_VERSION = 16

HEADER_FORMAT = ">10I"
HEADER_SIZE = struct.calcsize(HEADER_FORMAT)
RESERVE_ENTRY_SIZE = 16

class FdtError(ValueError):
    pass

def node(name, props=None, children=None):

    return {
        "name": name,
        "props": list(props) if props else [],
        "children": list(children) if children else [],
    }

def add_prop(target, name, value):

    target["props"].append((name, value))
    return target

def add_child(target, child):

    target["children"].append(child)
    return child

def _u32(value):

    return struct.pack(">I", value & 0xFFFFFFFF)

def cell32(*values):

    return b"".join(_u32(v) for v in values)

def cell64(*values):

    out = bytearray()
    for value in values:
        value &= 0xFFFFFFFFFFFFFFFF
        out += _u32(value >> 32)
        out += _u32(value & 0xFFFFFFFF)
    return bytes(out)

def be64(*values):

    return b"".join(struct.pack(">Q", v & 0xFFFFFFFFFFFFFFFF) for v in values)

def string(text):

    return text.encode("utf-8") + b"\0"

def strings(*items):

    return b"".join(string(item) for item in items)

def _pad4(buf):

    buf.extend(b"\0" * (-len(buf) % 4))

def serialize(root, boot_cpuid_phys=0, mem_rsv=()):

    string_blob = bytearray()
    string_offsets = {}

    def intern(name):

        if name not in string_offsets:
            string_offsets[name] = len(string_blob)
            string_blob.extend(name.encode("utf-8"))
            string_blob.append(0)
        return string_offsets[name]

    struct_blob = bytearray()

    def emit(node_):
        emit_token = struct_blob.extend
        emit_token(_u32(FDT_BEGIN_NODE))
        emit_token(node_["name"].encode("utf-8") + b"\0")
        _pad4(struct_blob)
        for prop_name, prop_value in node_["props"]:
            emit_token(_u32(FDT_PROP))
            emit_token(_u32(len(prop_value)))
            emit_token(_u32(intern(prop_name)))
            emit_token(prop_value)
            _pad4(struct_blob)
        for child in node_["children"]:
            emit(child)
        emit_token(_u32(FDT_END_NODE))

    emit(root)
    struct_blob.extend(_u32(FDT_END))
    _pad4(struct_blob)

    reserve_blob = bytearray()
    for address, size in mem_rsv:
        reserve_blob.extend(be64(address, size))
    reserve_blob.extend(be64(0, 0))

    off_mem_rsvmap = HEADER_SIZE
    off_dt_struct = off_mem_rsvmap + len(reserve_blob)
    off_dt_strings = off_dt_struct + len(struct_blob)
    totalsize = off_dt_strings + len(string_blob)
    totalsize = (totalsize + 7) & ~7

    header = struct.pack(
        HEADER_FORMAT,
        FDT_MAGIC,
        totalsize,
        off_dt_struct,
        off_dt_strings,
        off_mem_rsvmap,
        FDT_VERSION,
        FDT_LAST_COMP_VERSION,
        boot_cpuid_phys,
        len(string_blob),
        len(struct_blob),
    )

    blob = bytearray(header)
    blob.extend(reserve_blob)
    blob.extend(struct_blob)
    blob.extend(string_blob)
    blob.extend(b"\0" * (totalsize - len(blob)))
    return bytes(blob)

def _check(condition, message):
    if not condition:
        raise FdtError(message)

def _align4(offset):
    return (offset + 3) & ~3

def _read_cstring(buf, start):

    stop = buf.find(b"\0", start)
    _check(stop >= 0, "unterminated string at offset %d" % start)
    return buf[start:stop].decode("utf-8"), stop + 1

def parse_dtb(blob):

    _check(isinstance(blob, (bytes, bytearray)), "blob must be bytes")
    _check(len(blob) >= HEADER_SIZE, "blob is smaller than the FDT header")

    fields = struct.unpack_from(HEADER_FORMAT, blob, 0)
    header = dict(zip((
        "magic", "totalsize", "off_dt_struct", "off_dt_strings",
        "off_mem_rsvmap", "version", "last_comp_version", "boot_cpuid_phys",
        "size_dt_strings", "size_dt_struct",
    ), fields))

    _check(header["magic"] == FDT_MAGIC, "bad magic 0x%08x" % header["magic"])
    _check(header["version"] >= 16,
           "unsupported version %d" % header["version"])
    _check(header["totalsize"] <= len(blob),
           "totalsize %d exceeds blob length %d"
           % (header["totalsize"], len(blob)))
    _check(header["off_mem_rsvmap"] % 8 == 0,
           "memory reservation block is not 8-byte aligned")
    _check(header["off_dt_struct"] % 4 == 0,
           "structure block is not 4-byte aligned")
    _check(header["off_dt_struct"] + header["size_dt_struct"]
           <= header["totalsize"], "structure block runs past totalsize")
    _check(header["off_dt_strings"] + header["size_dt_strings"]
           <= header["totalsize"], "strings block runs past totalsize")
    _check(header["off_dt_strings"] % 4 == 0,
           "strings block is not 4-byte aligned")

    strings_blob = blob[header["off_dt_strings"]:
                        header["off_dt_strings"] + header["size_dt_strings"]]
    struct_end = header["off_dt_struct"] + header["size_dt_struct"]
    position = header["off_dt_struct"]

    root = None
    stack = []
    while True:
        _check(position + 4 <= struct_end,
               "structure block ended without FDT_END")
        token = struct.unpack_from(">I", blob, position)[0]
        position += 4

        if token == FDT_BEGIN_NODE:
            name, position = _read_cstring(blob, position)
            position = _align4(position)
            new_node = node(name)
            if stack:
                stack[-1]["children"].append(new_node)
            else:
                _check(root is None, "more than one root node")
                root = new_node
            stack.append(new_node)
        elif token == FDT_END_NODE:
            _check(stack, "FDT_END_NODE with no open node")
            stack.pop()
        elif token == FDT_PROP:
            _check(stack, "FDT_PROP outside of any node")
            _check(position + 8 <= struct_end, "truncated FDT_PROP header")
            length, name_offset = struct.unpack_from(">II", blob, position)
            position += 8
            _check(position + length <= struct_end,
                   "property value runs past the structure block")
            _check(name_offset < header["size_dt_strings"],
                   "property name offset is outside the strings block")
            prop_name, _ = _read_cstring(strings_blob, name_offset)
            prop_value = bytes(blob[position:position + length])
            position = _align4(position + length)
            stack[-1]["props"].append((prop_name, prop_value))
        elif token == FDT_NOP:
            continue
        elif token == FDT_END:
            break
        else:
            raise FdtError("bad structure token 0x%08x at offset %d"
                           % (token, position - 4))

    _check(not stack, "unbalanced FDT_END_NODE")
    _check(root is not None, "no root node")
    _check(position == struct_end,
           "size_dt_struct does not match parsed structure block")
    return header, root

def node_at(root, path):

    _check(path.startswith("/"), "path must be absolute: %r" % path)
    current = root
    for part in path.strip("/").split("/") if path.strip("/") else ():
        for child in current["children"]:
            if child["name"] == part:
                current = child
                break
        else:
            raise FdtError("no such node: %s" % path)
    return current

def get_prop(node_, name, default=None):

    for prop_name, prop_value in node_["props"]:
        if prop_name == name:
            return prop_value
    return default

def walk(node_):

    yield node_
    for child in node_["children"]:
        yield from walk(child)

GUNYAH_SIZE_MAX = 0x02000000

GUNYAH_SIZE_MAX_FLOOR = 0x100000000
GIB = 1 << 30

def _size_max(mem_base, mem_size):

    top = mem_base + mem_size
    rounded = (top + GIB - 1) & ~(GIB - 1)
    return max(rounded, GUNYAH_SIZE_MAX_FLOOR)

def build_guest_tree(mem_base=0x880000000, mem_size=0x20000000,
                     uart_base=0x09000000, vcpu_id=0, minimal=False,
                     no_dtb_patch=False, protected=False, fw_base=None,
                     fw_size_max=0, dma_size=0, disk=False, vcpu_count=1,
                     initrd_size=0, append="", vsock=False, net=False, system_disk=False):

    uart_name = "pl011@%x" % uart_base
    uart_path = "/" + uart_name

    root = node("")

    add_prop(root, "#address-cells", cell32(2))
    add_prop(root, "#size-cells", cell32(2))
    add_prop(root, "interrupt-parent", cell32(1))
    add_prop(root, "compatible", string("linux,dummy-virt"))
    add_prop(root, "model", string("Gunyah Virtual Machine"))

    chosen = node("chosen")
    add_prop(chosen, "bootargs",
             string(("earlycon=pl011,mmio32,0x%08x console=ttyAMA0 " % uart_base
                     + append).rstrip()))
    add_prop(chosen, "stdout-path", string(uart_path))
    if initrd_size:
        initrd_base = mem_base + 0x08200000
        add_prop(chosen, "linux,initrd-start", be64(initrd_base))
        add_prop(chosen, "linux,initrd-end", be64(initrd_base + initrd_size))
    add_child(root, chosen)

    memory = node("memory")
    add_prop(memory, "device_type", string("memory"))
    add_prop(memory, "reg", cell64(mem_base, mem_size))
    add_child(root, memory)

    if dma_size:
        dma_base = mem_base + mem_size
        reserved = node("reserved-memory")
        add_prop(reserved, "#address-cells", cell32(2))
        add_prop(reserved, "#size-cells", cell32(2))
        add_prop(reserved, "ranges", b"")
        if disk and not initrd_size:
            aperture = node("gpu-host-visible@9a0000000")
            add_prop(aperture, "no-map", b"")
            add_prop(aperture, "qcom,label", cell32(0x47505500))
            add_prop(aperture, "reg", cell64(0x9a0000000, 0x10000000))
            add_child(reserved, aperture)
        pool = node("restricted_dma_reserved@%x" % dma_base)
        add_prop(pool, "compatible", string("restricted-dma-pool"))
        add_prop(pool, "reg", cell64(dma_base, dma_size))
        add_prop(pool, "qcom,label", cell32(0x444D4100))
        add_prop(pool, "phandle", cell32(2))
        add_child(reserved, pool)
        add_child(root, reserved)

    cpus = node("cpus")
    add_prop(cpus, "#address-cells", cell32(1))
    add_prop(cpus, "#size-cells", cell32(0))
    for i in range(vcpu_count):
        cid = vcpu_id + i
        cpu = node("cpu@%d" % cid)
        add_prop(cpu, "device_type", string("cpu"))
        add_prop(cpu, "compatible", string("arm,armv8"))
        add_prop(cpu, "reg", cell32(cid))
        if vcpu_count > 1:
            add_prop(cpu, "enable-method", string("psci"))
        add_prop(cpu, "phandle", cell32(0x100 + cid))
        add_child(cpus, cpu)
    add_child(root, cpus)

    intc = node("intc")
    add_prop(intc, "compatible", string("arm,gic-v3"))
    add_prop(intc, "interrupt-controller", b"")
    add_prop(intc, "#interrupt-cells", cell32(3))
    add_prop(intc, "#address-cells", cell32(2))
    add_prop(intc, "#size-cells", cell32(2))

    add_prop(intc, "reg",
             cell64(0x08000000, 0x00010000, 0x080A0000, 0x00020000 * vcpu_count))
    add_prop(intc, "phandle", cell32(1))
    add_child(root, intc)

    timer = node("timer")
    add_prop(timer, "compatible", string("arm,armv8-timer"))
    add_prop(timer, "always-on", b"")
    ppi_flags = (((1 << min(vcpu_count, 8)) - 1) << 8) | 0x8
    add_prop(timer, "interrupts",
             cell32(1, 13, ppi_flags,
                    1, 14, ppi_flags,
                    1, 11, ppi_flags,
                    1, 10, ppi_flags))
    add_child(root, timer)

    psci = node("psci")
    add_prop(psci, "compatible", string("arm,psci-0.2"))
    add_prop(psci, "method", string("hvc"))
    add_child(root, psci)

    vm_config = node("gunyah-vm-config")
    add_prop(vm_config, "image-name", string("gh-guest"))
    add_prop(vm_config, "os-type", string("linux"))
    if no_dtb_patch:
        add_prop(vm_config, "vm-attrs", strings("no-dtb-patch"))

    vm_memory = node("memory")
    add_prop(vm_memory, "#address-cells", cell32(2))
    add_prop(vm_memory, "#size-cells", cell32(2))

    add_prop(vm_memory, "base-address", be64(mem_base))

    add_prop(vm_memory, "size-max", be64(_size_max(mem_base, mem_size + dma_size)))
    if protected and fw_base is not None:

        add_prop(vm_memory, "firmware-address", be64(fw_base))
        add_prop(vm_memory, "firmware-size-max", be64(fw_size_max))
    add_child(vm_config, vm_memory)

    if not minimal:
        vm_interrupts = node("interrupts")
        add_prop(vm_interrupts, "config", cell32(1))
        add_child(vm_config, vm_interrupts)

        vm_vcpus = node("vcpus")
        add_prop(vm_vcpus, "affinity", string("proxy"))
        add_child(vm_config, vm_vcpus)

        vm_vdevices = node("vdevices")
        add_prop(vm_vdevices, "generate", string("/hypervisor"))
        add_child(vm_config, vm_vdevices)

    add_child(root, vm_config)

    if disk or initrd_size:
        devices = ("block", "net", "sound", "gpu", "keyboard", "tablet")
        if vsock:
            devices += ("vsock",)
        active = [(index, name) for index, name in enumerate(devices)
                  if name == "vsock" or (disk and (not initrd_size or index == 0 or (net and name == "net")))]
        if system_disk:
            active.append((7, "system-disk"))
        for name, irq in (("uart", 1), *((name, index + 16) for index, name in active)):
            bell = node("bell-" + name)
            add_prop(bell, "vdevice-type", string("doorbell"))
            add_prop(bell, "generate", string("/hypervisor/bell-" + name))
            add_prop(bell, "label", cell32(irq))
            add_prop(bell, "peer-default", b"")
            add_prop(bell, "source-can-clear", b"")
            add_prop(bell, "interrupts", cell32(0, irq, 4))
            add_child(vm_vdevices, bell)

        for index, _ in active:
            base = 0x0a000000 + index * 0x1000
            device = node("virtio_mmio@%x" % base)
            add_prop(device, "compatible", string("virtio,mmio"))
            add_prop(device, "reg", cell64(base, 0x200))
            add_prop(device, "interrupts", cell32(0, 16 + index, 4))
            if dma_size:
                add_prop(device, "memory-region", cell32(2))
            add_prop(device, "dma-coherent", b"")
            add_child(root, device)

        aliases = node("aliases")
        add_prop(aliases, "serial0", string(uart_path))
        add_child(root, aliases)

        clock = node("apb-pclk")
        add_prop(clock, "compatible", string("fixed-clock"))
        add_prop(clock, "#clock-cells", cell32(0))
        add_prop(clock, "clock-frequency", cell32(24000000))
        add_prop(clock, "phandle", cell32(3))
        add_child(root, clock)

    uart = node(uart_name)
    add_prop(uart, "compatible", strings("arm,pl011", "arm,primecell"))
    add_prop(uart, "reg", cell64(uart_base, 0x1000))
    add_prop(uart, "interrupts", cell32(0, 1, 4))
    add_prop(uart, "clock-frequency", cell32(24000000))
    if disk or initrd_size:
        add_prop(uart, "clocks", cell32(3, 3))
        add_prop(uart, "clock-names", strings("uartclk", "apb_pclk"))
    add_child(root, uart)

    return root

def build_guest_dtb(mem_base=0x880000000, mem_size=0x20000000,
                    uart_base=0x09000000, vcpu_id=0, minimal=False,
                    no_dtb_patch=False, protected=False, fw_base=None,
                    fw_size_max=0, dma_size=0, disk=False, vcpu_count=1,
                    initrd_size=0, append="", vsock=False, net=False, system_disk=False):

    return serialize(build_guest_tree(mem_base, mem_size, uart_base, vcpu_id,
                                      minimal, no_dtb_patch, protected,
                                      fw_base, fw_size_max, dma_size, disk,
                                      vcpu_count, initrd_size, append, vsock, net, system_disk))

_PROP_NAME_RE = re.compile(r"^[0-9A-Za-z,._+?#-]+$")
_NODE_NAME_RE = re.compile(r"^[0-9A-Za-z,._+?#@-]+$")

def _quote_name(name):
    if _PROP_NAME_RE.match(name):
        return name
    return '"%s"' % name.replace("\\", "\\\\").replace('"', '\\"')

def _quote_string(text):
    escaped = text.replace("\\", "\\\\").replace('"', '\\"')
    return '"%s"' % escaped

def _string_list(value):

    if not value or value[-1] != 0:
        return None
    parts = value[:-1].split(b"\0")
    if any(part == b"" for part in parts):
        return None
    try:
        texts = [part.decode("utf-8") for part in parts]
    except UnicodeDecodeError:
        return None
    if any(ord(ch) < 0x20 or ord(ch) == 0x7F for text in texts for ch in text):
        return None
    return texts

def _format_value(value):

    if not value:
        return None
    texts = _string_list(value)
    if texts is not None:
        return ", ".join(_quote_string(text) for text in texts)
    if len(value) % 4 == 0:
        cells = struct.unpack(">%dI" % (len(value) // 4), value)
        return "<%s>" % " ".join("0x%08x" % cell for cell in cells)
    return "[%s]" % " ".join("%02x" % byte for byte in value)

def render_dts(root):

    out = ["/dts-v1/;", "", "// generated by tools/mkdtb.py", ""]

    def emit(node_, depth):
        indent = "\t" * (depth + 1)
        if node_ is root:
            out.append("/ {")
        else:
            name = (node_["name"] if _NODE_NAME_RE.match(node_["name"])
                    else _quote_name(node_["name"]))
            out.append("%s%s {" % ("\t" * depth, name))
        for prop_name, prop_value in node_["props"]:
            formatted = _format_value(prop_value)
            name = _quote_name(prop_name)
            if formatted is None:
                out.append("%s%s;" % (indent, name))
            else:
                out.append("%s%s = %s;" % (indent, name, formatted))
        for child in node_["children"]:
            emit(child, depth + 1)
        out.append("%s};" % ("\t" * depth))

    emit(root, 0)
    return "\n".join(out) + "\n"

def selftest():

    blob = build_guest_dtb()
    header, root = parse_dtb(blob)

    assert header["magic"] == FDT_MAGIC
    assert header["version"] == FDT_VERSION
    assert header["last_comp_version"] == FDT_LAST_COMP_VERSION
    assert header["boot_cpuid_phys"] == 0
    assert header["totalsize"] == len(blob)
    assert header["totalsize"] % 8 == 0
    assert header["off_mem_rsvmap"] % 8 == 0
    assert header["off_dt_struct"] % 4 == 0
    assert header["off_dt_strings"] % 4 == 0
    assert (header["off_dt_struct"] + header["size_dt_struct"]
            == header["off_dt_strings"])
    assert (header["off_dt_strings"] + header["size_dt_strings"]
            <= header["totalsize"])

    rsv = header["off_mem_rsvmap"]
    assert blob[rsv:rsv + RESERVE_ENTRY_SIZE] == b"\0" * RESERVE_ENTRY_SIZE
    assert header["off_dt_struct"] == rsv + RESERVE_ENTRY_SIZE

    assert get_prop(root, "#address-cells") == cell32(2)
    assert get_prop(root, "#size-cells") == cell32(2)
    assert get_prop(root, "interrupt-parent") == cell32(1)
    assert get_prop(root, "compatible") == string("linux,dummy-virt")
    assert get_prop(root, "model") == string("Gunyah Virtual Machine")

    chosen = node_at(root, "/chosen")
    assert get_prop(chosen, "bootargs") == string(
        "earlycon=pl011,mmio32,0x09000000 console=ttyAMA0")
    assert get_prop(chosen, "stdout-path") == string("/pl011@9000000")

    memory = node_at(root, "/memory")
    assert get_prop(memory, "device_type") == string("memory")
    assert get_prop(memory, "reg") == be64(0x880000000, 0x20000000)

    cpu = node_at(root, "/cpus/cpu@0")
    assert get_prop(cpu, "device_type") == string("cpu")
    assert get_prop(cpu, "compatible") == string("arm,armv8")
    assert get_prop(cpu, "reg") == cell32(0)
    assert get_prop(cpu, "phandle") == cell32(0x100)

    intc = node_at(root, "/intc")
    assert get_prop(intc, "interrupt-controller") == b""
    assert get_prop(intc, "phandle") == cell32(1)
    assert get_prop(intc, "reg") == cell64(
        0x08000000, 0x00010000, 0x080A0000, 0x00020000)

    timer = node_at(root, "/timer")
    assert get_prop(timer, "always-on") == b""
    assert len(get_prop(timer, "interrupts")) == 12 * 4

    assert get_prop(node_at(root, "/psci"), "method") == string("hvc")

    vm_memory = node_at(root, "/gunyah-vm-config/memory")
    assert get_prop(vm_memory, "base-address") == be64(0x880000000)
    assert get_prop(vm_memory, "size-max") == be64(
        _size_max(0x880000000, 0x20000000))
    assert get_prop(node_at(root, "/gunyah-vm-config/interrupts"),
                    "config") == cell32(1)
    assert get_prop(node_at(root, "/gunyah-vm-config/vcpus"),
                    "affinity") == string("proxy")
    assert get_prop(node_at(root, "/gunyah-vm-config/vdevices"),
                    "generate") == string("/hypervisor")

    uart = node_at(root, "/pl011@9000000")
    assert get_prop(uart, "compatible") == b"arm,pl011\0arm,primecell\0"
    assert get_prop(uart, "reg") == cell64(0x09000000, 0x1000)
    assert get_prop(uart, "interrupts") == cell32(0, 1, 4)
    assert get_prop(uart, "clock-frequency") == cell32(24000000)

    _, firmware_tree = parse_dtb(build_guest_dtb(mem_size=0x8000000,
                                                dma_size=0x10000000))
    assert get_prop(node_at(firmware_tree, "/memory"), "reg") == cell64(
        0x880000000, 0x8000000)
    pool = node_at(firmware_tree, "/reserved-memory/restricted_dma_reserved@888000000")
    assert get_prop(pool, "compatible") == string("restricted-dma-pool")
    assert get_prop(pool, "reg") == cell64(0x888000000, 0x10000000)
    assert get_prop(pool, "qcom,label") == cell32(0x444D4100)

    assert serialize(root) == blob, "serialize(parse(blob)) changed the blob"

    dts = render_dts(root)
    assert 'compatible = "arm,pl011", "arm,primecell";' in dts
    assert "bootargs = " in dts

    try:
        parse_dtb(blob[:-4])
    except FdtError:
        pass
    else:
        raise AssertionError("truncated blob was accepted")

    nodes = list(walk(root))
    props = sum(len(item["props"]) for item in nodes)
    print("selftest: OK (%d bytes, %d nodes, %d properties)"
          % (len(blob), len(nodes), props))

def _parse_int(text, what):
    try:
        value = int(text, 0)
    except ValueError:
        raise SystemExit("mkdtb: %s: expected an integer, got %r"
                         % (what, text))
    if not 0 <= value <= 0xFFFFFFFFFFFFFFFF:
        raise SystemExit("mkdtb: %s: value out of 64-bit range: %r"
                         % (what, text))
    return value

def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Write the gh Gunyah guest DTB (pure Python).")
    parser.add_argument("out", nargs="?",
                        help="output .dtb path (omit with --selftest)")
    parser.add_argument("--dts-out", metavar="PATH",
                        help="also write a human-readable DTS rendering")
    parser.add_argument("--selftest", action="store_true",
                        help="serialize, parse back and verify the result")
    parser.add_argument("--mem-base", default="0x880000000", metavar="ADDR",
                        help="guest RAM base (default 0x880000000)")
    parser.add_argument("--mem-size", default="0x20000000", metavar="SIZE",
                        help="guest RAM size (default 0x20000000)")
    parser.add_argument("--disk", action="store_true",
                        help="include Linux virtio-mmio devices and doorbells")
    parser.add_argument("--initrd", metavar="PATH",
                        help="initial ramdisk for a directly booted ARM64 Linux Image")
    parser.add_argument("--append", default="", metavar="ARGS",
                        help="append Linux kernel command-line arguments")
    parser.add_argument("--vsock", action="store_true",
                        help="include a virtio-vsock device for direct Linux boot")
    parser.add_argument("--net", action="store_true",
                        help="include a virtio-net device for direct Linux boot")
    parser.add_argument("--system-disk", action="store_true",
                        help="include a second virtio block device for WSLg")
    parser.add_argument("--dma-size", default="0", metavar="SIZE",
                        help="shared DMA pool size above guest RAM")
    parser.add_argument("--uart-base", default="0x09000000", metavar="ADDR",
                        help="PL011 base address (default 0x09000000)")
    parser.add_argument("--no-dtb-patch", action="store_true",
                        help="set vm-attrs = no-dtb-patch so the RM skips "
                             "its DTBO construction during VM_START")
    parser.add_argument("--protected", action="store_true",
                        help="emit firmware-address / firmware-size-max so "
                             "the RM can place a pvmfw parcel")
    parser.add_argument("--fw-base", default=None, metavar="ADDR",
                        help="firmware IPA base (default: mem_base + "
                             "mem_size)")
    parser.add_argument("--fw-size-max", default="0x200000", metavar="SIZE",
                        help="firmware IPA window size (default 2 MiB)")
    parser.add_argument("--minimal", action="store_true",
                        help="omit optional /gunyah-vm-config sub-nodes "
                             "(vdevices, interrupts, vcpus)")
    parser.add_argument("--vcpu-id", default="0", metavar="N",
                        help="vCPU id used for /cpus/cpu@N (default 0)")
    parser.add_argument("--vcpus", default="1", metavar="N",
                        help="number of vCPUs to expose (1..8, default 1)")
    args = parser.parse_args(argv)

    if args.selftest:
        selftest()
        return 0

    if not args.out:
        parser.error("an output .dtb path is required (or use --selftest)")

    mem_base = _parse_int(args.mem_base, "--mem-base")
    mem_size = _parse_int(args.mem_size, "--mem-size")
    dma_size = _parse_int(args.dma_size, "--dma-size")
    if dma_size & 0xfff or (mem_base + mem_size) & 0xfff:
        parser.error("the DMA pool base and size must be page aligned")
    initrd_size = os.path.getsize(args.initrd) if args.initrd else 0
    if args.initrd and (not initrd_size or args.minimal or args.protected or
                        initrd_size + 0x08200000 > mem_size):
        parser.error("--initrd requires a nonempty ramdisk, vdevices and sufficient unprotected RAM")
    if args.vsock and (not args.initrd or not dma_size):
        parser.error("--vsock requires --initrd and a DMA pool")
    if args.disk and (args.minimal or not dma_size):
        parser.error("--disk requires a DMA pool and vdevices")
    if args.system_disk and (not args.initrd or not args.disk):
        parser.error("--system-disk requires --initrd and --disk")
    if args.net and (not args.initrd or not args.disk):
        parser.error("--net requires --initrd and --disk")
    uart_base = _parse_int(args.uart_base, "--uart-base")
    vcpu_id = _parse_int(args.vcpu_id, "--vcpu-id")
    if vcpu_id > 0xFFFF:
        parser.error("--vcpu-id is implausibly large")
    vcpu_count = _parse_int(args.vcpus, "--vcpus")
    if not 1 <= vcpu_count <= 8:
        parser.error("--vcpus must be between 1 and 8")

    fw_base = (_parse_int(args.fw_base, "--fw-base")
               if args.fw_base is not None else mem_base + mem_size)
    fw_size_max = _parse_int(args.fw_size_max, "--fw-size-max")

    tree = build_guest_tree(mem_base=mem_base, mem_size=mem_size,
                           uart_base=uart_base, vcpu_id=vcpu_id,
                           minimal=args.minimal,
                           no_dtb_patch=args.no_dtb_patch,
                           protected=args.protected, fw_base=fw_base,
                           fw_size_max=fw_size_max, dma_size=dma_size,
                           disk=args.disk, vcpu_count=vcpu_count,
                           initrd_size=initrd_size, append=args.append,
                           vsock=args.vsock, net=args.net, system_disk=args.system_disk)
    blob = serialize(tree)
    with open(args.out, "wb") as handle:
        handle.write(blob)

    header, _root = parse_dtb(blob)
    print("wrote %s (%d bytes: header=%d rsvmap=%d struct=%d strings=%d)"
          % (args.out, len(blob), HEADER_SIZE,
             header["off_dt_struct"] - header["off_mem_rsvmap"],
             header["size_dt_struct"], header["size_dt_strings"]))

    if args.dts_out:
        with open(args.dts_out, "w", encoding="utf-8") as handle:
            handle.write(render_dts(tree))
        print("wrote %s (DTS rendering)" % args.dts_out)

    return 0

if __name__ == "__main__":
    sys.exit(main())
