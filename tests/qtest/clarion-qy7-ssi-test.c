/*
 * QTest for the Clarion QY7 SSI audio block: SSISR reads idle, and HPB-DMAC
 * channels 12 and 13 to SSITDR are paced and played by clarion-hpbif.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <glib/gstdio.h>
#include "qemu/bswap.h"
#include "libqtest.h"

#define RAM_BUF         0x08100000
#define HPB_CH(n)       (0xFFC08000 + (n) * 0x40)
#define HPB_DSAR0(n)    (HPB_CH(n) + 0x00)
#define HPB_DDAR0(n)    (HPB_CH(n) + 0x04)
#define HPB_DTCR0(n)    (HPB_CH(n) + 0x08)
#define HPB_DSAR1(n)    (HPB_CH(n) + 0x0C)
#define HPB_DDAR1(n)    (HPB_CH(n) + 0x10)
#define HPB_DTCR1(n)    (HPB_CH(n) + 0x14)
#define HPB_DSASR(n)    (HPB_CH(n) + 0x18)
#define HPB_DTCSR(n)    (HPB_CH(n) + 0x20)
#define HPB_DCR(n)      (HPB_CH(n) + 0x28)
#define HPB_DCMDR(n)    (HPB_CH(n) + 0x2C)
#define HPB_QY7_DINTSR  0xFFC0880C
#define HPB_QY7_DTE0    0xFFC08810

#define SSI_BASE        0xFFE00000
#define SSI_A7_BASE     0x1FE00000
#define SSICR           0x0
#define SSISR           0x4
#define SSITDR          0x8
#define SSISR_IDLE      ((1u << 25) | (1u << 24) | 1u)

#define DCR_32BIT_TO_MODULE     ((2 << 8) | (1 << 5) | 2)
#define DCR_WAVESSI             0x00051222  /* CT | DIP, as wavessi1.dll */
#define DCMDR_DMEN              1
#define DCMDR_DNXT              2
#define DCMDR_DQEND             4
#define DSTPR_DMSTP             1
#define HPB_DSTPR(n)    (HPB_CH(n) + 0x30)
#define SSI_RST         0xFFCC0024
#define SSI_RST_A7      0x1FCC0024
#define BLOCK                   4096
#define MS                      1000000LL

static char *flash_path;

static QTestState *start(const char *opts)
{
    return qtest_initf("-machine clarion-qy7%s -drive if=pflash,format=raw,"
                       "readonly=on,file=%s", opts, flash_path);
}

/* A rising ramp, the same in both channels, starting at first. */
static void fill(QTestState *qts, unsigned words, unsigned first)
{
    g_autofree uint32_t *buf = g_new(uint32_t, words);
    unsigned i;

    for (i = 0; i < words; i++) {
        buf[i] = cpu_to_le32(0x00010001 * ((first + i) & 0x7fff));
    }
    qtest_memwrite(qts, RAM_BUF, buf, words * 4);
}

static void send_block(QTestState *qts, int ch, uint32_t tdr, unsigned words)
{
    qtest_writel(qts, HPB_QY7_DTE0, 1u << ch);
    qtest_writel(qts, HPB_DSAR0(ch), RAM_BUF);
    qtest_writel(qts, HPB_DDAR0(ch), tdr);
    qtest_writel(qts, HPB_DTCR0(ch), words);
    qtest_writel(qts, HPB_DCR(ch), DCR_32BIT_TO_MODULE);
    qtest_writel(qts, HPB_DCMDR(ch), DCMDR_DMEN);
}

/* Frames taken in 50 ms must match the rate, and the end must wait. */
static void check_paced(QTestState *qts, int ch, uint32_t tdr, unsigned rate)
{
    unsigned want = rate / 20, moved;

    send_block(qts, ch, tdr, BLOCK);
    g_assert_cmpuint(qtest_readl(qts, HPB_DTCSR(ch)), ==, BLOCK);
    qtest_clock_step(qts, 50 * MS);
    moved = BLOCK - qtest_readl(qts, HPB_DTCSR(ch));
    g_assert_cmpuint(moved, >=, want - 2);
    g_assert_cmpuint(moved, <=, want + 2);
    g_assert(!(qtest_readl(qts, HPB_QY7_DINTSR) & (1u << ch)));

    qtest_clock_step(qts, 1000 * MS);
    g_assert_cmpuint(qtest_readl(qts, HPB_DTCSR(ch)), ==, 0);
    g_assert(qtest_readl(qts, HPB_QY7_DINTSR) & (1u << ch));
    qtest_clock_step(qts, 3000 * MS);
}

/* The driver stops a channel and polls SSISR until the unit is idle. */
static void test_ssisr_idle(void)
{
    QTestState *qts = start(",audiodev=snd0 -audiodev none,id=snd0");
    int i;

    for (i = 1; i <= 2; i++) {
        uint32_t base = SSI_BASE + i * 0x10000;
        uint32_t a7 = SSI_A7_BASE + i * 0x10000;

        qtest_writel(qts, a7 + SSICR, 0x1c09c033);
        g_assert_cmphex(qtest_readl(qts, base + SSICR), ==, 0x1c09c033);
        qtest_writel(qts, a7 + SSICR, 0x0009c03a);
        g_assert_cmphex(qtest_readl(qts, a7 + SSISR) & SSISR_IDLE, ==,
                        SSISR_IDLE);
        g_assert_cmphex(qtest_readl(qts, base + SSISR) & SSISR_IDLE, ==,
                        SSISR_IDLE);
    }
    qtest_quit(qts);
}

/* module_reset: the SSI's reset bit must read back set, then clear. */
static void test_reset_latch(void)
{
    QTestState *qts = start(",audiodev=snd0 -audiodev none,id=snd0");

    qtest_writel(qts, SSI_RST_A7, 0x800);
    g_assert_cmphex(qtest_readl(qts, SSI_RST_A7) & 0x800, ==, 0x800);
    g_assert_cmphex(qtest_readl(qts, SSI_RST) & 0x800, ==, 0x800);
    qtest_writel(qts, SSI_RST_A7, 0);
    g_assert_cmphex(qtest_readl(qts, SSI_RST), ==, 0);

    /* A machine reset (leaving the diagnostic menu) clears the SSI state. */
    qtest_writel(qts, SSI_RST_A7, 0x400);
    qtest_writel(qts, SSI_A7_BASE + 0x10000 + SSICR, 0x1c09c033);
    qtest_system_reset(qts);
    g_assert_cmphex(qtest_readl(qts, SSI_RST), ==, 0);
    g_assert_cmphex(qtest_readl(qts, SSI_A7_BASE + 0x10000 + SSICR), ==, 0);
    qtest_quit(qts);
}

/*
 * module_txstop: DQEND while a set is still playing, then DMSTP. The rest of
 * the set is sent and its end bit is left in DINTSR for dmac_IsFinished.
 */
static void test_dqend(void)
{
    QTestState *qts = start(",audiodev=snd0 -audiodev none,id=snd0");

    send_block(qts, 12, SSI_A7_BASE + 0x10000 + SSITDR, BLOCK);
    qtest_clock_step(qts, 50 * MS);
    g_assert_cmpuint(qtest_readl(qts, HPB_DTCSR(12)), >, 0);
    g_assert(!(qtest_readl(qts, HPB_QY7_DINTSR) & (1u << 12)));
    qtest_writel(qts, HPB_DCMDR(12), DCMDR_DQEND);
    g_assert_cmpuint(qtest_readl(qts, HPB_DTCSR(12)), ==, 0);
    g_assert(qtest_readl(qts, HPB_QY7_DINTSR) & (1u << 12));
    qtest_writel(qts, HPB_DSTPR(12), DSTPR_DMSTP);
    g_assert(qtest_readl(qts, HPB_QY7_DINTSR) & (1u << 12));
    qtest_writel(qts, HPB_QY7_DTE0, 1u << 12);
    g_assert(!(qtest_readl(qts, HPB_QY7_DINTSR) & (1u << 12)));
    qtest_quit(qts);
}

/*
 * wavessi1/2.dll fill both sets, start with DMEN | DNXT and refill set 0 at
 * the first interrupt, so playback must begin with set 0.
 */
static void test_two_sets(void)
{
    QTestState *qts = start(",audiodev=snd0 -audiodev none,id=snd0");
    uint32_t tdr = SSI_A7_BASE + 0x10000 + SSITDR;
    uint32_t sasr;

    qtest_writel(qts, HPB_QY7_DTE0, 1u << 12);
    qtest_writel(qts, HPB_DSAR0(12), RAM_BUF);
    qtest_writel(qts, HPB_DDAR0(12), tdr);
    qtest_writel(qts, HPB_DTCR0(12), BLOCK);
    qtest_writel(qts, HPB_DSAR1(12), RAM_BUF + BLOCK * 4);
    qtest_writel(qts, HPB_DDAR1(12), tdr);
    qtest_writel(qts, HPB_DTCR1(12), BLOCK);
    qtest_writel(qts, HPB_DCR(12), DCR_WAVESSI);
    qtest_writel(qts, HPB_DCMDR(12), DCMDR_DMEN | DCMDR_DNXT);
    qtest_clock_step(qts, 50 * MS);
    sasr = qtest_readl(qts, HPB_DSASR(12));
    g_assert_cmphex(sasr, >, RAM_BUF);
    g_assert_cmphex(sasr, <, RAM_BUF + BLOCK * 4);
    qtest_writel(qts, HPB_DCMDR(12), DCMDR_DQEND);
    qtest_quit(qts);
}

static void test_paced(void)
{
    QTestState *qts = start(",audiodev=snd0 -audiodev none,id=snd0");

    check_paced(qts, 12, SSI_A7_BASE + 0x10000 + SSITDR, 22050);
    check_paced(qts, 13, SSI_A7_BASE + 0x20000 + SSITDR, 22050);
    /* The P4 address of SSITDR is the same port. */
    check_paced(qts, 12, SSI_BASE + 0x10000 + SSITDR, 22050);
    qtest_quit(qts);
}

static void test_rate_override(void)
{
    QTestState *qts = start(",audiodev=snd0,audio-rate=16000 "
                            "-audiodev none,id=snd0");

    check_paced(qts, 12, SSI_A7_BASE + 0x10000 + SSITDR, 16000);
    qtest_quit(qts);
}

/* The frames of channel 12 reach the audio backend in order. */
static void test_wav(void)
{
    g_autofree char *wav = NULL, *opts = NULL, *data = NULL;
    int fd = g_file_open_tmp("qy7-voice-XXXXXX.wav", &wav, NULL);
    unsigned i, frames, want = 1;
    const int16_t *pcm;
    QTestState *qts;
    gsize len;

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    opts = g_strdup_printf(",audiodev=snd0 -audiodev wav,id=snd0,path=%s",
                           wav);
    qts = start(opts);
    fill(qts, BLOCK, 1);
    send_block(qts, 12, SSI_A7_BASE + 0x10000 + SSITDR, BLOCK);
    qtest_clock_step(qts, 2000 * MS);
    g_assert(qtest_readl(qts, HPB_QY7_DINTSR) & (1u << 12));
    qtest_quit(qts);

    g_assert(g_file_get_contents(wav, &data, &len, NULL));
    g_assert_cmpuint(len, >, 44);
    pcm = (const int16_t *)(data + 44);
    frames = (len - 44) / 4;
    for (i = 0; i < frames; i++) {
        unsigned v = le16_to_cpu(pcm[i * 2]);

        if (!v) {
            continue;
        }
        g_assert_cmpuint(v, >=, want - 1);
        g_assert_cmpuint(v, <=, want);
        want = v + 1;
    }
    g_assert_cmpuint(want - 1, >=, BLOCK - 2);
    g_unlink(wav);
}

/* An 8 MiB NOR, erased but for word 0 and the PROD record. */
static char *make_flash(void)
{
    g_autofree uint8_t *img = g_malloc(8 * 1024 * 1024);
    char *path;
    int fd = g_file_open_tmp("qy7-nor-XXXXXX.bin", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    memset(img, 0xff, 8 * 1024 * 1024);
    /* Not erased at 0, so a machine that checks for a boot loader starts. */
    memset(img, 0, 4);
    memcpy(img + 0xa000, "PROD", 4);
    memcpy(img + 0xa040, "QY7200ND", 8);
    g_assert_cmpint(write(fd, img, 8 * 1024 * 1024), ==, 8 * 1024 * 1024);
    close(fd);
    return path;
}

int main(int argc, char **argv)
{
    int ret;

    g_test_init(&argc, &argv, NULL);
    flash_path = make_flash();
    qtest_add_func("/clarion-qy7-ssi/ssisr-idle", test_ssisr_idle);
    qtest_add_func("/clarion-qy7-ssi/reset-latch", test_reset_latch);
    qtest_add_func("/clarion-qy7-ssi/dqend", test_dqend);
    qtest_add_func("/clarion-qy7-ssi/two-sets", test_two_sets);
    qtest_add_func("/clarion-qy7-ssi/paced", test_paced);
    qtest_add_func("/clarion-qy7-ssi/rate-override", test_rate_override);
    qtest_add_func("/clarion-qy7-ssi/wav", test_wav);
    ret = g_test_run();
    g_unlink(flash_path);
    g_free(flash_path);
    return ret;
}
