#!/usr/bin/env python3
"""mk_stage1_image.py - wrap the stage-1 loader as a legacy uImage.

The loader is now linked directly at 0x80F00000 (the stock U-Boot kernel
load/entry address) and inflates the player to 0x81000000, so no relocation
trampoline or cache-unsafe copy is needed: U-Boot loads the payload at
0x80F00000 and jumps straight into it.  This tool emits the uncompressed
legacy uImage (header + loader binary) reproducibly.
"""

import argparse
import struct
import sys
import zlib

LOAD = 0x80F00000
MAX_LOADER = 0x100000  # 1 MiB gap before the player at 0x81000000


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--loader", required=True, help="stage1.bin linked at 0x80F00000")
    ap.add_argument("--out-bin", required=True, help="raw payload (same as loader)")
    ap.add_argument("--out-uimage", required=True, help="legacy uImage to write")
    ap.add_argument("--entry", default="0x80F00000", help="load/entry address")
    a = ap.parse_args(argv)

    entry = int(a.entry, 0)
    with open(a.loader, "rb") as f:
        loader = f.read()
    if not loader:
        print("mk_stage1_image: empty loader", file=sys.stderr)
        return 2
    if len(loader) > MAX_LOADER:
        print("mk_stage1_image: loader %d bytes exceeds %d" % (len(loader), MAX_LOADER),
              file=sys.stderr)
        return 2
    with open(a.out_bin, "wb") as f:
        f.write(loader)

    name = b"Hontoh RTOS Stage1"
    hdr = struct.pack(">7I4B32s", 0x27051956, 0, 0, len(loader),
                      LOAD, entry, zlib.crc32(loader) & 0xFFFFFFFF,
                      5, 5, 2, 0, name)
    hcrc = zlib.crc32(hdr) & 0xFFFFFFFF
    hdr = hdr[:4] + struct.pack(">I", hcrc) + hdr[8:]
    with open(a.out_uimage, "wb") as f:
        f.write(hdr + loader)
    print("mk_stage1_image: loader %d bytes -> uImage %d bytes (load/entry 0x%08X)"
          % (len(loader), len(hdr) + len(loader), entry))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
