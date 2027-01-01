/*---------------------------------------------------------------------------/
/  Configurations of FatFs Module R0.15 - Hontoh RTOS configuration
/---------------------------------------------------------------------------*/

#define FFCONF_DEF	80286	/* Revision ID (must match the R0.15 ff.h) */

/*---------------------------------------------------------------------------/
/ Function Configurations
/---------------------------------------------------------------------------*/

#define FF_FS_READONLY	0
/* Read/write: the player runtime must create settings and cache files. */


#define FF_FS_MINIMIZE	0
/* Full API set: f_stat(), f_getfree(), f_unlink(), f_mkdir(), f_truncate(),
/  f_rename(), f_opendir()/f_readdir()/f_closedir(), f_lseek() all enabled. */


#define FF_USE_FIND		0
/* Filtered directory read not used. */


#define FF_USE_MKFS		0
/* No formatter: cards are pre-formatted (FAT32/exFAT by the OS). */


#define FF_USE_FASTSEEK	0
/* Cluster link map not used yet; audio streaming seeks stay on the plain
/  f_lseek() path. */


#define FF_USE_EXPAND	0


#define FF_USE_CHMOD	1
/* f_chmod()/f_utime() enabled (available through the VFS layer later). */


#define FF_USE_LABEL	0


#define FF_USE_FORWARD	0


#define FF_USE_STRFUNC	1
#define FF_PRINT_LLI	1
#define FF_PRINT_FLOAT	0
#define FF_STRF_ENCODE	3
/* String functions enabled without LF-CRLF conversion.  With LFN UTF-8
/  (FF_LFN_UNICODE = 2) FF_STRF_ENCODE 3 reads/writes files as UTF-8.
/  No floating point support (the RTOS runs soft-float free). */


/*---------------------------------------------------------------------------/
/ Locale and Namespace Configurations
/---------------------------------------------------------------------------*/

#define FF_CODE_PAGE	437
/* U.S. OEM code page: covers legacy SFN entries; LFN (below) carries real
/  Unicode names, so 437 is the safe, small choice. */


#define FF_USE_LFN		3
#define FF_MAX_LFN		255
/* Long file names with a dynamically allocated working buffer on the heap
/  (ff_memalloc/ff_memfree in rtos/src/fs/diskio.c).  Heap allocation keeps
/  the LFN buffer out of every task stack (FF_USE_LFN 2) and is serialised
/  by the VFS mutex in rtos/src/fs/vfs.c, so the always-not-thread-safe
/  nature of LFN is contained.  Full 255-unit buffer per the spec. */


#define FF_LFN_UNICODE	2
/* API path names are UTF-8 (TCHAR = char).  POSIX names from the VFS layer
/  pass straight through without conversion. */


#define FF_LFN_BUF		255
#define FF_SFN_BUF		12


#define FF_FS_RPATH		2
/* Relative path support incl. f_getcwd(); the VFS resolves relative paths
/  against its own process-wide cwd itself, this only keeps the FatFs-side
/  functions available if ever needed. */


/*---------------------------------------------------------------------------/
/ Drive/Volume Configurations
/---------------------------------------------------------------------------*/

#define FF_VOLUMES		2
/* Logical drive 0 = X1600_SD_TF (MSC1 microSD), 1 = X1600_SD_WIFI
/  (reserved for a future SDIO block device; diskio reports STA_NOINIT). */


#define FF_STR_VOLUME_ID	0
/* Numeric volume IDs only ("0:", "1:"); path mapping to /mnt/sd_0 etc. is
/  done by the VFS in rtos/src/fs/vfs.c. */


#define FF_MULTI_PARTITION	0
/* One volume per physical drive; only the first FAT/exFAT partition is
/  mounted (MBR partition 0 / super-floppy). */


#define FF_MIN_SS		512
#define FF_MAX_SS		512
/* SD cards are always 512-byte sector devices. */


#define FF_LBA64		1
/* 64-bit LBA: exFAT GPT partitions > 2 TiB are representable.  The current
/  SD driver API (x1600_sd_read_blocks) still takes 32-bit LBA, so
/  rtos/src/fs/diskio.c rejects sectors beyond 4 GiB-1.  Cards report their
/  size through GET_SECTOR_COUNT as uint32_t 512-byte blocks, which caps at
/  2 TiB anyway. */


#define FF_MIN_GPT		0x10000000
/* Only relevant for f_mkfs/f_fdisk (disabled). */


#define FF_USE_TRIM		0


/*---------------------------------------------------------------------------/
/ System Configurations
/---------------------------------------------------------------------------*/

#define FF_FS_TINY		0
/* Each FIL keeps its own 512-byte window; RAM is plentiful (64 MiB) and
/  this avoids re-reading sectors interleaved between open files. */


#define FF_FS_EXFAT		1
/* exFAT support for SDXC cards, together with FF_LBA64.  Requires LFN. */


#define FF_FS_NORTC		0
#define FF_NORTC_MON	1
#define FF_NORTC_MDAY	1
#define FF_NORTC_YEAR	2027
/* There is no RTC driver yet: get_fattime() in rtos/src/fs/diskio.c returns
/  a fixed 2027-01-01 00:00:00.  When a real RTC lands, implement it there. */


#define FF_FS_NOFSINFO	0


#define FF_FS_LOCK		0
/* File share lock disabled; the VFS mutex serialises all access so
/  duplicated open cannot corrupt metadata. */


#define FF_FS_REENTRANT	0
/* FatFs re-entrancy disabled: the VFS layer (rtos/src/fs/vfs.c) serialises
/  every call with a priority-inheritance µITRON mutex, which also covers
/  the non-reentrant f_mount.  No ff_mutex_* functions required. */

/*--- End of configuration options ---*/
