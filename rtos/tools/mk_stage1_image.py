#!/usr/bin/env python3
"""mk_stage1_image.py - wrap the high-linked stage-1 loader for U-Boot.

The loader ELF is linked at 0x83800000 (above the player's 0x80F00000 image
range).  U-Boot loads a legacy uImage payload at 0x80F00000.  This tool
prepends a 128-byte position-independent MIPS32 trampoline to the loader
binary; the trampoline copies the loader from 0x80F00080 to 0x83800000 and
jumps to 0x83800000.  The result is wrapped with mkuimage.py (uncompressed,
so any U-Boot bootm works regardless of CONFIG_SYS_BOOTM_LEN).
"""

import argparse
import struct
import sys

TRAMP_SIZE = 128
LOAD = 0x80F00000
DEST = 0x83800000
SRC = LOAD + TRAMP_SIZE


def insn_lui(rt, imm):
    return (0x0F << 26) | (rt << 16) | (imm & 0xFFFF)


def insn_ori(rt, rs, imm):
    return (0x0D << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF)


def insn_i(op, rt, rs, imm):
    return (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF)


def insn_lw(rt, rs, off):
    return insn_i(0x23, rt, rs, off)


def insn_sw(rt, rs, off):
    return insn_i(0x2B, rt, rs, off)


def insn_addiu(rt, rs, imm):
    return insn_i(0x09, rt, rs, imm)


def insn_bgtz(rs, off):
    return insn_i(0x07, rs, 0, off)


def insn_jr(rs):
    return (rs << 21) | 0x08


def build_trampoline(src, dest, size, entry):
    """Build the 128-byte copy-and-jump trampoline (MIPS32 little-endian)."""
    if size & 3:
        raise ValueError("loader size must be word aligned")
    if size >= 0x80000000:
        raise ValueError("loader too large")
    # t0 = src, t1 = dest, t2 = size, t3 = scratch, t9 = entry
    code = [
        insn_lui(8, src >> 16),
        insn_ori(8, 8, src & 0xFFFF),
        insn_lui(9, dest >> 16),
        insn_ori(9, 9, dest & 0xFFFF),
        insn_lui(10, size >> 16),
        insn_ori(10, 10, size & 0xFFFF),
        # loop at offset 24
        insn_lw(11, 8, 0),
        insn_sw(11, 9, 0),
        insn_addiu(8, 8, 4),
        insn_addiu(9, 9, 4),
        insn_addiu(10, 10, -4),
        insn_bgtz(10, -6),  # back to lw (offset 24)
        0,                  # branch delay slot
        insn_lui(25, entry >> 16),
        insn_ori(25, 25, entry & 0xFFFF),
        insn_jr(25),
        0,
    ]
    raw = b"".join(struct.pack("<I", w) for w in code)
    if len(raw) > TRAMP_SIZE:
        raise ValueError("trampoline too large")
    return raw + b"\x00" * (TRAMP_SIZE - len(raw))


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--loader", required=True, help="stage1.bin linked at 0x83800000")
    ap.add_argument("--out-bin", required=True, help="combined raw payload")
    ap.add_argument("--out-uimage", required=True, help="legacy uImage to write")
    ap.add_argument("--entry", default="0x83800000", help="loader entry address")
    a = ap.parse_args(argv)

    entry = int(a.entry, 0)
    with open(a.loader, "rb") as f:
        loader = f.read()
    if not loader:
        print("mk_stage1_image: empty loader", file=sys.stderr)
        return 2
    while len(loader) & 3:
        loader += b"\x00"

    tramp = build_trampoline(SRC, DEST, len(loader), entry)
    payload = tramp + loader
    with open(a.out_bin, "wb") as f:
        f.write(payload)

    # Reproduce the legacy uImage header (uncompressed) here so the tool is
    # self-contained; mkuimage.py is used for the main images.
    import zlib
    name = b"Hontoh RTOS Stage1"
    hdr = struct.pack(">7I4B32s", 0x27051956, 0, 0, len(payload),
                      LOAD, LOAD, zlib.crc32(payload) & 0xFFFFFFFF,
                      5, 5, 2, 0, name)
    hcrc = zlib.crc32(hdr) & 0xFFFFFFFF
    hdr = hdr[:4] + struct.pack(">I", hcrc) + hdr[8:]
    with open(a.out_uimage, "wb") as f:
        f.write(hdr + payload)
    print("mk_stage1_image: loader %d + trampoline %d -> payload %d bytes; "
          "uImage %d bytes" % (len(loader), TRAMP_SIZE, len(payload), len(hdr) + len(payload)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
