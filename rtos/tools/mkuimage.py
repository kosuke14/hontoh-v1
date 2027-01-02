#!/usr/bin/env python3
"""mkuimage.py - wrap a raw binary in a legacy U-Boot uImage header.

Emits exactly the image format the stock TempoTec V1 (Ingenic X1600) U-Boot
boots: a 64-byte big-endian legacy image header followed by the untouched
payload ("## Booting kernel from Legacy Image at ...").  The stock header
layout was verified against the V1 xImage; the CRC implementation reproduces
the stock header CRC and data CRC byte-for-byte (see --selftest and
rtos/docs/BOOT.md for the cross-check command).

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
IH_COMP_NONE = 0
IH_COMP_GZIP = 1
COMP_NAMES = {"none": IH_COMP_NONE, "gzip": IH_COMP_GZIP}

# ih_magic, ih_hcrc, ih_time, ih_size, ih_load, ih_ep, ih_dcrc,
# ih_os, ih_arch, ih_type, ih_comp, ih_name[32]
HEADER_FMT = ">7I4B32s"
HEADER_SIZE = 64
NAME_SIZE = 32

DEFAULT_LOAD = 0x80F00000
DEFAULT_ENTRY = 0x80F00000
DEFAULT_NAME = "Hontoh RTOS"
DEFAULT_TIME = 0  # reproducible builds; the stock image uses a build stamp


def crc32(data):
    """U-Boot's CRC32 (zlib polynomial) == Python zlib.crc32."""
    return zlib.crc32(data) & 0xFFFFFFFF


def build_header(data, load, entry, name, timestamp=DEFAULT_TIME, comp=IH_COMP_NONE):
    """Return the 64-byte legacy header for `data` with correct CRCs."""
    name_bytes = name.encode("utf-8")
    if len(name_bytes) >= NAME_SIZE:
        raise ValueError(
            "image name %r is %d bytes, legacy header allows at most %d"
            % (name, len(name_bytes), NAME_SIZE - 1))
    header = struct.pack(
        HEADER_FMT,
        IH_MAGIC,
        0,  # ih_hcrc, patched below
        timestamp & 0xFFFFFFFF,
        len(data),
        load & 0xFFFFFFFF,
        entry & 0xFFFFFFFF,
        crc32(data),
        IH_OS_LINUX,
        IH_ARCH_MIPS,
        IH_TYPE_KERNEL,
        comp,
        name_bytes,
    )
    hcrc = crc32(header)
    return header[:4] + struct.pack(">I", hcrc) + header[8:]


def compress_payload(data, comp_name):
    """Compress the payload as selected by --compress (none/gzip)."""
    if comp_name == "none":
        return data, IH_COMP_NONE
    if comp_name == "gzip":
        import gzip
        return gzip.compress(data, compresslevel=9, mtime=0), IH_COMP_GZIP
    raise ValueError("unknown compression %r (use none or gzip)" % comp_name)


def build_uimage(data, load, entry, name, timestamp=DEFAULT_TIME,
                 comp_name="none"):
    payload, comp_id = compress_payload(data, comp_name)
    return build_header(payload, load, entry, name, timestamp, comp_id) + payload


def parse_header(buf):
    """Parse a 64-byte legacy header into a dict (no validation)."""
    if len(buf) < HEADER_SIZE:
        raise ValueError("truncated header: %d bytes" % len(buf))
    (magic, hcrc, timestamp, size, load, entry, dcrc,
     ih_os, ih_arch, ih_type, ih_comp, name) = struct.unpack(HEADER_FMT, buf[:HEADER_SIZE])
    return {
        "magic": magic,
        "hcrc": hcrc,
        "time": timestamp,
        "size": size,
        "load": load,
        "entry": entry,
        "dcrc": dcrc,
        "os": ih_os,
        "arch": ih_arch,
        "type": ih_type,
        "comp": ih_comp,
        "name": name.split(b"\x00", 1)[0].decode("utf-8", "replace"),
    }


def run_selftest():
    """Build a small image, then verify every field and both CRCs."""
    payload = bytes(range(256)) * 4 + b"Hontoh RTOS selftest payload\x00\x00"
    load, entry, name, stamp = 0x80F00000, 0x80F00000, "Hontoh RTOS", 0

    image = build_uimage(payload, load, entry, name, stamp)
    failures = []

    def check(label, ok):
        print("selftest: %-42s %s" % (label, "ok" if ok else "FAIL"))
        if not ok:
            failures.append(label)

    check("header is 64 bytes", len(image) == HEADER_SIZE + len(payload))
    hdr = parse_header(image)
    check("ih_magic", hdr["magic"] == IH_MAGIC)
    check("ih_os=5 IH_OS_LINUX", hdr["os"] == IH_OS_LINUX)
    check("ih_arch=5 IH_ARCH_MIPS", hdr["arch"] == IH_ARCH_MIPS)
    check("ih_type=2 IH_TYPE_KERNEL", hdr["type"] == IH_TYPE_KERNEL)
    check("ih_comp=0 IH_COMP_NONE", hdr["comp"] == IH_COMP_NONE)
    check("ih_size", hdr["size"] == len(payload))
    check("ih_load", hdr["load"] == load)
    check("ih_ep", hdr["entry"] == entry)
    check("ih_time", hdr["time"] == stamp)
    check("ih_name", hdr["name"] == name)
    check("ih_dcrc", hdr["dcrc"] == crc32(payload))

    zeroed = image[:4] + b"\x00\x00\x00\x00" + image[8:HEADER_SIZE]
    check("ih_hcrc", hdr["hcrc"] == crc32(zeroed))

    # A flipped payload byte must break the data CRC and only that CRC.
    corrupt = bytearray(image)
    corrupt[HEADER_SIZE + 10] ^= 0xFF
    chdr = parse_header(bytes(corrupt))
    check("corrupt data detected by ih_dcrc", chdr["dcrc"] != crc32(corrupt[HEADER_SIZE:]))
    check("corrupt data keeps ih_hcrc valid", chdr["hcrc"] == crc32(bytes(corrupt)[:4] + b"\x00" * 4 + corrupt[8:HEADER_SIZE]))

    # A flipped header byte must break the header CRC.
    corrupt2 = bytearray(image)
    corrupt2[16] ^= 0x01  # inside ih_load
    c2 = parse_header(bytes(corrupt2))
    z2 = bytes(corrupt2[:4] + b"\x00" * 4 + corrupt2[8:HEADER_SIZE])
    check("corrupt header detected by ih_hcrc", c2["hcrc"] != crc32(z2))

    # Overlong name must be rejected, not truncated silently.
    try:
        build_header(b"x", load, entry, "x" * 40)
        check("overlong name rejected", False)
    except ValueError:
        check("overlong name rejected", True)

    if failures:
        print("selftest: %d failure(s)" % len(failures))
        return 1
    print("selftest: all good (%d payload, %d total bytes)" % (len(payload), len(image)))
    return 0


def main(argv):
    ap = argparse.ArgumentParser(
        description="Wrap a raw binary in a legacy U-Boot uImage header.")
    ap.add_argument("--in", dest="infile", metavar="FILE",
                    help="raw payload binary to wrap")
    ap.add_argument("--out", dest="outfile", metavar="FILE",
                    help="uImage file to write")
    ap.add_argument("--load", default="0x%X" % DEFAULT_LOAD, metavar="ADDR",
                    help="ih_load address (default 0x%08X)" % DEFAULT_LOAD)
    ap.add_argument("--entry", default="0x%X" % DEFAULT_ENTRY, metavar="ADDR",
                    help="ih_ep entry address (default 0x%08X)" % DEFAULT_ENTRY)
    ap.add_argument("--name", default=DEFAULT_NAME, metavar="STR",
                    help="image name, max %d bytes (default %r)" % (NAME_SIZE - 1, DEFAULT_NAME))
    ap.add_argument("--time", default="0x%X" % DEFAULT_TIME, metavar="T",
                    help="ih_time stamp (default 0 for reproducible builds)")
    ap.add_argument("--compress", default="none", choices=("none", "gzip"),
                    help="payload compression (default none; gzip sets ih_comp=1)")
    ap.add_argument("--selftest", action="store_true",
                    help="run the built-in selftest and exit")
    args = ap.parse_args(argv)

    if args.selftest:
        return run_selftest()
    if not args.infile or not args.outfile:
        ap.error("--in and --out are required (or use --selftest)")

    try:
        load = int(args.load, 0)
        entry = int(args.entry, 0)
        stamp = int(args.time, 0)
    except ValueError as exc:
        print("mkuimage: bad numeric argument: %s" % exc, file=sys.stderr)
        return 2

    try:
        with open(args.infile, "rb") as fh:
            data = fh.read()
    except OSError as exc:
        print("mkuimage: cannot read %s: %s" % (args.infile, exc), file=sys.stderr)
        return 2
    if not data:
        print("mkuimage: %s is empty" % args.infile, file=sys.stderr)
        return 2

    try:
        image = build_uimage(data, load, entry, args.name, stamp,
                             comp_name=args.compress)
    except ValueError as exc:
        print("mkuimage: %s" % exc, file=sys.stderr)
        return 2

    try:
        with open(args.outfile, "wb") as fh:
            fh.write(image)
    except OSError as exc:
        print("mkuimage: cannot write %s: %s" % (args.outfile, exc), file=sys.stderr)
        return 2

    print("mkuimage: %s: %d payload (%s) + %d header = %d bytes, load=0x%08X entry=0x%08X name=%r"
          % (args.outfile, len(image) - HEADER_SIZE, args.compress, HEADER_SIZE,
             len(image), load, entry, args.name))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
