/*
 * Hontoh RTOS - read-only asset archive filesystem (HONTOHAS1).
 *
 * Serves the player's read-only resources (fonts, languages, ...) from a
 * raw SPI-NAND archive instead of a Linux rootfs (UBIFS/SquashFS).  The
 * archive is located, identified and read through the X1600 SFC NAND
 * driver (hontoh/nand.h, referenced weakly so that builds without
 * platform files still link; without NAND the module never mounts and
 * the VFS falls through to the microSD exactly as before).
 *
 * Archive format (all fields little-endian), see rtos/docs/ASSETS.md:
 *
 *   header, 64 bytes:
 *     0   char  magic[8]    "HONTOHAS"
 *     8   u32  version      1
 *     12  u32  header_size  64
 *     16  u32  entry_count
 *     20  u32  table_offset   (16-aligned)
 *     24  u32  table_size
 *     28  u32  data_offset    (16-aligned)
 *     32  u32  total_size     (whole image)
 *     36  u32  table_crc32    CRC-32 of the entry table bytes
 *     40  u32  data_crc32     CRC-32 of the data area (0 = none)
 *     44  u32  flags          bit0 = data_crc32 valid
 *     48  u32  build_time     unix seconds (archive creation)
 *     52  u16  prefix_len     bytes of the mount prefix in stored paths
 *     54  u16  reserved
 *     56  u32  header_crc32   CRC-32 over the 64 header bytes with
 *                              this field zeroed
 *     60  u32  reserved
 *
 *   entry table at table_offset, entry_count entries back to back:
 *     u16 path_len   (bytes, without NUL)
 *     u16 type       0 = file, 1 = directory,
 *                    2 = zlib-compressed file (raw zlib stream at offset)
 *     u32 offset     absolute byte offset in the archive (16-aligned)
 *     u32 size       file size in bytes (uncompressed size for type 2)
 *     u32 crc32      CRC-32 of the uncompressed content (0 for dirs)
 *     u8  path[path_len]  UTF-8, no leading '/', e.g.
 *                         "usr/resource/sonix/fonts/Neon.ttf"
 *   entries are sorted by strcmp() order so lookups can binary-search;
 *   implicit directories exist by prefix (no explicit entry required).
 *
 *   file data at data_offset, 16-byte aligned chunks in entry order.
 *
 * NAND addressing: the archive is written with nandwrite (bad blocks
 * skipped); logical archive offset L therefore lives at the physical
 * offset of the (L / eraseblock)-th good block from the archive base,
 * at the same intra-block offset.  The base is the block where the
 * header was found (default offset first, then a block-aligned scan);
 * a lazily built table translates logical block indexes to physical
 * block addresses, skipping factory-bad blocks like nandwrite does.
 *
 * Caching: the entry table (typically a few KiB, hundreds of entries)
 * is read once at init into heap memory (cap ASSET_TABLE_MAX); after
 * that a read never touches the table area again.  The header CRC and
 * table CRC are verified at init; per-file data CRCs are stored but not
 * verified on the read path (documented limitation - the SPI-NAND ECC
 * already protects the data; the Python packer verifies archives).
 *
 * All entry points run under the VFS mutex (called from vfs.c), so no
 * internal locking is needed.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <dirent.h>

#include "hontoh/nand.h"
#include "hontoh/assetfs.h"
#include "hontoh/fs.h"

/* ---- weak NAND hooks (the platform layer may be absent) ------------------- */

extern int x1600_nand_init(void) __attribute__((weak));
extern int x1600_nand_ready(void) __attribute__((weak));
extern int x1600_nand_read(uint32_t byte_off, void *buf, size_t len)
	__attribute__((weak));
extern int x1600_nand_block_isbad(uint32_t byte_off) __attribute__((weak));
extern uint32_t x1600_nand_page_size(void) __attribute__((weak));
extern uint32_t x1600_nand_block_size(void) __attribute__((weak));
extern uint64_t x1600_nand_total_size(void) __attribute__((weak));

/* Freestanding runtime heap (declared locally as in vfs.c). */
extern void *malloc(size_t size);
extern void free(void *ptr);

/* ---- archive constants ------------------------------------------------------ */

#define ASSET_MAGIC		"HONTOHAS"
#define ASSET_VERSION		1u
#define ASSET_HEADER_SIZE	64u
#define ASSET_ALIGN		16u
#define ASSET_FLAG_DATA_CRC	(1u << 0)
#define ASSET_TYPE_FILE		0u
#define ASSET_TYPE_DIR		1u
#define ASSET_TYPE_FILE_ZLIB	2u
#define ASSET_MAX_FILE_SIZE	(32u * 1024u * 1024u)

/* miniz tinfl (compiled into both the loader and the player). */
extern size_t tinfl_decompress_mem_to_mem(void *out, size_t out_len,
					  const void *src, size_t src_len,
					  int flags);
#define ASSET_INFLATE_FLAGS	(1 | 4)	/* parse zlib header | whole output */

/* Entry table cache cap: 64 KiB covers >1000 entries with long paths. */
#define ASSET_TABLE_MAX		65536u
#define ASSET_MAX_ENTRIES	4096u
#define ASSET_MAX_PATH		500u

#define ASSET_DIR_MAGIC		0x41535346u /* "ASSF" */
#define ASSET_DIR_STREAMS	8

/* On-flash header field offsets (bytes). */
#define H_VERSION		8u
#define H_HEADER_SIZE		12u
#define H_ENTRY_COUNT		16u
#define H_TABLE_OFFSET		20u
#define H_TABLE_SIZE		24u
#define H_DATA_OFFSET		28u
#define H_TOTAL_SIZE		32u
#define H_TABLE_CRC		36u
#define H_DATA_CRC		40u
#define H_FLAGS			44u
#define H_BUILD_TIME		48u
#define H_PREFIX_LEN		52u
#define H_HEADER_CRC		56u

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const uint8_t *p)
{
	return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}

/* ---- CRC-32 (IEEE 802.3 / zlib: poly 0xEDB88320, init/xorout ~0) ------------ */

static uint32_t crc32_buf(const uint8_t *buf, size_t len)
{
	uint32_t crc = 0xFFFFFFFFu;
	size_t i;

	while (len--) {
		crc ^= *buf++;
		for (i = 0; i < 8; i++)
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
	}
	return crc ^ 0xFFFFFFFFu;
}

/* ---- in-memory state ----------------------------------------------------------- */

struct asset_entry {
	uint32_t path_off;	/* offset of the path in the paths buffer */
	uint16_t path_len;
	uint16_t type;
	uint32_t offset;
	uint32_t size;
	uint32_t crc;
};

struct asset_dir {
	uint32_t magic;
	uint8_t used;
	uint32_t full_len;	/* dir path length inside table paths     */
	uint32_t idx;		/* current table cursor                   */
	char full[HONTOH_FS_MAX_PATH + 2];	/* dir path in table space */
	struct dirent ent;
};

static struct {
	int mounted;
	uint32_t base;		/* physical base of the archive (found)   */
	uint32_t req_base;	/* configured/default base for the scan   */
	uint32_t total_size;
	uint32_t build_time;
	uint16_t prefix_len;	/* mount prefix length in entry paths     */
	char prefix[ASSET_MAX_PATH + 1];

	uint8_t *table;		/* cached entry table (malloc)            */
	uint32_t table_size;
	uint32_t entry_count;
	struct asset_entry *entries;
	char *paths;		/* NUL-terminated copies of every path    */

	/* logical -> physical block translation (malloc, lazily filled) */
	uint32_t *map;
	uint32_t map_cap;
	uint32_t map_n;
	uint32_t block_size;

	struct asset_dir dirs[ASSET_DIR_STREAMS];
} g_as;

static struct asset_fd {
	uint8_t used;
	uint8_t is_dir;
	uint32_t entry;
	uint32_t pos;
	uint8_t *zbuf;		/* inflated content for ASSET_TYPE_FILE_ZLIB */
} g_fds[HONTOH_ASSET_MAX_FD];

static uint32_t g_dirent_ino;

/* ---- path helpers ------------------------------------------------------------------ */

/* Normalize an absolute path (collapse //, drop ., resolve ..). */
static int asset_normalize(const char *in, char *out, size_t cap)
{
	size_t olen = 0;
	const char *p = in;

	if (!p || p[0] != '/') {
		errno = EINVAL;
		return -1;
	}
	out[olen++] = '/';
	while (*p) {
		const char *start;
		size_t clen;

		while (*p == '/')
			p++;
		if (!*p)
			break;
		start = p;
		while (*p && *p != '/')
			p++;
		clen = (size_t)(p - start);

		if (clen == 1 && start[0] == '.')
			continue;
		if (clen == 2 && start[0] == '.' && start[1] == '.') {
			while (olen > 1 && out[olen - 1] != '/')
				olen--;
			if (olen > 1)
				olen--;
			continue;
		}
		if (olen + 1 + clen + 1 > cap) {
			errno = ENAMETOOLONG;
			return -1;
		}
		if (olen > 1)
			out[olen++] = '/';
		memcpy(out + olen, start, clen);
		olen += clen;
	}
	out[olen] = '\0';
	return 0;
}

static const char *asset_entry_path(uint32_t i)
{
	return g_as.paths + g_as.entries[i].path_off;
}

/* 1 when the normalized absolute path sits inside the mounted archive. */
static int asset_under_prefix(const char *abs)
{
	size_t plen = g_as.prefix_len;

	if (!g_as.mounted || abs[0] != '/')
		return 0;
	if (plen == 0)
		return 1;	/* archive mounted at "/" */
	if (strncmp(abs + 1, g_as.prefix, plen) != 0)
		return 0;
	return abs[1 + plen] == '\0' || abs[1 + plen] == '/';
}

/*
 * Build the table-space path for an archive-relative path: the mount
 * prefix + '/' + rel (just rel when prefix_len == 0).  rel may be empty
 * (the mount prefix itself).  Returns full or -1 with errno.
 */
static int asset_full_path(const char *rel, char *full, size_t cap)
{
	size_t plen = g_as.prefix_len;
	size_t rl = strlen(rel);

	if (plen == 0) {
		if (rl + 1 > cap) {
			errno = ENAMETOOLONG;
			return -1;
		}
		memcpy(full, rel, rl + 1);
		return 0;
	}
	/* prefix + ('/' + rel when rel non-empty) */
	if (rl == 0) {
		if (plen + 1 > cap) {
			errno = ENAMETOOLONG;
			return -1;
		}
		memcpy(full, g_as.prefix, plen + 1);
		full[plen] = '\0';
		return 0;
	}
	if (plen + 1 + rl + 1 > cap) {
		errno = ENAMETOOLONG;
		return -1;
	}
	memcpy(full, g_as.prefix, plen);
	full[plen] = '/';
	memcpy(full + plen + 1, rel, rl + 1);
	return 0;
}

/*
 * Resolve a normalized absolute VFS path to an archive-relative path in
 * `rel`.  Returns 0 on success (also for the mount prefix itself), -1
 * with errno when outside the archive.
 */
static int asset_rel_path(const char *abs, char *rel, size_t cap)
{
	size_t plen = g_as.prefix_len;
	size_t alen = strlen(abs);

	if (plen == 0) {
		if (alen < 2) {
			rel[0] = '\0';	/* "/" is the mount root */
			return 0;
		}
		if (alen > cap) {
			errno = ENAMETOOLONG;
			return -1;
		}
		memcpy(rel, abs + 1, alen);	/* includes NUL */
		return 0;
	}
	if (alen < 1 + plen || strncmp(abs + 1, g_as.prefix, plen) != 0) {
		errno = ENOENT;
		return -1;
	}
	if (alen == 1 + plen) {
		rel[0] = '\0';		/* the mount prefix itself */
		return 0;
	}
	if (abs[1 + plen] != '/') {
		errno = ENOENT;
		return -1;
	}
	/* skip "/<prefix>/" */
	if (alen - plen - 1 > cap) {	/* rel bytes + NUL */
		errno = ENAMETOOLONG;
		return -1;
	}
	memcpy(rel, abs + 1 + plen + 1, alen - plen - 2 + 1);
	return 0;
}

/* ---- logical -> physical mapping (nandwrite bad-block semantics) ------------------- */

static uint32_t asset_block_size(void)
{
	uint32_t bs = 131072u;

	if (x1600_nand_block_size)
		bs = x1600_nand_block_size();
	if (bs == 0u)
		bs = 131072u;
	return bs;
}

/*
 * Translate a logical archive offset into a physical NAND address,
 * extending the block map on demand.  Returns 0 / -EIO.
 */
static int asset_map_phys(uint32_t logical, uint32_t *phys)
{
	uint32_t bs = g_as.block_size;
	uint32_t blk = logical / bs;
	uint64_t flash_end = x1600_nand_total_size ?
			     x1600_nand_total_size() : 0u;

	if (blk >= g_as.map_cap)
		return XNAND_EIO;
	while (g_as.map_n <= blk) {
		uint32_t p = (g_as.map_n == 0) ? g_as.base :
			     g_as.map[g_as.map_n - 1] + bs;

		/* skip factory-bad blocks like nandwrite does */
		while (x1600_nand_block_isbad && flash_end != 0u &&
		       p < flash_end && x1600_nand_block_isbad(p))
			p += bs;
		if (flash_end != 0u && (uint64_t)p + bs > flash_end)
			return XNAND_EIO;
		g_as.map[g_as.map_n++] = p;
	}
	*phys = g_as.map[blk] + (logical % bs);
	return 0;
}

/* ---- init / scan ---------------------------------------------------------------------- */

/* Raw physical read (no mapping) - used for the header scan. */
static int asset_phys_read(uint32_t phys, void *buf, size_t len)
{
	if (!x1600_nand_read)
		return XNAND_ENODEV;
	return x1600_nand_read(phys, buf, len);
}

/* Read archive-logical bytes through the bad-block-skipping map. */
static int asset_read_logical(uint32_t logical, void *buf, size_t len)
{
	uint8_t *out = (uint8_t *)buf;
	uint32_t ps = 0;
	uint32_t bs = g_as.block_size ? g_as.block_size : 131072u;

	if (x1600_nand_page_size)
		ps = x1600_nand_page_size();

	while (len > 0) {
		uint32_t phys, chunk = (uint32_t)len;
		uint32_t to_block_end = bs - (logical % bs);
		int rc;

		if (ps != 0u && chunk > ps)
			chunk = ps;
		/* Never cross an erase-block boundary inside one physical
		 * read: the next logical block may map to a different
		 * physical block when factory-bad blocks are skipped. */
		if (chunk > to_block_end)
			chunk = to_block_end;
		if (asset_map_phys(logical, &phys) != 0)
			return XNAND_EIO;
		rc = x1600_nand_read(phys, out, chunk);
		if (rc != 0)
			return rc;
		logical += chunk;
		out += chunk;
		len -= chunk;
	}
	return 0;
}

/* Inflate a type-2 entry into a heap buffer of its uncompressed size. */
static int asset_load_zlib(const struct asset_entry *e, uint8_t **out)
{
	uint32_t avail, inlen;
	uint8_t *comp, *plain;
	size_t got;

	if (e->size == 0u || e->size > ASSET_MAX_FILE_SIZE ||
	    e->offset >= g_as.total_size) {
		errno = EIO;
		return -1;
	}
	avail = g_as.total_size - e->offset;
	/* The packer stores zlib output only when it is smaller than the
	 * original, so the uncompressed size is a safe upper bound. */
	inlen = e->size < avail ? e->size : avail;
	comp = (uint8_t *)malloc(inlen);
	plain = (uint8_t *)malloc(e->size);
	if (!comp || !plain) {
		free(comp);
		free(plain);
		errno = ENOMEM;
		return -1;
	}
	if (asset_read_logical(e->offset, comp, inlen) != 0) {
		free(comp);
		free(plain);
		errno = EIO;
		return -1;
	}
	got = tinfl_decompress_mem_to_mem(plain, e->size, comp, inlen,
					  ASSET_INFLATE_FLAGS);
	free(comp);
	if (got != (size_t)e->size) {
		free(plain);
		errno = EIO;
		return -1;
	}
	*out = plain;
	return 0;
}

static void asset_unmount(void)
{
	if (g_as.table) {
		free(g_as.table);
		g_as.table = NULL;
	}
	if (g_as.paths) {
		free(g_as.paths);
		g_as.paths = NULL;
	}
	if (g_as.entries) {
		free(g_as.entries);
		g_as.entries = NULL;
	}
	if (g_as.map) {
		free(g_as.map);
		g_as.map = NULL;
	}
	g_as.map_n = 0;
	g_as.map_cap = 0;
	g_as.mounted = 0;
}

static int asset_parse_header(const uint8_t *hdr, uint32_t *entry_count,
			      uint32_t *table_offset, uint32_t *table_size,
			      uint32_t *data_offset, uint32_t *total_size)
{
	uint32_t hcrc, prefix_len;

	if (memcmp(hdr, ASSET_MAGIC, 8) != 0)
		return 0;

	if (rd32(hdr + H_VERSION) != ASSET_VERSION ||
	    rd32(hdr + H_HEADER_SIZE) != ASSET_HEADER_SIZE) {
		errno = EINVAL;
		return -1;
	}

	hcrc = rd32(hdr + H_HEADER_CRC);
	{
		uint8_t tmp[ASSET_HEADER_SIZE];

		memcpy(tmp, hdr, ASSET_HEADER_SIZE);
		memset(tmp + H_HEADER_CRC, 0, 4);
		if (crc32_buf(tmp, ASSET_HEADER_SIZE) != hcrc) {
			errno = EIO;
			return -1;
		}
	}

	*entry_count = rd32(hdr + H_ENTRY_COUNT);
	*table_offset = rd32(hdr + H_TABLE_OFFSET);
	*table_size = rd32(hdr + H_TABLE_SIZE);
	*data_offset = rd32(hdr + H_DATA_OFFSET);
	*total_size = rd32(hdr + H_TOTAL_SIZE);
	prefix_len = rd16(hdr + H_PREFIX_LEN);

	if (*entry_count == 0u || *entry_count > ASSET_MAX_ENTRIES ||
	    prefix_len == 0u || prefix_len > ASSET_MAX_PATH ||
	    *table_offset < ASSET_HEADER_SIZE ||
	    *table_size < *entry_count * 16u ||
	    *table_size > ASSET_TABLE_MAX ||
	    *data_offset < *table_offset + *table_size ||
	    *total_size < *data_offset ||
	    ((*table_offset | *data_offset | *total_size) & (ASSET_ALIGN - 1u))) {
		errno = EINVAL;
		return -1;
	}

	g_as.build_time = rd32(hdr + H_BUILD_TIME);
	return 1;
}

/*
 * Read and validate the archive at physical base `base`.
 * Returns 1 mounted, 0 no archive there, -1 error (errno set).
 */
static int asset_try_base(uint32_t base)
{
	uint8_t hdr[ASSET_HEADER_SIZE];
	uint32_t entry_count, table_offset, table_size, data_offset, total_size;
	uint32_t bs, map_cap, i;
	uint8_t *table;
	char *paths;
	struct asset_entry *entries;
	uint32_t *map;
	uint32_t off, poff;
	int rc;

	if (asset_phys_read(base, hdr, sizeof(hdr)) != 0)
		return 0;	/* unreadable region: keep scanning */

	rc = asset_parse_header(hdr, &entry_count, &table_offset, &table_size,
				&data_offset, &total_size);
	if (rc <= 0)
		return rc;

	table = (uint8_t *)malloc(table_size);
	paths = (char *)malloc((size_t)table_size + entry_count);
	entries = (struct asset_entry *)
		malloc((size_t)entry_count * sizeof(struct asset_entry));
	if (!table || !paths || !entries) {
		free(table);
		free(paths);
		free(entries);
		errno = ENOMEM;
		return -1;
	}

	if (asset_phys_read(base + table_offset, table, table_size) != 0) {
		free(table);
		free(paths);
		free(entries);
		errno = EIO;
		return -1;
	}
	if (crc32_buf(table, table_size) != rd32(hdr + H_TABLE_CRC)) {
		free(table);
		free(paths);
		free(entries);
		errno = EIO;
		return -1;
	}

	/*
	 * Walk the table into the entry array, validating bounds.  Paths
	 * are copied NUL-terminated into a separate buffer (the on-flash
	 * table stores them without a terminator, back to back with the
	 * next entry's fixed header).
	 */
	off = 0;
	poff = 0;
	for (i = 0; i < entry_count; i++) {
		uint32_t plen;

		if (off + 16u > table_size) {
			free(table);
			free(paths);
			free(entries);
			errno = EINVAL;
			return -1;
		}
		plen = rd16(table + off);
		if (plen == 0u || plen > ASSET_MAX_PATH ||
		    off + 16u + plen > table_size ||
		    poff + plen + 1u > table_size + entry_count) {
			free(table);
			free(paths);
			free(entries);
			errno = EINVAL;
			return -1;
		}
		entries[i].path_off = poff;
		entries[i].path_len = (uint16_t)plen;
		entries[i].type = rd16(table + off + 2);
		entries[i].offset = rd32(table + off + 4);
		entries[i].size = rd32(table + off + 8);
		entries[i].crc = rd32(table + off + 12);
		memcpy(paths + poff, table + off + 16, plen);
		paths[poff + plen] = '\0';
		poff += plen + 1u;

		if (entries[i].type > ASSET_TYPE_FILE_ZLIB ||
		    entries[i].offset > total_size ||
		    (entries[i].type != ASSET_TYPE_DIR &&
		     entries[i].offset < data_offset) ||
		    (entries[i].type == ASSET_TYPE_DIR &&
		     (entries[i].size != 0u || entries[i].offset != 0u)) ||
		    (entries[i].type == ASSET_TYPE_FILE &&
		     entries[i].size > total_size - entries[i].offset) ||
		    (entries[i].type == ASSET_TYPE_FILE_ZLIB &&
		     (entries[i].offset >= total_size ||
		      entries[i].size == 0u ||
		      entries[i].size > ASSET_MAX_FILE_SIZE)) ||
		    paths[entries[i].path_off] == '/' ||
		    (i == 0 && plen < rd16(hdr + H_PREFIX_LEN))) {
			free(table);
			free(paths);
			free(entries);
			errno = EINVAL;
			return -1;
		}

		/* sort order check (binary search relies on it) */
		if (i > 0 &&
		    strcmp(paths + entries[i - 1].path_off,
			   paths + entries[i].path_off) >= 0) {
			free(table);
			free(paths);
			free(entries);
			errno = EINVAL;
			return -1;
		}

		off += 16u + plen;
	}

	/* Mount prefix = the first prefix_len bytes of the first entry's
	 * path (every stored path starts with it). */
	g_as.prefix_len = rd16(hdr + H_PREFIX_LEN);
	memcpy(g_as.prefix, paths, g_as.prefix_len);
	g_as.prefix[g_as.prefix_len] = '\0';

	/* Block map capacity: the archive extent plus the flash extent,
	 * capped (64 MiB flash = 512 blocks of 128 KiB). */
	bs = asset_block_size();
	map_cap = (total_size + bs - 1u) / bs + 1u;
	{
		uint64_t fl = x1600_nand_total_size ?
			      x1600_nand_total_size() : 0u;
		uint64_t cap_fl = fl ? (fl / bs + 1u) : (uint64_t)map_cap;

		if (cap_fl > (uint64_t)map_cap)
			map_cap = (uint32_t)cap_fl;
		if (map_cap > 65536u)
			map_cap = 65536u;
	}
	map = (uint32_t *)malloc((size_t)map_cap * sizeof(uint32_t));
	if (!map) {
		free(table);
		free(paths);
		free(entries);
		errno = ENOMEM;
		return -1;
	}

	g_as.table = table;
	g_as.table_size = table_size;
	g_as.paths = paths;
	g_as.entries = entries;
	g_as.entry_count = entry_count;
	g_as.total_size = total_size;
	g_as.base = base;
	g_as.block_size = bs;
	g_as.map = map;
	g_as.map_cap = map_cap;
	g_as.map_n = 0;
	g_as.mounted = 1;
	return 1;
}

int hontoh_assetfs_init(void)
{
	uint64_t flash_size;
	uint32_t bs;
	int rc;

	if (g_as.mounted)
		return 0;

	if (!x1600_nand_init || !x1600_nand_read) {
		errno = ENODEV;
		return -1;
	}
	if (x1600_nand_init() != 0 ||
	    !x1600_nand_ready || !x1600_nand_ready()) {
		errno = ENODEV;
		return -1;
	}

	flash_size = x1600_nand_total_size ? x1600_nand_total_size() : 0u;
	if (flash_size == 0u) {
		errno = ENODEV;
		return -1;
	}
	bs = asset_block_size();

	/* 1. Explicitly configured base first, then the two verified V1
	 * rootfs slots.  A bad first block is skipped by scanning upward
	 * within the slot (1536 KiB covers any realistic bad-block run at
	 * the partition start).  Only ENOMEM aborts the search. */
	{
		uint32_t bases[3] = {
			g_as.req_base,
			HONTOH_ASSET_BASE_DEFAULT,
			HONTOH_ASSET_BASE_ROOTFS2,
		};
		unsigned bi, prev = 0;
		uint32_t scan_span = 0x00180000u;

		for (bi = 0; bi < 3u && !g_as.mounted; bi++) {
			uint32_t start = (bases[bi] / bs) * bs;
			uint32_t lim;

			if (bi > 0 && bases[bi] == prev)
				continue;
			prev = bases[bi];
			lim = start + scan_span;
			if ((uint64_t)lim > flash_size)
				lim = (uint32_t)flash_size;
			for (; !g_as.mounted &&
			     (uint64_t)start + ASSET_HEADER_SIZE <= lim;
			     start += bs) {
				uint8_t magic[8];

				if (x1600_nand_block_isbad &&
				    x1600_nand_block_isbad(start))
					continue;
				if (asset_phys_read(start, magic,
						    sizeof(magic)) != 0)
					continue;
				if (memcmp(magic, ASSET_MAGIC, 8) != 0)
					continue;
				rc = asset_try_base(start);
				if (rc < 0 && errno == ENOMEM)
					return -1;
			}
		}
	}

	/* 2. If neither slot matched, preserve the old generic behaviour:
	 * block-aligned scan upward through the whole flash. */
	if (!g_as.mounted) {
		uint32_t start = (g_as.req_base / bs) * bs;

		for (; !g_as.mounted &&
		     (uint64_t)start + ASSET_HEADER_SIZE <= flash_size;
		     start += bs) {
			uint8_t magic[8];

			if (x1600_nand_block_isbad &&
			    x1600_nand_block_isbad(start))
				continue;
			if (asset_phys_read(start, magic, sizeof(magic)) != 0)
				continue;
			if (memcmp(magic, ASSET_MAGIC, 8) != 0)
				continue;
			rc = asset_try_base(start);
			if (rc < 0 && errno == ENOMEM)
				return -1;
		}
	}

	if (!g_as.mounted) {
		errno = ENOENT;
		return -1;
	}
	return 0;
}

int hontoh_assetfs_is_mounted(void)
{
	return g_as.mounted;
}

void hontoh_assetfs_set_base(uint32_t byte_off)
{
	if (byte_off == 0u)
		g_as.req_base = HONTOH_ASSET_BASE_DEFAULT;
	else
		g_as.req_base = byte_off;
	asset_unmount();
}

uint32_t hontoh_assetfs_get_base(void)
{
	return g_as.mounted ? g_as.base : 0u;
}

void hontoh_assetfs_shutdown(void)
{
	int i;

	for (i = 0; i < HONTOH_ASSET_MAX_FD; i++) {
		free(g_fds[i].zbuf);
		g_fds[i].zbuf = NULL;
	}
	asset_unmount();
	memset(g_fds, 0, sizeof(g_fds));
	memset(g_as.dirs, 0, sizeof(g_as.dirs));
	g_as.prefix_len = 0;
	g_as.prefix[0] = '\0';
}

/* ---- lookup ------------------------------------------------------------------------------ */

/* Binary search: first entry with path >= key (entry_count when none). */
static uint32_t asset_lower_bound(const char *key)
{
	uint32_t lo = 0, hi = g_as.entry_count;

	while (lo < hi) {
		uint32_t mid = lo + (hi - lo) / 2;

		if (strcmp(asset_entry_path(mid), key) < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

/* Exact file match: entry index or -1. */
static int asset_find_file(const char *full)
{
	uint32_t i = asset_lower_bound(full);

	if (i < g_as.entry_count &&
	    strcmp(asset_entry_path(i), full) == 0 &&
	    (g_as.entries[i].type == ASSET_TYPE_FILE ||
	     g_as.entries[i].type == ASSET_TYPE_FILE_ZLIB))
		return (int)i;
	return -1;
}

/* 1 when `full` names a directory (explicit entry or implicit by prefix). */
static int asset_is_dir(const char *full)
{
	uint32_t i;
	char with_slash[HONTOH_FS_MAX_PATH + 2];
	size_t flen = strlen(full);

	if (flen + 2 > sizeof(with_slash))
		return 0;
	memcpy(with_slash, full, flen);
	with_slash[flen] = '/';
	with_slash[flen + 1] = '\0';

	i = asset_lower_bound(full);
	if (i < g_as.entry_count &&
	    strcmp(asset_entry_path(i), full) == 0 &&
	    g_as.entries[i].type == ASSET_TYPE_DIR)
		return 1;
	i = asset_lower_bound(with_slash);
	return i < g_as.entry_count &&
	       strncmp(asset_entry_path(i), with_slash, flen + 1) == 0;
}

/* ---- stat helpers ---------------------------------------------------------------------------- */

static void asset_fill_stat(struct stat *st, const struct asset_entry *e,
			    int is_dir)
{
	memset(st, 0, sizeof(*st));
	if (is_dir || (e && e->type == ASSET_TYPE_DIR)) {
		st->st_mode = S_IFDIR | 0555;
		st->st_size = 0;
	} else {
		st->st_mode = S_IFREG | 0555;
		st->st_size = (off_t)e->size;
	}
	st->st_mtime = (time_t)g_as.build_time;
	st->st_ctime = st->st_mtime;
	st->st_atime = st->st_mtime;
	st->st_blksize = 512;
	st->st_blocks = (long)(((uint64_t)st->st_size + 511u) / 512u);
	st->st_nlink = 1;
	st->st_uid = 0;
	st->st_gid = 0;
}

/* ---- fd-level API ---------------------------------------------------------------------------- */

static struct asset_fd *asset_fd_get(int fd)
{
	int i = fd - HONTOH_ASSET_FD_BASE;

	if (i < 0 || i >= HONTOH_ASSET_MAX_FD || !g_fds[i].used) {
		errno = EBADF;
		return NULL;
	}
	return &g_fds[i];
}

static int asset_fd_in_range(int fd)
{
	return fd >= HONTOH_ASSET_FD_BASE &&
	       fd < HONTOH_ASSET_FD_BASE + HONTOH_ASSET_MAX_FD;
}

static int asset_fd_alloc(uint32_t entry, int is_dir)
{
	int i;

	for (i = 0; i < HONTOH_ASSET_MAX_FD; i++) {
		if (!g_fds[i].used) {
			memset(&g_fds[i], 0, sizeof(g_fds[i]));
			g_fds[i].used = 1;
			g_fds[i].entry = entry;
			g_fds[i].is_dir = (uint8_t)is_dir;
			g_fds[i].pos = 0;
			return HONTOH_ASSET_FD_BASE + i;
		}
	}
	errno = EMFILE;
	return -1;
}

int hontoh_assetfs_open(const char *path, int flags, int *out_fd)
{
	char abs[HONTOH_FS_MAX_PATH];
	char rel[HONTOH_FS_MAX_PATH];
	char full[HONTOH_FS_MAX_PATH + 2];
	int e, fd;

	if (!g_as.mounted || !out_fd)
		return 0;
	if (asset_normalize(path, abs, sizeof(abs)) != 0)
		return (errno == ENAMETOOLONG) ? -1 : 0;
	if (!asset_under_prefix(abs))
		return 0;
	if (asset_rel_path(abs, rel, sizeof(rel)) != 0)
		return 0;
	if (asset_full_path(rel, full, sizeof(full)) != 0)
		return -1;

	/* The mount prefix itself (and any directory) opens read-only. */
	if (rel[0] == '\0' || asset_is_dir(full)) {
		if ((flags & O_ACCMODE) != O_RDONLY || (flags & O_TRUNC)) {
			errno = EISDIR;
			return -1;
		}
		fd = asset_fd_alloc(0, 1);
		if (fd < 0)
			return -1;
		*out_fd = fd;
		return 1;
	}

	e = asset_find_file(full);
	if (e < 0)
		return 0;	/* not in the archive: fall through to FatFs */

	/* Read-only archive: only plain read requests are served. */
	if ((flags & O_ACCMODE) != O_RDONLY ||
	    (flags & (O_TRUNC | O_CREAT | O_EXCL | O_APPEND))) {
		errno = EACCES;
		return -1;
	}

	{
		uint8_t *zbuf = NULL;

		if (g_as.entries[e].type == ASSET_TYPE_FILE_ZLIB &&
		    asset_load_zlib(&g_as.entries[e], &zbuf) != 0)
			return -1;
		fd = asset_fd_alloc((uint32_t)e, 0);
		if (fd < 0) {
			free(zbuf);
			return -1;
		}
		if (zbuf)
			asset_fd_get(fd)->zbuf = zbuf;
	}
	*out_fd = fd;
	return 1;
}

int hontoh_assetfs_read(int fd, void *buf, size_t count, ssize_t *out)
{
	struct asset_fd *f;
	const struct asset_entry *e;
	uint32_t avail;
	uint8_t *p = (uint8_t *)buf;

	if (!g_as.mounted)
		return 0;
	if (!asset_fd_in_range(fd))
		return 0;
	f = asset_fd_get(fd);
	if (!f)
		return -1;
	if (f->is_dir) {
		errno = EISDIR;
		return -1;
	}
	if (!buf && count > 0) {
		errno = EFAULT;
		return -1;
	}
	if (count == 0) {
		*out = 0;
		return 1;
	}

	e = &g_as.entries[f->entry];
	if (f->pos >= e->size) {
		*out = 0;	/* EOF */
		return 1;
	}
	avail = e->size - f->pos;
	if (count > avail)
		count = avail;

	if (e->type == ASSET_TYPE_FILE_ZLIB && f->zbuf != NULL) {
		memcpy(p, f->zbuf + f->pos, count);
		f->pos += count;
		*out = (ssize_t)count;
		return 1;
	}

	if (asset_read_logical(e->offset + f->pos, p, count) != 0) {
		errno = EIO;
		return -1;
	}
	f->pos += count;
	*out = (ssize_t)count;
	return 1;
}

int hontoh_assetfs_lseek(int fd, off_t offset, int whence, off_t *out)
{
	struct asset_fd *f;
	const struct asset_entry *e;
	int64_t base, target;

	if (!g_as.mounted)
		return 0;
	if (!asset_fd_in_range(fd))
		return 0;
	f = asset_fd_get(fd);
	if (!f)
		return -1;
	if (f->is_dir) {
		errno = ESPIPE;
		return -1;
	}
	e = &g_as.entries[f->entry];
	switch (whence) {
	case SEEK_SET:
		base = 0;
		break;
	case SEEK_CUR:
		base = (int64_t)f->pos;
		break;
	case SEEK_END:
		base = (int64_t)e->size;
		break;
	default:
		errno = EINVAL;
		return -1;
	}
	target = base + (int64_t)offset;
	if (target < 0) {
		errno = EINVAL;
		return -1;
	}
	if (target > (int64_t)e->size)
		target = (int64_t)e->size;
	f->pos = (uint32_t)target;
	*out = (off_t)f->pos;
	return 1;
}

int hontoh_assetfs_close(int fd, int *rc)
{
	struct asset_fd *f;

	if (!g_as.mounted || !asset_fd_in_range(fd))
		return 0;
	f = asset_fd_get(fd);
	if (!f)
		return -1;
	free(f->zbuf);
	f->zbuf = NULL;
	f->used = 0;
	*rc = 0;
	return 1;
}

int hontoh_assetfs_fsync(int fd, int *rc)
{
	if (!g_as.mounted || !asset_fd_in_range(fd))
		return 0;
	if (!asset_fd_get(fd))
		return -1;
	*rc = 0;		/* read-only archive: nothing to flush */
	return 1;
}

int hontoh_assetfs_fstat(int fd, struct stat *st)
{
	struct asset_fd *f;

	if (!g_as.mounted || !st || !asset_fd_in_range(fd))
		return 0;
	f = asset_fd_get(fd);
	if (!f)
		return -1;
	if (f->is_dir)
		asset_fill_stat(st, NULL, 1);
	else
		asset_fill_stat(st, &g_as.entries[f->entry], 0);
	return 1;
}

/* ---- stat / access ---------------------------------------------------------------------------- */

int hontoh_assetfs_stat(const char *path, struct stat *st)
{
	char abs[HONTOH_FS_MAX_PATH];
	char rel[HONTOH_FS_MAX_PATH];
	char full[HONTOH_FS_MAX_PATH + 2];
	int e;

	if (!g_as.mounted || !st)
		return 0;
	if (asset_normalize(path, abs, sizeof(abs)) != 0)
		return (errno == ENAMETOOLONG) ? -1 : 0;
	if (!asset_under_prefix(abs))
		return 0;
	if (asset_rel_path(abs, rel, sizeof(rel)) != 0)
		return 0;
	if (asset_full_path(rel, full, sizeof(full)) != 0)
		return -1;

	e = asset_find_file(full);
	if (e >= 0) {
		asset_fill_stat(st, &g_as.entries[e], 0);
		return 1;
	}
	if (rel[0] == '\0' || asset_is_dir(full)) {
		asset_fill_stat(st, NULL, 1);
		return 1;
	}
	errno = ENOENT;
	return 0;		/* not in the archive: caller falls through */
}

int hontoh_assetfs_access(const char *path, int amode)
{
	struct stat st;
	int rc;

	if (!g_as.mounted)
		return 0;
	if (amode & ~(int)(0x4 | 0x2 | 0x1))	/* R_OK|W_OK|X_OK only */
		return 0;

	rc = hontoh_assetfs_stat(path, &st);
	if (rc != 1)
		return rc;		/* 0 = not ours, -1 = error */
	if (amode & 0x2) {		/* W_OK: read-only media */
		errno = EACCES;
		return -1;
	}
	return 1;			/* F_OK/R_OK/X_OK pass */
}

/* ---- directory streams --------------------------------------------------------------------------- */

int hontoh_assetfs_opendir(const char *path, void **out)
{
	char abs[HONTOH_FS_MAX_PATH];
	char rel[HONTOH_FS_MAX_PATH];
	char full[HONTOH_FS_MAX_PATH + 2];
	char with_slash[HONTOH_FS_MAX_PATH + 3];
	struct asset_dir *d;
	size_t flen;
	int k;

	if (!g_as.mounted || !out)
		return 0;
	if (asset_normalize(path, abs, sizeof(abs)) != 0)
		return (errno == ENAMETOOLONG) ? -1 : 0;
	if (!asset_under_prefix(abs))
		return 0;
	if (asset_rel_path(abs, rel, sizeof(rel)) != 0)
		return 0;
	if (asset_full_path(rel, full, sizeof(full)) != 0)
		return -1;

	flen = strlen(full);
	if (flen > 0 && !asset_is_dir(full)) {
		errno = ENOTDIR;
		return -1;
	}

	for (k = 0; k < ASSET_DIR_STREAMS; k++) {
		if (!g_as.dirs[k].used)
			break;
	}
	if (k == ASSET_DIR_STREAMS) {
		errno = EMFILE;
		return -1;
	}

	d = &g_as.dirs[k];
	memset(d, 0, sizeof(*d));
	d->magic = ASSET_DIR_MAGIC;
	d->used = 1;
	d->full_len = (uint32_t)flen;
	memcpy(d->full, full, flen + 1);
	d->idx = 0;

	/* Start the cursor at the first entry under <full>/ (entries of
	 * the mount prefix itself start with prefix + '/'). */
	if (flen + 2 <= sizeof(with_slash)) {
		memcpy(with_slash, full, flen);
		with_slash[flen] = '/';
		with_slash[flen + 1] = '\0';
		d->idx = asset_lower_bound(with_slash);
	}
	*out = d;
	return 1;
}

/* 1 when the first component of the entry path p (after its directory
 * prefix of flen bytes) equals the component child[0..comp). */
static int asset_child_eq(const char *p, size_t flen, const char *child,
			  size_t comp)
{
	const char *c = p + flen + 1;

	return strncmp(c, child, comp) == 0 &&
	       (c[comp] == '/' || c[comp] == '\0');
}

int hontoh_assetfs_readdir(void *dir, struct dirent **out)
{
	struct asset_dir *d = (struct asset_dir *)dir;
	uint32_t i;
	char with_slash[HONTOH_FS_MAX_PATH + 3];

	if (!g_as.mounted || !d || d->magic != ASSET_DIR_MAGIC || !d->used)
		return 0;	/* not one of our streams */

	for (i = d->idx; i < g_as.entry_count;) {
		const char *p = asset_entry_path(i);
		const char *child;
		size_t clen, flen = d->full_len;
		size_t comp;		/* first component length */
		int is_dir;
		uint32_t j;

		if (strncmp(p, d->full, flen) != 0)
			break;			/* left the directory run */
		if (p[flen] == '\0') {		/* the dir's own entry */
			i++;
			continue;
		}
		if (p[flen] != '/')
			break;

		child = p + flen + 1;	/* skip the '/' */
		comp = strcspn(child, "/");	/* first component */
		clen = strlen(child);
		/* a deeper entry makes the first component an implicit dir */
		is_dir = (comp != clen) ||
			 g_as.entries[i].type == ASSET_TYPE_DIR;

		/* a plain child is a dir when entries live below it */
		if (comp == clen &&
		    flen + 1 + comp + 2 <= sizeof(with_slash)) {
			memcpy(with_slash, p, flen + 1 + comp);
			with_slash[flen + 1 + comp] = '/';
			with_slash[flen + 2 + comp] = '\0';
			is_dir = is_dir ||
				 (i + 1 < g_as.entry_count &&
				  strncmp(asset_entry_path(i + 1),
					  with_slash,
					  flen + 1 + comp + 1) == 0);
		}

		if (comp >= sizeof(d->ent.d_name)) {
			/* too long for dirent: skip this child's run */
			i++;
			while (i < g_as.entry_count &&
			       strncmp(asset_entry_path(i), d->full,
				       flen + 1) == 0 &&
			       asset_child_eq(asset_entry_path(i), flen,
					      child, comp))
				i++;
			continue;
		}

		memset(&d->ent, 0, sizeof(d->ent));
		d->ent.d_ino = ++g_dirent_ino;
		d->ent.d_off = (long)i;
		d->ent.d_reclen = (unsigned short)sizeof(struct dirent);
		d->ent.d_type = is_dir ? DT_DIR : DT_REG;
		memcpy(d->ent.d_name, child, comp);
		d->ent.d_name[comp] = '\0';

		/* advance the cursor past the whole child run (the same
		 * first component is contiguous in sorted order) */
		j = i + 1;
		while (j < g_as.entry_count &&
		       strncmp(asset_entry_path(j), d->full, flen + 1) == 0 &&
		       asset_entry_path(j)[flen + 1] != '\0' &&
		       asset_child_eq(asset_entry_path(j), flen, child, comp))
			j++;
		i = d->idx = j;
		*out = &d->ent;
		return 1;
	}
	*out = NULL;		/* end of directory */
	return 1;
}

int hontoh_assetfs_rewinddir(void *dir)
{
	struct asset_dir *d = (struct asset_dir *)dir;

	if (!g_as.mounted || !d || d->magic != ASSET_DIR_MAGIC || !d->used)
		return 0;
	d->idx = 0;
	return 1;
}

int hontoh_assetfs_closedir(void *dir, int *rc)
{
	struct asset_dir *d = (struct asset_dir *)dir;

	if (!g_as.mounted || !d || d->magic != ASSET_DIR_MAGIC || !d->used)
		return 0;
	d->magic = 0;
	d->used = 0;
	*rc = 0;
	return 1;
}
