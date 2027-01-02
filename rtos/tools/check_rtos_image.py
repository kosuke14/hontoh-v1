#!/usr/bin/env python3
"""check_rtos_image.py - validate a Hontoh RTOS boot image before flashing.

Auto-detects the input type by magic and applies the constraints that matter
on the TempoTec V1 (Ingenic X1600), where U-Boot boots a legacy uImage at
0x80F00000 and the recovery updater refuses any image larger than the target
NAND partition:

  uImage (0x27051956) - legacy header magic, ih_hcrc, ih_dcrc, ih_size,
                        ih_load/ih_ep against expected addresses, total size.
  ELF (\\x7fELF)       - freestanding MIPS32 kernel constraints: ET_EXEC,
                        32-bit little-endian MIPS, e_entry at the expected
                        address, no PT_INTERP / PT_DYNAMIC segment, no
                        .interp / .dynamic sections.
  anything else       - treated as a raw binary: size limits only.

Exit status: 0 valid, 1 validation failure, 2 usage/IO error.
Python 3 standard library only.
"""

import argparse
import struct
import sys
import zlib

IH_MAGIC = 0x27051956
IH_OS_LINUX = 5
IH_ARCH_MIPS = 5
IH_TYPE_KERNEL = 2
HEADER_SIZE = 64
HEADER_FMT = ">7I4B32s"

ELF_MAGIC = b"\x7fELF"
ELFCLASS32 = 1
ELFDATA2LSB = 1
ET_EXEC = 2
EM_MIPS = 8
PT_DYNAMIC = 2
PT_INTERP = 3

DEFAULT_ENTRY = 0x80F00000
DEFAULT_LOAD = 0x80F00000
DEFAULT_MAX_SIZE = 4 * 1024 * 1024  # stock kernel partition bound, see docs/BOOT.md


def fail(msg, failures):
    failures.append(msg)


def check_uimage(path, buf, max_size, expect_load, expect_entry, failures):
    if len(buf) < HEADER_SIZE:
        fail("uImage shorter than the 64-byte legacy header (%d bytes)" % len(buf), failures)
        return
    (magic, hcrc, timestamp, size, load, entry, dcrc,
     ih_os, ih_arch, ih_type, ih_comp, name) = struct.unpack(HEADER_FMT, buf[:HEADER_SIZE])
    data = buf[HEADER_SIZE:]
    name = name.split(b"\x00", 1)[0].decode("utf-8", "replace")

    if magic != IH_MAGIC:
        fail("bad ih_magic 0x%08X (want 0x%08X)" % (magic, IH_MAGIC), failures)
    if size != len(data):
        fail("ih_size %d does not match payload %d bytes" % (size, len(data)), failures)
    if not data:
        fail("empty payload", failures)

    zeroed = buf[:4] + b"\x00\x00\x00\x00" + buf[8:HEADER_SIZE]
    real_hcrc = zlib.crc32(zeroed) & 0xFFFFFFFF
    if hcrc != real_hcrc:
        fail("ih_hcrc 0x%08X != computed 0x%08X" % (hcrc, real_hcrc), failures)
    real_dcrc = zlib.crc32(data) & 0xFFFFFFFF
    if data and dcrc != real_dcrc:
        fail("ih_dcrc 0x%08X != computed 0x%08X" % (dcrc, real_dcrc), failures)

    if load != expect_load:
        fail("ih_load 0x%08X != expected 0x%08X" % (load, expect_load), failures)
    if entry != expect_entry:
        fail("ih_ep 0x%08X != expected 0x%08X" % (entry, expect_entry), failures)

    if len(buf) > max_size:
        fail("image %d bytes exceeds limit %d" % (len(buf), max_size), failures)

    uncompressed = None
    if ih_comp == 1:  # IH_COMP_GZIP
        import gzip
        try:
            plain = gzip.decompress(data)
            if not plain:
                fail("gzipped payload decompresses to zero bytes", failures)
            uncompressed = len(plain)
        except Exception as exc:  # noqa: BLE001 - report any gzip failure
            fail("gzipped payload does not decompress: %s" % exc, failures)
    elif ih_comp != 0:
        fail("unsupported ih_comp %d (expected 0 none or 1 gzip)" % ih_comp, failures)

    info = ("uImage name=%r os=%d arch=%d type=%d comp=%d payload=%d load=0x%08X entry=0x%08X"
            % (name, ih_os, ih_arch, ih_type, ih_comp, len(data), load, entry))
    if uncompressed is not None:
        info += " uncompressed=%d" % uncompressed
    return info


def _elf_section_names(buf, e_shoff, e_shentsize, e_shnum, e_shstrndx):
    names = set()
    try:
        str_off = struct.unpack_from("<I", buf, e_shoff + e_shstrndx * e_shentsize + 16)[0]
        for i in range(e_shnum):
            base = e_shoff + i * e_shentsize
            sh_name = struct.unpack_from("<I", buf, base)[0]
            end = buf.index(b"\x00", str_off + sh_name)
            names.add(buf[str_off + sh_name:end].decode("latin-1"))
    except (struct.error, ValueError, IndexError):
        pass
    return names


def check_elf(path, buf, max_size, expect_entry, failures):
    if len(buf) < 52:
        fail("truncated ELF header (%d bytes)" % len(buf), failures)
        return
    ei_class, ei_data = buf[4], buf[5]
    (e_type, e_machine, _ver, e_entry, _phoff, e_shoff, _flags, _ehsize,
     e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx) = struct.unpack_from("<HHIIIIIHHHHHH", buf, 16)

    if ei_class != ELFCLASS32:
        fail("ELF is not 32-bit (EI_CLASS=%d)" % ei_class, failures)
    if ei_data != ELFDATA2LSB:
        fail("ELF is not little-endian (EI_DATA=%d)" % ei_data, failures)
    if e_type != ET_EXEC:
        fail("ELF type %d is not ET_EXEC (dynamic PIE?)" % e_type, failures)
    if e_machine != EM_MIPS:
        fail("ELF machine %d is not EM_MIPS" % e_machine, failures)
    if e_entry != expect_entry:
        fail("e_entry 0x%08X != expected 0x%08X" % (e_entry, expect_entry), failures)

    for i in range(e_phnum):
        base = 52 + i * e_phentsize
        if base + 32 > len(buf):
            fail("truncated program header %d" % i, failures)
            break
        p_type = struct.unpack_from("<I", buf, base)[0]
        if p_type == PT_INTERP:
            fail("PT_INTERP present (needs a userspace loader)" , failures)
        if p_type == PT_DYNAMIC:
            fail("PT_DYNAMIC present (linked against dynamic loader)", failures)

    sec_names = _elf_section_names(buf, e_shoff, e_shentsize, e_shnum, e_shstrndx)
    for bad in (".interp", ".dynamic", ".got", ".plt"):
        if bad in sec_names:
            fail("section %s present (userspace ELF)" % bad, failures)

    if len(buf) > max_size:
        fail("ELF %d bytes exceeds limit %d" % (len(buf), max_size), failures)

    info = "ELF entry=0x%08X no PT_INTERP/PT_DYNAMIC %d bytes" % (e_entry, len(buf))
    return info


def check_raw(path, buf, max_size, failures):
    if not buf:
        fail("file is empty", failures)
        return
    if len(buf) > max_size:
        fail("raw binary %d bytes exceeds limit %d" % (len(buf), max_size), failures)
    return "raw binary %d bytes" % len(buf)


def main(argv):
    ap = argparse.ArgumentParser(
        description="Validate a uImage / ELF / raw RTOS boot image.")
    ap.add_argument("file", help="image to check")
    ap.add_argument("--max-size", type=lambda x: int(x, 0), default=DEFAULT_MAX_SIZE,
                    metavar="N",
                    help="maximum total file size in bytes (default %d, the stock "
                         "kernel partition bound; see rtos/docs/BOOT.md)" % DEFAULT_MAX_SIZE)
    ap.add_argument("--expect-entry", type=lambda x: int(x, 0), default=DEFAULT_ENTRY,
                    metavar="ADDR",
                    help="required entry point (default 0x%08X)" % DEFAULT_ENTRY)
    ap.add_argument("--expect-load", type=lambda x: int(x, 0), default=DEFAULT_LOAD,
                    metavar="ADDR",
                    help="required uImage ih_load (default 0x%08X)" % DEFAULT_LOAD)
    args = ap.parse_args(argv)

    try:
        with open(args.file, "rb") as fh:
            buf = fh.read()
    except OSError as exc:
        print("check_rtos_image: cannot read %s: %s" % (args.file, exc), file=sys.stderr)
        return 2

    failures = []
    if buf[:4] == struct.pack(">I", IH_MAGIC):
        info = check_uimage(args.file, buf, args.max_size,
                            args.expect_load, args.expect_entry, failures)
        kind = "uImage"
    elif buf[:4] == ELF_MAGIC:
        info = check_elf(args.file, buf, args.max_size, args.expect_entry, failures)
        kind = "ELF"
    else:
        info = check_raw(args.file, buf, args.max_size, failures)
        kind = "raw"

    if failures:
        for msg in failures:
            print("FAIL %s: %s" % (args.file, msg), file=sys.stderr)
        return 1
    print("OK %s: %s: %s, within %d bytes" % (args.file, kind, info, args.max_size))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
