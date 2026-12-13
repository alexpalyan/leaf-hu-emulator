#ifndef HW_MISC_CLARION_BOARDS_H
#define HW_MISC_CLARION_BOARDS_H

/*
 * Shared, QEMU-independent unit series table. The series comes from the unit
 * model in the PROD block; each machine picks its board from the firmware.
 */
#define CLARION_PROD_MODEL_OFF 0x40
#define CLARION_PROD_MODEL_LEN 8
/* QY7221NL: 16-byte SD card lock password stored in PROD at +0x100. */
#define CLARION_PROD_CARD_PWD_OFF 0x100
#define CLARION_PROD_CARD_PWD_LEN 16

/* Keep launcher labels in sync with the machine defaults. */
#define CLARION_QY7_DEFAULT_DIPSW 7
#define CLARION_QY8_DEFAULT_DIPSW 5

/* Exit status for a guest power cycle; the launcher restarts QEMU on it. */
#define CLARION_POWER_CYCLE_EXIT_CODE 0xc7

static const unsigned long long clarion_prod_offsets[] = { 0x40000, 0xa000 };

typedef struct ClarionSeries {
    const char *prefix;         /* unit model prefix */
    const char *target;
    const char *machine;
    int has_sd;
    /*
     * Default -icount argument, or NULL. The QY7 kernel reprograms its tick
     * timer with a correction computed a few hundred instructions earlier;
     * with host-clock virtual time that gap is unbounded and the guest can
     * sleep forever, so its virtual time follows instructions.
     *
     * With sleep=on, QY7's WinCE idle path arms TMU0 as a one-shot. Measured
     * on QY7221NL, late host wakeups (p90 34 ms, max 157 ms) are not reflected
     * in the guest clock, which falls behind virtual time by about half.
     * PROVEN: the wakeup lateness and clock difference were measured.
     * INFERENCE: WinCE's idle accounting omits elapsed time after the TMU0
     * deadline. The sleep=off default keeps the guest clock aligned with
     * virtual time.
     */
    const char *icount;
    /* NOR offset of the kernel build string (QY7: NK1, QY8: NK2). */
    unsigned long long build_off;
    int default_dipsw;
} ClarionSeries;

static const ClarionSeries clarion_series[] = {
    { "QY7", "sh4", "clarion-qy7", 1, "shift=2,sleep=off", 0x40020,
      CLARION_QY7_DEFAULT_DIPSW },
    { "QY8", "arm", "clarion-qy8", 1, NULL, 0xac0016,
      CLARION_QY8_DEFAULT_DIPSW },
};

static inline const ClarionSeries *clarion_series_find(const char *model)
{
    for (size_t i = 0; i < sizeof(clarion_series) / sizeof(*clarion_series);
         i++) {
        if (!strncmp(model, clarion_series[i].prefix,
                     strlen(clarion_series[i].prefix))) {
            return &clarion_series[i];
        }
    }
    return NULL;
}

#endif
