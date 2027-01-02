/*
 * Hontoh RTOS stage-1 boot loader (X1600E).
 *
 * Stored uncompressed in the kernel slot and directly booted by the
 * on-NAND SPL of the V1 boot chain as a legacy Linux uImage: the SPL reads
 * the whole uImage to ih_load-64 and jumps to ih_ep = 0x80F00000.  This
 * loader is linked at 0x80F00000; it reads the gzip-compressed full player
 * from the HONTOHAS1 archive in NAND, inflates it to 0x81000000, flushes
 * the caches and jumps to the player entry.
 */
#include "hontoh/platform.h"
#include "hontoh/assetfs.h"
#include "hontoh/nand.h"
#include "hontoh/display.h"
#include "hontoh/backlight.h"
#include "../src/platform/x1600/x1600_regs.h"

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>

#define PLAYER_ENTRY   0x81000000u
#define PLAYER_MAX     (48u * 1024u * 1024u)
#define GZ_IN_BASE     0x83000000u
#define GZ_IN_MAX      (8u * 1024u * 1024u)
#define PLAYER_PATH    "/usr/resource/.boot/player.gz"

extern size_t tinfl_decompress_mem_to_mem(void *out, size_t out_len,
                                          const void *src, size_t src_len,
                                          int flags);

static void puts_raw(const char *s)
{
    while (*s)
        x1600_uart_putc(*s++);
}

static void put_hex(uint32_t v)
{
    static const char hex[] = "0123456789abcdef";
    char b[11];
    b[0] = '0'; b[1] = 'x';
    for (int i = 0; i < 8; i++)
        b[2 + i] = hex[(v >> (28 - 4 * i)) & 0xf];
    b[10] = 0;
    puts_raw(b);
}

static int g_display_up;

static void splash_solid(uint16_t color)
{
    uint16_t *fb = x1600_display_fb();
    uint32_t n = HONTOH_SCREEN_WIDTH * HONTOH_SCREEN_HEIGHT;

    while (n--)
        *fb++ = color;
    x1600_display_flush(NULL);
}

/* Small, cheap progress mark in the top-left corner (visible without
 * changing the white background): blue = archive mounted, green = player.gz
 * read, yellow = inflated.  Red = stage-1 failure. */
static void splash_mark(uint16_t color)
{
    struct hontoh_rect r = { 0, 0, 32, 32 };
    uint16_t *fb = x1600_display_fb();
    uint16_t y, x;

    if (!g_display_up)
        return;
    for (y = 0; y < r.h; y++)
        for (x = 0; x < r.w; x++)
            fb[(uint32_t)y * HONTOH_SCREEN_WIDTH + x] = color;
    x1600_display_flush(&r);
}

static void fail(const char *msg, uint32_t code)
{
    if (g_display_up)
        splash_solid(0xF800u);	/* red: stage-1 failed, see UART reason */
    puts_raw("stage1: FAIL ");
    puts_raw(msg);
    puts_raw(" ");
    put_hex(code);
    puts_raw("\n");
    for (;;)
        __asm__ volatile ("wait");
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Flush the whole XBurst L1 caches using the exact sequence from the SDK's
 * arch/mips/xburst/soc-x1600/include/soc/cache.h (__jz_flush_cache_all):
 * 16 KiB I and D caches, 32-byte lines.  Index_Writeback_Inv_D writes the
 * freshly inflated player out to DRAM; Index_Store_Tag_I invalidates the
 * instruction cache so the jump fetches the new code from DRAM. */
static void flush_caches_all(void)
{
    uint32_t a;

    __asm__ volatile ("mtc0 $0, $28\n\t" ::: "memory");
    for (a = 0x80000000u; a < 0x80000000u + 16384u; a += 32u)
        __asm__ volatile (".set mips32\n\tcache 0x01, 0(%0)\n\t.set mips0"
                          :: "r"(a));
    for (a = 0x80000000u; a < 0x80000000u + 16384u; a += 32u)
        __asm__ volatile (".set mips32\n\tcache 0x08, 0(%0)\n\t.set mips0"
                          :: "r"(a));
    /* Invalidate the branch target buffer (SDK cache.h) so no stale
     * branch prediction survives the code replacement. */
    __asm__ volatile (".set mips32\n\t"
                      "mfc0 $26, $16, 7\n\t"
                      "nop\n\t"
                      "ori $26, $26, 2\n\t"
                      "mtc0 $26, $16, 7\n\t"
                      "nop\n\t"
                      ".set mips0\n\t" ::: "memory");
    __asm__ volatile ("sync\n\t"
                      "lw $0, 0(%0)" :: "r"(0xa0000000u) : "memory");
}

void __assert_fail(const char *expr, const char *file, int line, const char *func)
{
    (void)func;
    puts_raw("stage1: assert ");
    puts_raw(expr ? expr : "?");
    puts_raw(" at ");
    puts_raw(file ? file : "?");
    puts_raw(":");
    put_hex((uint32_t)line);
    puts_raw("\n");
    for (;;)
        __asm__ volatile ("wait");
}

int main(void)
{
    int fd = -1;
    off_t end = 0;
    off_t image_size = 0;
    uint8_t *in = (uint8_t *)(uintptr_t)GZ_IN_BASE;
    const uint8_t *p;
    size_t gz_len, hdr, isize;
    int disp_rc;

    /* Earliest possible sign of life: the V1 white status LED is a plain
     * GPIO (PC01, active high; stock leds_sgm31324_add wled_gpio=PC01).
     * No I2C/PMIC dependency, so it lights even if NAND or the player
     * hangs later. */
    x1600_gpio_set_func(X1600_GPIO_PC(1), X1600_GPIO_OUTPUT1,
                        X1600_GPIO_PULL_NONE);

    x1600_platform_early_init();
    /* No panel handoff is valid until this stage-1 has brought it up. */
    *(volatile uint32_t *)(uintptr_t)HONTOH_DISPLAY_HANDOFF_ADDR = 0u;

    /* Bring up the panel and light the backlight before anything else
     * that can fail or stall (console UART, NAND, inflate, player): a
     * white splash is visible even if the archive or the player later
     * fails, and proves that stage-1 itself executed.  Both drivers are
     * idempotent; the player re-initialises them when it starts. */
    disp_rc = x1600_display_init();
    if (disp_rc == 0) {
        g_display_up = 1;
        splash_solid(0xffffu);	/* white boot splash */
        *(volatile uint32_t *)(uintptr_t)HONTOH_DISPLAY_HANDOFF_ADDR =
            HONTOH_DISPLAY_HANDOFF_MAGIC;
    }
    (void)hontoh_backlight_init();
    hontoh_backlight_set(100);

    x1600_uart_early_init();
    puts_raw("\nHontoh RTOS stage-1 loader\n");
    puts_raw("stage1: display ");
    if (disp_rc == 0) {
        puts_raw("ok\n");
    } else {
        put_hex((uint32_t)(int32_t)disp_rc);
        puts_raw(" (retrying)\n");
        disp_rc = x1600_display_init();
        if (disp_rc == 0) {
            g_display_up = 1;
            splash_solid(0xffffu);
            *(volatile uint32_t *)(uintptr_t)HONTOH_DISPLAY_HANDOFF_ADDR =
                HONTOH_DISPLAY_HANDOFF_MAGIC;
            puts_raw("stage1: display ok on retry\n");
        } else {
            puts_raw("stage1: display still failed ");
            put_hex((uint32_t)(int32_t)disp_rc);
            puts_raw("\n");
        }
    }

    if (hontoh_assetfs_init() != 0) {
        puts_raw("stage1: asset archive not found (NAND id ");
        put_hex(x1600_nand_id());
        puts_raw(")\n");
        fail("assetfs", 1);
    }
    puts_raw("stage1: NAND ");
    puts_raw(x1600_nand_name());
    puts_raw(", archive at ");
    put_hex(hontoh_assetfs_get_base());
    puts_raw("\n");
    splash_mark(0x001Fu);	/* blue: archive mounted */

    if (hontoh_assetfs_open(PLAYER_PATH, 0 /* O_RDONLY */, &fd) != 1)
        fail("open player archive entry", (uint32_t)(int32_t)errno);
    if (hontoh_assetfs_lseek(fd, 0, 2 /* SEEK_END */, &image_size) != 1 ||
        image_size <= 0 || (uint32_t)image_size > GZ_IN_MAX)
        fail("player image size", (uint32_t)image_size);
    /* Keep image_size intact: the lseek output parameter is overwritten
     * with the new offset (0) on rewind. */
    if (hontoh_assetfs_lseek(fd, 0, 0 /* SEEK_SET */, &end) != 1 ||
        end != 0)
        fail("rewind", (uint32_t)end);

    gz_len = 0;
    while (gz_len < (size_t)image_size) {
        ssize_t n = 0;
        /* read up to 64KB at a time through the asset hook */
        extern int hontoh_assetfs_read(int fd, void *buf, size_t count, ssize_t *out);
        uint32_t chunk = (uint32_t)((size_t)image_size - gz_len);
        if (chunk > 65536u)
            chunk = 65536u;
        if (hontoh_assetfs_read(fd, in + gz_len, chunk, &n) != 1 || n <= 0)
            fail("read player image", (uint32_t)gz_len);
        gz_len += (size_t)n;
    }
    {
        int rc = 0;
        (void)hontoh_assetfs_close(fd, &rc);
    }
    splash_mark(0x07E0u);	/* green: compressed player read */

    if (gz_len < 18 || in[0] != 0x1f || in[1] != 0x8b || in[2] != 8)
        fail("not a gzip stream", (uint32_t)gz_len);
    {
        uint8_t flg = in[3];
        hdr = 10;
        if (flg & 4) {           /* FEXTRA */
            if (hdr + 2 > gz_len)
                fail("gzip header", 0);
            hdr += 2 + ((size_t)in[hdr] | ((size_t)in[hdr + 1] << 8));
        }
        if (flg & 8) {           /* FNAME */
            while (hdr < gz_len && in[hdr]) hdr++;
            hdr++;
        }
        if (flg & 16) {          /* FCOMMENT */
            while (hdr < gz_len && in[hdr]) hdr++;
            hdr++;
        }
        if (flg & 2) hdr += 2;   /* FHCRC */
        if (hdr + 8 >= gz_len)
            fail("gzip header end", (uint32_t)hdr);
    }
    isize = rd32(in + gz_len - 4);
    if (isize < 1024u * 1024u || isize > PLAYER_MAX)
        fail("uncompressed size", (uint32_t)isize);
    puts_raw("stage1: inflating ");
    put_hex((uint32_t)gz_len);
    puts_raw(" -> ");
    put_hex((uint32_t)isize);
    puts_raw("\n");

    p = in + hdr;
    {
        size_t out = tinfl_decompress_mem_to_mem((void *)(uintptr_t)PLAYER_ENTRY,
                                                 isize, p, gz_len - hdr - 8, 0);
        if (out != isize)
            fail("inflate failed", (uint32_t)out);
    }
    flush_caches_all();
    splash_mark(0xFFE0u);	/* yellow: inflated, about to jump */
    puts_raw("stage1: jumping to player\n");
    {
        void (*entry)(void) = (void (*)(void))(uintptr_t)PLAYER_ENTRY;
        entry();
    }
    fail("player returned", 0);
    return 0;
}
