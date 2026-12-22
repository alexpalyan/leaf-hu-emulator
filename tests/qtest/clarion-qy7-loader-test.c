/*
 * QTest for the clarion-qy7 built-in kernel loader
 *
 * A NOR image whose first bytes are erased has no boot loaders, so the
 * machine loads the kernel image itself. The tests build a synthetic
 * Windows CE ROM header with a single nk.exe entry and check where the CPU
 * starts, and that an image with no kernel image at all falls back to the
 * reset vector.
 *
 * Copyright (c) 2026 Marek Hobler
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"

#define FLASH_SIZE  (8 * 1024 * 1024)
#define NK1_OFF     0x40000
#define PROD_OFF    0xa000
#define PROD_MODEL  0x40

/* The synthetic kernel image, as offsets from the start of NK1. */
#define ROMHDR_OFF  0x1000
#define NAME_OFF    0x1100
#define E32_OFF     0x1120
#define IMAGE_LEN   0x2000

#define PHYSFIRST   0x8c000000      /* P1 address of the image */
#define RAM_PHYS    0x0c000000      /* where the loader copies it */
#define ENTRY_RVA   0x3000
#define ENTRY       (PHYSFIRST + ENTRY_RVA)
#define RESET_PC    0xa0000000

#define MARKER      0x12345678

static void put32(uint8_t *img, size_t off, uint32_t v)
{
    stl_le_p(img + off, v);
}

/* An erased NOR with a PROD block, and with the kernel image on request. */
static char *flash_image(bool with_kernel)
{
    g_autofree uint8_t *img = g_malloc(FLASH_SIZE);
    char *path;
    int fd;

    memset(img, 0xff, FLASH_SIZE);
    memcpy(img + PROD_OFF, "PROD", 4);
    memcpy(img + PROD_OFF + PROD_MODEL, "QY7200ND", 8);

    if (with_kernel) {
        /* Image header: the ECEC magic, the TOC address and its offset. */
        put32(img, NK1_OFF, MARKER);
        memcpy(img + NK1_OFF + 0x40, "ECEC", 4);
        put32(img, NK1_OFF + 0x44, PHYSFIRST + ROMHDR_OFF);
        put32(img, NK1_OFF + 0x48, ROMHDR_OFF);

        /* ROM header: the image bounds and one module. */
        put32(img, NK1_OFF + ROMHDR_OFF + 0x08, PHYSFIRST);
        put32(img, NK1_OFF + ROMHDR_OFF + 0x0c, PHYSFIRST + IMAGE_LEN);
        put32(img, NK1_OFF + ROMHDR_OFF + 0x10, 1);

        /* Its TOC entry, with the name and the e32 header it points at. */
        put32(img, NK1_OFF + ROMHDR_OFF + 0x54 + 0x10,
              PHYSFIRST + NAME_OFF);
        put32(img, NK1_OFF + ROMHDR_OFF + 0x54 + 0x14, PHYSFIRST + E32_OFF);
        memcpy(img + NK1_OFF + NAME_OFF, "nk.exe", 7);
        put32(img, NK1_OFF + E32_OFF + 4, ENTRY_RVA);
        put32(img, NK1_OFF + E32_OFF + 8, PHYSFIRST);
    }

    fd = g_file_open_tmp("qy7-flash-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, img, FLASH_SIZE), ==, FLASH_SIZE);
    close(fd);
    return path;
}

static QTestState *qy7_start(const char *flash)
{
    return qtest_initf("-machine clarion-qy7 "
                       "-drive if=pflash,format=raw,file=%s", flash);
}

static void assert_pc(QTestState *qts, uint32_t pc)
{
    g_autofree char *regs = qtest_hmp(qts, "info registers");
    g_autofree char *want = g_strdup_printf("pc=0x%08x", pc);

    g_assert_nonnull(strstr(regs, want));
}

/* With a kernel image the CPU starts at the nk.exe entry point. */
static void test_builtin_loader(void)
{
    g_autofree char *flash = flash_image(true);
    QTestState *qts = qy7_start(flash);

    assert_pc(qts, ENTRY);
    /* The image is in RAM at the address its header asks for. */
    g_assert_cmphex(qtest_readl(qts, RAM_PHYS), ==, MARKER);
    qtest_quit(qts);
    g_unlink(flash);
}

/* Without one the machine starts where it did before the loader existed. */
static void test_no_kernel_image(void)
{
    g_autofree char *flash = flash_image(false);
    QTestState *qts = qy7_start(flash);

    assert_pc(qts, RESET_PC);
    qtest_quit(qts);
    g_unlink(flash);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/clarion-qy7/builtin-loader", test_builtin_loader);
    qtest_add_func("/clarion-qy7/no-kernel-image", test_no_kernel_image);
    return g_test_run();
}
