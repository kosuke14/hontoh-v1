# Hontoh RTOS - NAND asset archive (HONTOHAS1)

Read-only storage for the player's stock resources - `/usr/resource/sonix`
fonts, languages, themes - directly from the on-board SPI-NAND, without
Linux/UBIFS/SquashFS.  Three new pieces:

```
player code (fopen/stat/opendir under /usr/resource)
        |
rtos/src/fs/vfs.c            dispatch: assetfs hooks first, then FatFs
        |
rtos/src/fs/assetfs.c        HONTOHAS1 archive: scan, table cache, lookup,
        |                    fd/dir tables, logical->physical block map
rtos/include/hontoh/nand.h
        |
rtos/src/platform/x1600/sfc_nand.c   X1600 SFC controller + SPI-NAND
        |                            (port of U-Boot jz_sfc_v2, read path)
NAND flash ( erase 128 KiB, page 2/4 KiB, hw ECC )
```

The packer lives in `rtos/tools/mk_asset_image.py` (host, Python stdlib
only).  A host test for the C side is `rtos/tests/assetfs_host_test.c`
(never compiled into the firmware).

## HONTOHAS1 archive format

Version 1.  All integers little-endian.  Everything is 16-byte aligned
(magic `HONTOHAS`, no relation to SPI-NAND geometry).

### Header (64 bytes at archive offset 0)

| off | type   | field        | meaning                                            |
|-----|--------|--------------|----------------------------------------------------|
| 0   | char8  | magic        | `"HONTOHAS"`                                       |
| 8   | u32    | version      | 1                                                  |
| 12  | u32    | header_size  | 64                                                 |
| 16  | u32    | entry_count  | number of table entries (>= 1)                     |
| 20  | u32    | table_offset | 16-aligned                                         |
| 24  | u32    | table_size   | bytes                                              |
| 28  | u32    | data_offset  | 16-aligned, >= table_offset + table_size           |
| 32  | u32    | total_size   | whole image, 16-aligned                            |
| 36  | u32    | table_crc32  | CRC-32 of the table bytes                          |
| 40  | u32    | data_crc32   | CRC-32 of `[data_offset, total_size)` (0 = none)   |
| 44  | u32    | flags        | bit0 = data_crc32 valid                            |
| 48  | u32    | build_time   | unix seconds stored as every entry's mtime         |
| 52  | u16    | prefix_len   | bytes of the mount prefix in stored paths          |
| 54  | u16    | reserved     | 0                                                  |
| 56  | u32    | header_crc32 | CRC-32 over the 64 header bytes, this field zeroed |
| 60  | u32    | reserved     | 0                                                  |

CRC-32 is the standard reflected IEEE form (poly 0xEDB88320,
init/final ~0), i.e. Python's `zlib.crc32`.

### Entry table (at table_offset, entries back to back)

| size | field    | meaning                                              |
|------|----------|------------------------------------------------------|
| u16  | path_len | path bytes, without NUL                              |
| u16  | type     | 0 = file, 1 = directory (explicit, e.g. empty dirs), 2 = zlib-compressed file (raw zlib stream at `offset`) |
| u32  | offset   | absolute data offset in the image (files, 16-aligned)|
| u32  | size     | file size (uncompressed size for type 2; 0 for directories, which have offset 0) |
| u32  | crc32    | CRC-32 of the uncompressed file content (0 for directories) |
| ...  | path     | UTF-8 bytes, no leading `/`, no NUL stored           |

Entry paths are stored **with the mount prefix** and no leading slash,
e.g. `usr/resource/sonix/fonts/Neon.ttf`; `prefix_len` says how many
leading bytes are the mount point.  The table is sorted by `strcmp`
byte order, which lets the on-device lookup binary-search (UTF-8 byte
order equals Unicode code point order).  Directories are usually
**implicit** - any path that is a prefix of another entry - so the
packer only writes explicit directory entries for empty directories.

### Data area

Each file's bytes sit at its 16-aligned `offset`, in entry order.
Type-2 entries store a raw zlib stream (zlib header + deflate data +
adler32) at `offset`; `size` and `crc32` still describe the
**uncompressed** content.  The packer only stores a compressed copy when
it actually wins space (`--compress-max-size N`: files up to N bytes are
considered; `mk_rtos_rootfs.sh` uses 700,000, i.e. files <= 700 KiB).
On device, a type-2 file is inflated once at open with miniz `tinfl`
into a heap buffer of its uncompressed size, which serves the fd's
reads and is freed at close.  Gaps between files are zero-filled (they
count towards `data_crc32`).

### Integrity

* header CRC and table CRC are verified at mount; a mismatch fails the
  mount (and the scan keeps looking for another candidate).
* per-file CRCs and the optional whole-data CRC are **not** verified on
  the normal read path (the SPI-NAND's ECC already protects data; a
  full verify costs one whole-image read).  `mk_asset_image.py
  --verify IMAGE` checks every CRC offline, inflates every type-2
  entry, and `--list` prints the table.  The packer computes all CRCs
  at build time.

## NAND / partition assumptions

Hardware (all from the stock firmware / SDK, verified sources):

* SFC registers at physical `0x13440000` (stock dts `sfc@0x13440000`,
  IRQ 7 unused - the driver polls with `x1600_ost_now_us()` deadlines).
* Clock: CLKGR0 bit 2 gate; CGU register `CPM_SFCCDR` (0x74), mux bits
  [31:30] (0=APLL 1=MPLL 2=EPLL 3=extal 24 MHz), CE bit 27, busy bit
  28, stop bit 29, divider bits [7:0] = value + 1.  The driver **reads
  the SFC clock the SPL already programmed in `CPM_SFCCDR` and keeps
  it (100 MHz on V1)** instead of reprogramming to 200 MHz: the SPL
  brought the flash up at that rate and just read the kernel uImage
  through this exact setup, so keeping it avoids PLL/divider mismatch
  on real hardware.  The 180 deg sample delay is only applied if the
  observed rate is >= 200 MHz (U-Boot `sfc_clk_set()` behaviour).
* Pins **PC17..PC22, UAE function 0** - stock dts `sfc-pin` group
  `sfc-pc`: `ingenic,pinmux = <&gpc 17 22>`, `pinmux-funcsel = <0>`.
  (The cloner config's `sfc,pc17-22,2` third field does not match the
  dts; the dts is what the stock kernel applied.  The driver
  re-asserts function 0 on init - the BootROM/SPL leaves them in SFC
  mode.)
* SPI-NAND identification: `RDID` (0x9F, plus an 8-dummy-clock
  variant), matched against the vendor parameter tables ported from
  U-Boot `nand_device/`: GigaDevice (0xC8, 15 devices), Winbond (0xEF,
  3), Macronix (0xC2, 5), FORESEE (0xCD, 8), Dosilicon (0xE5, 6), XTX
  PN (0xA1, 3), XTX mid 0x0B (5), XTX mid 0x2C (1), ATO (0x9B, 1).
  Typical geometry: 2 KiB pages, 64 pages = 128 KiB erase blocks,
  64-256 B OOB.
* Hardware ECC: the chip's internal ECC is enabled at init (feature
  register 0xB0, bits [4:3]|bit0, as U-Boot does).  Page reads report
  the corrected-bit count (positive return) and fail with `-EIO` on an
  uncorrectable page (the U-Boot `-EBADMSG` cases per vendor decode).
* Read-only: program/erase are not ported.  The erase CDT entries exist
  so a future writer only needs the transfer functions.

### Placement

The archive is a flat image flashed into a NAND rootfs partition.
Verified V1 bases (from the actual cloner partition table,
`hiby_x1600e_ota_sfc_nand_lpddr2_linux.cfg`):

* `HONTOH_ASSET_BASE_DEFAULT` = **`0x580000`** — start of the 45 MiB
  `rootfs` slot (A);
* `HONTOH_ASSET_BASE_ROOTFS2` = **`0x3780000`** — start of the 24 MiB
  `rootfs2` slot (B), which the A/B updater also uses.

The archive must fit **24 MiB** (`0x01800000` = 25,165,824 bytes)
because the updater alternates the two rootfs slots;
`mk_rtos_rootfs.sh` and `pack_rtos_upt.sh` enforce the limit.  The
current archive is 23,769,280 bytes (104 entries, 37 zlib-compressed).
A custom base can be set with `hontoh_assetfs_set_base(byte_off)`;
otherwise init uses the defaults plus the scan.

Mount procedure (`hontoh_assetfs_init()`, called from
`hontoh_fs_init()` **before** the SD/FatFs volume mount):

1. try the configured base (`hontoh_assetfs_set_base()` value, default
   `0x580000`), then the rootfs2 base `0x3780000`.  Each candidate is
   scanned block-aligned upward within the slot start (a 1.5 MiB span
   covers any realistic bad-block run at the partition start),
   skipping factory-bad blocks, for `HONTOHAS` + valid header CRC;
2. if neither slot matched, fall back to the generic behaviour:
   block-aligned scan upward through the whole chip for `HONTOHAS` +
   valid header CRC, skipping factory-bad blocks.  The first valid
   candidate wins.

### Bad blocks

The image is written with `nandwrite`, which **skips bad blocks**:
logical image page N lands in the Nth good page from the partition
start.  The reader reproduces exactly that: logical block index i maps
to the i-th good physical block from the archive base (memoised in a
small table, built lazily with `x1600_nand_block_isbad()`, which reads
OOB byte 0 of each block's first page).  Consequences:

* the archive base found by the scan is the first good block at/after
  the partition start, which is where `nandwrite` starts writing;
* do not write the image with `dd`/bare page writes - bad blocks would
  shift every offset.  (Factory-fresh chips usually have few bad
  blocks, but this must not be relied on.)
* a block that goes bad *after* flashing is not remapped (the archive
  is read-only; ECC handles bit rot, a dying block would surface as
  -EIO reads).

## Packer integration plan

```sh
# pack the stock resource tree (deterministic: no timestamps by default)
python3 rtos/tools/mk_asset_image.py \
        --root <rootfs>/usr/resource --prefix /usr/resource \
        --out build/assets.img

# offline verify + listing
python3 rtos/tools/mk_asset_image.py --verify build/assets.img
python3 rtos/tools/mk_asset_image.py --list   build/assets.img

# flash into the rootfs partition (or a dedicated "assets" partition)
flash_erase /dev/mtd2 0 0
nandwrite -p /dev/mtd2 build/assets.img     # skips bad blocks
```

* the image replaces the Linux rootfs content in that partition; keep
  it at or below **24 MiB** (25,165,824 bytes) — the size of the
  smaller `rootfs2` A/B slot the updater may target.  The packer
  refuses larger images (`MAX_IMAGE`), and
  `rtos/scripts/mk_rtos_rootfs.sh` / `sonix-packer/pack_rtos_upt.sh`
  re-check the limit.
* `--compress-max-size N` zlib-compresses files up to N bytes when
  smaller, storing them as type-2 entries (`mk_rtos_rootfs.sh` uses
  700000).  Compression is what brings the current stock resource
  tree under the 24 MiB limit.
* `--build-time <unix>` stamps mtimes; the default 0 keeps builds
  byte-identical (checked by the selftest's determinism case).
* `--no-data-crc` drops the whole-data CRC for faster builds of very
  large archives (per-file CRCs are always written).
* the updater flow follows rtos/docs/BOOT.md: the archive is data, not
  bootable - it is installed into the `rootfs`/`rootfs2` slot pair
  without touching the kernel slots, and `mtd_check_size` sizing rules
  apply.

## VFS integration (rtos/src/fs/vfs.c)

Additive only; with no archive mounted every path behaves exactly as
before (falls through to FatFs and the card):

* `hontoh_fs_init()` calls the weak `hontoh_assetfs_init()` hook
  **before** the FatFs volume mount (and also on the no-card path -
  assets do not need the SD card): the UI fonts/languages live on NAND
  and must be available even if the card is absent or slow to enumerate.
* **Claim rule**: a path is served from the archive when the archive is
  mounted and the normalized absolute path equals the mount prefix or
  lives under it **and** the path exists in the table (file, explicit
  dir, or implicit dir).  `/usr/resource` itself and all parents are
  not claimed (the card still answers for `/usr`).
* served calls: `open` (read-only requests only - `O_WRONLY`/`O_RDWR`/
  `O_TRUNC`/`O_CREAT`/`O_EXCL`/`O_APPEND` requests return `EACCES` and
  never touch the archive), `read`, `lseek`, `close`, `fstat`,
  `fsync` (no-op success), `stat`, `access` (W_OK -> `EACCES`),
  `opendir`/`readdir`/`rewinddir`/`closedir` (children synthesized
  from the sorted table, `d_type` included - font/language directory
  scans work).
* not served (fall through to FatFs): `write`, `ftruncate`,
  `unlink`/`rename`/`mkdir`/`rmdir`, `statvfs` (card statistics), and
  any path outside the prefix or unknown inside it.  The stdio subset
  (`fopen/fread/fseek/...` in stdio_fat.c) works over asset fds
  unchanged because it only uses the fd API.
* **descriptor ranges**: asset files use fds
  `[12288, 12288 + 64)` (`HONTOH_ASSET_FD_BASE`), disjoint from FatFs
  fds 0..63, device fds 64.., IPC 4096.. and network 8192...  Asset
  directory streams are private objects in assetfs.c handed out as
  opaque `DIR*` (same pattern as the device layer's synthesized
  streams); `readdir`/`closedir`/`rewinddir` check the stream magic and
  fall through for anything else.
* all assetfs entry points are called with the VFS mutex held, so the
  single driver lock is the VFS lock.  No VFS call may be made from an
  ISR (NAND reads poll for milliseconds).

## Performance

* init: NAND probe (reset + 2 RDID attempts) + header read + table
  read + CRC - a handful of page reads; the base search only reads the
  first page of each block around the two rootfs bases (one 2 KiB page
  read per 128 KiB block, ~0.2 ms each), and the whole-chip scan only
  runs when neither rootfs slot holds a valid archive.
* type-2 (zlib) entries cost one inflate into a heap buffer at open;
  reads afterwards come from that RAM copy and touch NAND no further.
* after init the whole entry table is cached in heap (cap 64 KiB,
  ~1000 entries with long paths); lookups are binary searches over
  RAM, reads translate logical->physical with the memoised block map
  and read page-wise through the driver's aligned bounce buffer.
* reads never re-read the table area, so a font load costs only its
  own pages.

## Limitations

* read-only: no write/erase/truncate; write-flagged opens of archive
  files fail with `EACCES` (they do not fall through to the card, so a
  card copy is not shadowed accidentally - open the card path directly
  if a writable copy is needed).
* per-file/data CRCs are not checked on read (see Integrity); a
  corrupt-but-ECC-clean file would read back wrong bytes silently.
* `dirent.d_name` is capped at 255 bytes (glibc layout); longer child
  names are skipped by `readdir` (still openable/stat-able directly).
* 64 asset fds and 8 directory streams max; no `fdopendir` on asset
  fds (they are regular files), no `mmap`.
* `off_t` is 32-bit - files > 2 GiB-1 are impossible anyway (the
  archive is capped at 24 MiB by the rootfs2 A/B slot limit).
* an open type-2 (zlib) entry holds a heap buffer of its uncompressed
  size for the fd's lifetime (inflated once at open).
* timestamps come from the archive's `build_time` field; there is no
  per-file mtime in the format.
* implicit directories mean `readdir` synthesizes names; there is no
  POSIX guarantee of order beyond "sorted", which the player should
  not depend on either way.

## Verification status

* `python3 rtos/tools/mk_asset_image.py --selftest` - **pass** (build,
  parse, sort order, CRCs, tamper rejection, roundtrip reads,
  deterministic rebuild).
* host test `rtos/tests/assetfs_host_test.c` against the real C
  parser/driver boundary (fake in-memory NAND, image at the default
  base and via scan) - **pass**: init/idempotence, stat/access,
  open/read/lseek/fstat/close error paths, dirfd semantics (EISDIR/
  ESPIPE), opendir/readdir synthesis at three depths, closed-stream
  hook contract, re-mount by scan.
* `make -C rtos && make -C rtos check` - **pass** (foundation build
  with sfc_nand.c + assetfs.c linked; no undefined symbols, clean
  section set, entry 0x80f00000).
* `make -C rtos QEMU=1 PLATFORM_STUBS=1` from clean - **pass** (stub
  build excludes platform/fs objects entirely; the weak references
  exist so a future stub layout that keeps vfs.c but drops assetfs.c
  still links).
* all new/changed C files compile clean (`-Wall -Wextra -O2
  -ffreestanding -nostdlib`, mipsel toolchain) to
  `/tmp/opencode/m2nand/*.o`.
