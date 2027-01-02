#!/usr/bin/env python3
"""mk_asset_image.py - build a HONTOHAS1 read-only asset archive image.

Packs a directory tree into the raw image consumed by the Hontoh RTOS
asset filesystem (rtos/src/fs/assetfs.c, flashed into SPI-NAND with
nandwrite).  See rtos/docs/ASSETS.md for the on-device side.

Archive layout (all integers little-endian):

  header (64 bytes)
    0   char  magic[8]    "HONTOHAS"
    8   u32  version      1
    12  u32  header_size  64
    16  u32  entry_count
    20  u32  table_offset   (16-aligned)
    24  u32  table_size
    28  u32  data_offset    (16-aligned)
    32  u32  total_size     (whole image)
    36  u32  table_crc32    CRC-32 of the entry table bytes
    40  u32  data_crc32     CRC-32 of the data area (0 when --no-data-crc)
    44  u32  flags          bit0 = data_crc32 valid
    48  u32  build_time     unix seconds (0 = deterministic builds)
    52  u16  prefix_len     bytes of the mount prefix in stored paths
    54  u16  reserved
    56  u32  header_crc32   CRC-32 over bytes 0..55 (this field zero)
    60  u32  reserved

  entry table (entry_count records, back to back)
    u16 path_len   bytes, without NUL
    u16 type       0 = file, 1 = directory,
                   2 = zlib-compressed file (raw zlib stream at offset)
    u32 offset     absolute offset in the image (16-aligned)
    u32 size       file size (uncompressed size for type 2)
    u32 crc32      CRC-32 of the (uncompressed) file content
    u8  path       UTF-8, no leading '/'; stored relative to the image
                   root with the mount prefix prepended, e.g.
                   "usr/resource/sonix/fonts/Neon.ttf"
  Entries are sorted by strcmp() byte order (the on-device lookup binary
  searches); directory entries exist only when the source tree contains
  an empty directory - otherwise directories are implicit by prefix.

  data area: each file's bytes at its 16-aligned offset, entry order.

Examples:
  python3 rtos/tools/mk_asset_image.py --root rootfs/usr/resource \
          --prefix /usr/resource --out assets.img
  python3 rtos/tools/mk_asset_image.py --selftest
  python3 rtos/tools/mk_asset_image.py --verify assets.img
"""

import argparse
import os
import struct
import sys
import tempfile
import zlib

MAGIC = b"HONTOHAS"
VERSION = 1
HEADER_SIZE = 64
ALIGN = 16
TYPE_FILE = 0
TYPE_DIR = 1
TYPE_FILE_ZLIB = 2
FLAG_DATA_CRC = 1

MAX_PATH = 500
MAX_ENTRIES = 4096
MAX_TABLE = 65536
MAX_IMAGE = 0x01800000  # 24 MiB: smallest stock rootfs slot (rootfs2, A/B)


def align_up(v, a=ALIGN):
    return (v + a - 1) // a * a


def crc32(data):
    return zlib.crc32(data) & 0xFFFFFFFF


def die(msg):
    print("mk_asset_image: error: %s" % msg, file=sys.stderr)
    sys.exit(1)


# ---------------------------------------------------------------------------
# build
# ---------------------------------------------------------------------------

def walk_files(root):
    """Deterministic (path, relpath) walk: files and empty directories."""
    files, dirs = [], []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        for name in sorted(filenames):
            full = os.path.join(dirpath, name)
            rel = os.path.relpath(full, root)
            files.append((full, rel))
        if not dirnames and not filenames:
            rel = os.path.relpath(dirpath, root)
            if rel != ".":
                dirs.append(rel)
    return files, dirs


def normalize_rel(rel):
    """Archive-relative path with '/' separators, no leading './'."""
    parts = [p for p in rel.replace(os.sep, "/").split("/") if p not in
             ("", ".", "..")]
    return "/".join(parts)


def build_archive(root, prefix, out_path, build_time=0, with_data_crc=True,
                  compress_max_size=0):
    prefix = prefix.strip()
    if not prefix.startswith("/"):
        die("--prefix must be an absolute VFS path (e.g. /usr/resource)")
    prefix_rel = prefix.lstrip("/").strip("/")
    if prefix_rel == "":
        die("refusing to mount the archive at / (empty prefix)")
    if len(prefix_rel.encode("utf-8")) > MAX_PATH:
        die("prefix too long")
    prefix_bytes = prefix_rel.encode("utf-8")
    prefix_len = len(prefix_bytes)

    if not os.path.isdir(root):
        die("root is not a directory: %s" % root)

    files, empty_dirs = walk_files(root)

    entries = []  # [type, path_bytes, offset, size, crc, stored_data]
    for full, rel in files:
        rel_norm = normalize_rel(rel)
        if not rel_norm:
            continue
        stored = prefix_bytes + (b"/" if prefix_bytes else b"") + \
            rel_norm.encode("utf-8")
        if len(stored) > MAX_PATH:
            die("path too long (%d bytes): %s" % (len(stored), stored))
        with open(full, "rb") as f:
            payload = f.read()
        etype = TYPE_FILE
        blob = payload
        if compress_max_size and 0 < len(payload) <= compress_max_size:
            packed = zlib.compress(payload, 9)
            # Only store a compressed copy when it actually wins.
            if len(packed) + 16 < len(payload):
                etype = TYPE_FILE_ZLIB
                blob = packed
        entries.append([etype, stored, 0, len(payload),
                        crc32(payload), blob])

    for rel in empty_dirs:
        rel_norm = normalize_rel(rel)
        stored = prefix_bytes + (b"/" if prefix_bytes else b"") + \
            rel_norm.encode("utf-8")
        entries.append([TYPE_DIR, stored, 0, 0, 0, b""])

    if not entries:
        die("source tree is empty")
    if len(entries) > MAX_ENTRIES:
        die("too many entries (%d > %d)" % (len(entries), MAX_ENTRIES))

    # Deterministic order: strcmp() on the stored path (bytes), then type.
    entries.sort(key=lambda e: (e[1], e[0]))
    for a, b in zip(entries, entries[1:]):
        if a[1] == b[1] and a[0] == b[0]:
            die("duplicate path: %s" % a[1].decode("utf-8", "replace"))

    # Table (offsets filled below), then data.
    table = bytearray()
    for e in entries:
        table += struct.pack("<HHIII", len(e[1]), e[0], 0, e[3], e[4])
        table += e[1]
    table_size = len(table)
    if table_size > MAX_TABLE:
        die("entry table too large (%d > %d bytes)" % (table_size, MAX_TABLE))

    table_offset = HEADER_SIZE
    data_offset = align_up(table_offset + table_size)
    off = data_offset
    for e in entries:
        if e[0] in (TYPE_FILE, TYPE_FILE_ZLIB):
            off = align_up(off)
            e[2] = off
            off += len(e[5])
    total_size = align_up(off)

    if total_size > MAX_IMAGE:
        die("image too large (%d > %d bytes)" % (total_size, MAX_IMAGE))

    # Patch offsets into the table.
    table = bytearray(table)
    pos = 0
    for e in entries:
        struct.pack_into("<I", table, pos + 4, e[2])
        pos += 16 + len(e[1])

    # Header (data CRC patched after assembly; the CRC must cover the
    # actual padded layout).
    flags = FLAG_DATA_CRC if with_data_crc else 0
    hdr = bytearray(HEADER_SIZE)
    struct.pack_into("<8sIIIIIIII", hdr, 0, MAGIC, VERSION, HEADER_SIZE,
                     len(entries), table_offset, table_size, data_offset,
                     total_size, crc32(bytes(table)))
    struct.pack_into("<III", hdr, 40, 0, flags, build_time)
    struct.pack_into("<HH", hdr, 52, prefix_len, 0)
    struct.pack_into("<I", hdr, 56, 0)  # patched below

    # Assemble the image, then compute the data CRC over the real bytes.
    image = bytearray(total_size)
    image[0:HEADER_SIZE] = hdr
    image[table_offset:table_offset + table_size] = table
    for e in entries:
        if e[0] in (TYPE_FILE, TYPE_FILE_ZLIB):
            image[e[2]:e[2] + len(e[5])] = e[5]

    if with_data_crc:
        dcrc = crc32(image[data_offset:total_size])
        struct.pack_into("<I", hdr, 40, dcrc)
        image[40:44] = struct.pack("<I", dcrc)

    # header_crc32: CRC-32 over the 64 header bytes with this field zeroed
    # (the field is still zero in the assembled image at this point).
    hcrc = crc32(bytes(image[0:HEADER_SIZE]))
    struct.pack_into("<I", image, 56, hcrc)

    with open(out_path, "wb") as f:
        f.write(image)

    data_bytes = total_size - data_offset
    nfiles = sum(1 for e in entries if e[0] in (TYPE_FILE, TYPE_FILE_ZLIB))
    nz = sum(1 for e in entries if e[0] == TYPE_FILE_ZLIB)
    print("entries    : %d (%d files, %d dirs, %d compressed)" %
          (len(entries), nfiles,
           sum(1 for e in entries if e[0] == TYPE_DIR), nz))
    print("table      : offset %d, %d bytes" % (table_offset, table_size))
    print("data       : offset %d, %d bytes" % (data_offset, data_bytes))
    print("total size : %d bytes (%.1f KiB)" % (total_size, total_size / 1024))
    print("prefix     : /%s (%d bytes)" % (prefix_rel, prefix_len))
    print("image      : %s" % out_path)
    return total_size


# ---------------------------------------------------------------------------
# parse / verify (mirrors the C parser in rtos/src/fs/assetfs.c)
# ---------------------------------------------------------------------------

def parse_archive(data):
    if len(data) < HEADER_SIZE:
        raise ValueError("image smaller than the header")
    if data[0:8] != MAGIC:
        raise ValueError("bad magic")
    (version, header_size, entry_count, table_offset, table_size,
     data_offset, total_size, table_crc) = struct.unpack_from("<IIIIIIII",
                                                              data, 8)
    (data_crc, flags, build_time) = struct.unpack_from("<III", data, 40)
    (prefix_len,) = struct.unpack_from("<H", data, 52)
    (header_crc,) = struct.unpack_from("<I", data, 56)

    if version != VERSION or header_size != HEADER_SIZE:
        raise ValueError("unsupported version/header size")
    zero = bytearray(data[0:56]) + b"\x00\x00\x00\x00" + data[60:HEADER_SIZE]
    if crc32(bytes(zero)) != header_crc:
        raise ValueError("header CRC mismatch")
    if entry_count == 0 or entry_count > MAX_ENTRIES:
        raise ValueError("bad entry count")
    if table_size > MAX_TABLE or table_size < entry_count * 16:
        raise ValueError("bad table size")
    if data_offset < table_offset + table_size or total_size < data_offset:
        raise ValueError("bad layout")
    if (table_offset | data_offset | total_size) % ALIGN:
        raise ValueError("unaligned layout")
    if len(data) != total_size:
        raise ValueError("image size %d != header total_size %d" %
                         (len(data), total_size))
    table = data[table_offset:table_offset + table_size]
    if crc32(table) != table_crc:
        raise ValueError("table CRC mismatch")
    if flags & FLAG_DATA_CRC and data_crc != 0:
        if crc32(data[data_offset:total_size]) != data_crc:
            raise ValueError("data CRC mismatch")

    entries = []
    pos = 0
    for _ in range(entry_count):
        path_len, etype, offset, size, ecrc = struct.unpack_from(
            "<HHIII", table, pos)
        pos += 16
        if path_len == 0 or pos + path_len > table_size:
            raise ValueError("bad entry at %d" % pos)
        path = bytes(table[pos:pos + path_len])
        pos += path_len
        if etype > TYPE_FILE_ZLIB:
            raise ValueError("bad entry type")
        if path.startswith(b"/"):
            raise ValueError("path with leading slash")
        if etype == TYPE_DIR and (size or offset):
            raise ValueError("dir entry with data")
        if etype == TYPE_FILE and (offset < data_offset or
                                   offset + size > total_size):
            raise ValueError("entry %s out of data bounds" %
                             path.decode("utf-8", "replace"))
        if etype == TYPE_FILE_ZLIB and (offset < data_offset or
                                        offset >= total_size or size == 0):
            raise ValueError("compressed entry %s out of data bounds" %
                             path.decode("utf-8", "replace"))
        entries.append({"path": path, "type": etype, "offset": offset,
                        "size": size, "crc": ecrc})
    if pos != table_size:
        raise ValueError("table has %d trailing bytes" % (table_size - pos))
    return {"entries": entries, "total_size": total_size,
            "data_offset": data_offset, "prefix_len": prefix_len,
            "build_time": build_time, "flags": flags}


def verify_archive(path):
    with open(path, "rb") as f:
        data = f.read()
    try:
        arc = parse_archive(data)
    except ValueError as e:
        die("verify failed: %s" % e)
    bad = 0
    for e in arc["entries"]:
        if e["type"] == TYPE_FILE:
            blob = data[e["offset"]:e["offset"] + e["size"]]
        elif e["type"] == TYPE_FILE_ZLIB:
            obj = zlib.decompressobj()
            try:
                blob = obj.decompress(data[e["offset"]:])
                blob += obj.flush()
            except zlib.error:
                blob = None
            if blob is None or not obj.eof:
                bad += 1
                print("  INFLATE ERROR: %s" %
                      e["path"].decode("utf-8", "replace"))
                continue
            if len(blob) != e["size"]:
                bad += 1
                print("  SIZE MISMATCH: %s (%d != %d)" %
                      (e["path"].decode("utf-8", "replace"),
                       len(blob), e["size"]))
                continue
        else:
            continue
        if crc32(blob) != e["crc"]:
            print("  CRC MISMATCH: %s" %
                  e["path"].decode("utf-8", "replace"))
            bad += 1
    if bad:
        die("verify failed: %d file CRC mismatches" % bad)
    prefix = data[HEADER_SIZE + 16:HEADER_SIZE + 16 + arc["prefix_len"]]
    print("verify OK: %d entries, %d bytes, prefix /%s" %
          (len(arc["entries"]), arc["total_size"],
           prefix.decode("utf-8", "replace")))
    return arc


def list_archive(path):
    arc = verify_archive(path)
    for e in arc["entries"]:
        if e["type"] == TYPE_DIR:
            kind = "d"
        elif e["type"] == TYPE_FILE_ZLIB:
            kind = "z"
        else:
            kind = "-"
        print("%s %10d  %08x  %s" %
              (kind, e["size"], e["crc"],
               e["path"].decode("utf-8", "replace")))


# ---------------------------------------------------------------------------
# selftest: build -> parse -> lookup/read roundtrip
# ---------------------------------------------------------------------------

def selftest():
    ok = True

    def check(name, cond):
        nonlocal ok
        print("  %-52s %s" % (name, "ok" if cond else "FAIL"))
        ok = ok and cond

    with tempfile.TemporaryDirectory() as tmp:
        root = os.path.join(tmp, "root")
        img = os.path.join(tmp, "assets.img")
        font = os.path.join(root, "sonix", "fonts")
        lang = os.path.join(root, "sonix", "languages")
        os.makedirs(font)
        os.makedirs(lang)
        with open(os.path.join(font, "Neon.ttf"), "wb") as f:
            f.write(b"NEON" + bytes(range(256)) * 3)
        with open(os.path.join(font, "Zig.ttf"), "wb") as f:
            f.write(b"")                      # empty file
        with open(os.path.join(lang, "en.json"), "wb") as f:
            f.write(b'{"ok":1}')
        with open(os.path.join(root, "readme.txt"), "wb") as f:
            f.write(b"hello")
        os.makedirs(os.path.join(root, "empty_dir"))  # explicit dir entry

        size = build_archive(root, "/usr/resource", img, build_time=1700000000)
        with open(img, "rb") as f:
            data = f.read()
        arc = parse_archive(data)
        paths = {e["path"]: e for e in arc["entries"]}

        def vpath(rel):
            return ("usr/resource/" + rel).encode()

        check("image size is 16-aligned and matches", size == len(data) ==
              align_up(size))
        check("entry count", len(arc["entries"]) == 5)
        check("prefix stored", arc["prefix_len"] == len(b"usr/resource"))
        # strcmp order == python bytes order for UTF-8
        ordered = sorted(e["path"] for e in arc["entries"])
        check("entries sorted (strcmp order)",
              [e["path"] for e in arc["entries"]] == ordered)
        check("lookup font file",
              paths[vpath("sonix/fonts/Neon.ttf")]["size"] == 4 + 256 * 3)
        check("empty file kept",
              paths[vpath("sonix/fonts/Zig.ttf")]["size"] == 0)
        check("empty dir entry", any(
            e["path"] == vpath("empty_dir") and e["type"] == TYPE_DIR
            for e in arc["entries"]))
        check("16-aligned file offsets", all(
            e["offset"] % ALIGN == 0 for e in arc["entries"]
            if e["type"] == TYPE_FILE))
        # read roundtrip: every file's bytes match the source
        def src(rel):
            with open(os.path.join(root, rel), "rb") as f:
                return f.read()
        check("Neon.ttf roundtrip",
              data[paths[vpath("sonix/fonts/Neon.ttf")]["offset"]:
                   paths[vpath("sonix/fonts/Neon.ttf")]["offset"] +
                   paths[vpath("sonix/fonts/Neon.ttf")]["size"]] ==
              src(os.path.join("sonix", "fonts", "Neon.ttf")))
        check("en.json roundtrip",
              data[paths[vpath("sonix/languages/en.json")]["offset"]:
                   paths[vpath("sonix/languages/en.json")]["offset"] +
                   paths[vpath("sonix/languages/en.json")]["size"]] ==
              src(os.path.join("sonix", "languages", "en.json")))
        # per-file CRCs
        check("file CRCs", all(
            crc32(data[e["offset"]:e["offset"] + e["size"]]) == e["crc"]
            for e in arc["entries"] if e["type"] == TYPE_FILE))
        # header/table CRC tamper detection
        bad = bytearray(data)
        bad[HEADER_SIZE] ^= 0x40  # flip a table bit (path_len low byte)
        try:
            parse_archive(bytes(bad))
            check("table CRC rejects tampering", False)
        except ValueError:
            check("table CRC rejects tampering", True)
        bad2 = bytearray(data)
        bad2[20] ^= 0x01  # flip header bit (table_offset)
        try:
            parse_archive(bytes(bad2))
            check("header CRC rejects tampering", False)
        except ValueError:
            check("header CRC rejects tampering", True)

        # determinism: rebuild, expect identical bytes
        img2 = os.path.join(tmp, "assets2.img")
        build_archive(root, "/usr/resource", img2, build_time=1700000000)
        with open(img2, "rb") as f:
            check("deterministic rebuild", f.read() == data)

        # compressed entries (type 2): pack, verify, parse roundtrip
        zroot = os.path.join(tmp, "zroot")
        zimg = os.path.join(tmp, "zassets.img")
        os.makedirs(os.path.join(zroot, "data"))
        with open(os.path.join(zroot, "data", "repeat.bin"), "wb") as f:
            f.write(b"compress-me-" * 4096)
        zsize = build_archive(zroot, "/usr/resource", zimg,
                              build_time=1700000000,
                              compress_max_size=1024 * 1024)
        with open(zimg, "rb") as f:
            zdata = f.read()
        zarc = parse_archive(zdata)
        ze = zarc["entries"][0]
        check("zlib entry is stored compressed",
              ze["type"] == TYPE_FILE_ZLIB and
              zsize < len(b"compress-me-" * 4096))
        zobj = zlib.decompressobj()
        zblob = zobj.decompress(zdata[ze["offset"]:]) + zobj.flush()
        check("zlib entry roundtrip",
              zobj.eof and zblob == b"compress-me-" * 4096 and
              crc32(zblob) == ze["crc"])

    print("selftest %s" % ("PASSED" if ok else "FAILED"))
    return 0 if ok else 1


# ---------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(
        description="build a HONTOHAS1 NAND asset archive image")
    ap.add_argument("--root", help="source directory to pack")
    ap.add_argument("--prefix", default="/usr/resource",
                    help="VFS mount prefix (default /usr/resource)")
    ap.add_argument("--out", help="output image file")
    ap.add_argument("--build-time", type=lambda x: int(x, 0), default=0,
                    help="unix seconds stored as the archive mtime "
                         "(default 0 = deterministic)")
    ap.add_argument("--no-data-crc", action="store_true",
                    help="skip the whole-data CRC (header flag 0)")
    ap.add_argument("--compress-max-size", type=lambda x: int(x, 0),
                    default=0,
                    help="zlib-compress files up to this many bytes when "
                         "it makes them smaller (default 0 = off)")
    ap.add_argument("--verify", metavar="IMAGE",
                    help="verify an existing image and exit")
    ap.add_argument("--list", metavar="IMAGE",
                    help="verify and list an existing image")
    ap.add_argument("--selftest", action="store_true",
                    help="run the built-in roundtrip test")
    args = ap.parse_args()

    if args.selftest:
        sys.exit(selftest())
    if args.list:
        list_archive(args.list)
        return
    if args.verify:
        verify_archive(args.verify)
        return
    if not args.root or not args.out:
        ap.error("--root and --out are required (or use --selftest)")
    build_archive(args.root, args.prefix, args.out,
                  build_time=args.build_time,
                  with_data_crc=not args.no_data_crc,
                  compress_max_size=args.compress_max_size)


if __name__ == "__main__":
    main()
