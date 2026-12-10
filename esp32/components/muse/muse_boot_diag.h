#pragma once

/* Fridge boot forensics (stage 3.20; completed 3.22 per the full
 * inventory in the project ROADMAP) for the power-loss hang
 * (device-log: five occurrences — a running boot loses power, the
 * POWERON boot that follows hangs before its first frame).
 *
 * Everything is NVS-backed at the moment it happens; nothing the
 * next boot needs lives only in RAM (the 3.20 RAM-only reset reason
 * and the lost boot-#1 snapshot of 2026-12-08 are the counterexamples
 * this design answers). muse_boot_diag_early() runs near the top of
 * muse_app_run: it snapshots the ended boot's records, pushes them
 * into a 4-deep NVS history ring, resets the current-boot records,
 * and records this boot's start environment (PMIC latches and state,
 * I2C bus levels, panel BUSY, RTC registers). device.health reports
 * the previous boot (prev_*), the ring (boot_history) and this
 * boot's environment (boot_env). Behaviour is unchanged except one
 * item: if SDA is found held low at early(), a driver-level recovery
 * read is attempted and the outcome recorded. On non-fridge builds
 * every entry point is a no-op.
 *
 * Stage 3.23 adds the wait-point trail (MUSE_BOOT_WAIT_*, reported
 * as prev_wait_code) and folds the board init's pre-driver bit-banged
 * bus recovery (board_waveshare_s3_epaper_397.c, run before the I2C
 * driver exists) into the same bus byte the driver-level attempt
 * used: bit2 = a recovery was attempted, bit3 = SDA is high again.
 *
 * Stage 3.25 adds the TG28 power forensics: REG20 (PWRON status —
 * this boot's power-on source), REG21 (PWROFF status — power-off
 * sources latched since the PMIC's last full POR) and REG22-REG27
 * (power-off enables / configuration) are read in early() through
 * the same board I2C channel as the 3.22 bytes and stored with the
 * boot record (pmic_pwron / pmic_pwroff / pmic_cfg). Read-only: no
 * PMIC register is ever written. The same build counts every
 * executed full-frame refresh by issuing path and pause state
 * (muse_boot_diag_note_full_refresh), persisted in this namespace. */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Boot stages recorded in NVS as the boot progresses (monotonic). */
#define MUSE_BOOT_STAGE_STARTED       0  /* muse_app_run entered, trail reset */
#define MUSE_BOOT_STAGE_UI_UP         1  /* muse_ui_start() returned */
#define MUSE_BOOT_STAGE_WIFI_UP       2  /* muse_wifi_apply() returned */
#define MUSE_BOOT_STAGE_SESSION_UP    3  /* pull task first saw the session up */
#define MUSE_BOOT_STAGE_FETCH_STARTED 4  /* a VM fetch was entered */
#define MUSE_BOOT_STAGE_MANIFEST      5  /* view manifest fetched + parsed */
#define MUSE_BOOT_STAGE_FRAME_FETCHED 6  /* a frame fetch completed ok */
#define MUSE_BOOT_STAGE_PRESENTING    7  /* present_image() entered */
#define MUSE_BOOT_STAGE_PRESENTED     8  /* first frame on the panel */

/* Wait points between wifi_up and the first frame (stage 3.23):
 * finer-grained than the stage trail, aimed at the one unbounded
 * wait that froze the UI in the hang (prev_ui_alive_s = 0 while
 * every I2C transaction carries a 100 ms timeout — the block must
 * be an upper-layer wait: a mutex, a queue, an event group). Also
 * monotonic, also NVS-backed at the moment it happens (never RTC
 * RAM: the event chain is power cut -> POWERON boot -> long-press
 * power cut, and RTC RAM survives none of it). */
#define MUSE_BOOT_WAIT_NONE            0  /* no wait point reached */
#define MUSE_BOOT_WAIT_FETCH_RETURNED  1  /* a frame fetch completed (fridge_pull_done) */
#define MUSE_BOOT_WAIT_PRESENT_LOCK    2  /* present_image waiting on s_image_mutex */
#define MUSE_BOOT_WAIT_PRESENT_HELD    3  /* s_image_mutex held, presenting */
#define MUSE_BOOT_WAIT_STRIP_APPLIED   4  /* first sidebar band applied */

/* One boot's forensic summary. The history ring stores the last
 * four; the same shape carries the previous boot's snapshot and the
 * current boot's start environment. 0xFF / 0xFFFFFFFF mark "no
 * record" for byte / word fields. */
typedef struct {
    int16_t rr;            /* that boot's esp_reset_reason(), -1 none */
    uint8_t stage;         /* last MUSE_BOOT_STAGE_* reached */
    uint8_t wait;          /* last MUSE_BOOT_WAIT_* reached (3.23) */
    uint8_t pmic_s1;       /* AXP STATUS1 (bit5 = VBUS good) */
    uint8_t pmic_s2;       /* AXP STATUS2 (bits7:5 = charge state) */
    uint8_t pmic_irq[3];   /* AXP IRQ status regs 0x48-0x4A, raw */
    uint8_t pmic_pwron;    /* TG28 REG20 PWRON status (3.25) */
    uint8_t pmic_pwroff;   /* TG28 REG21 PWROFF status, latched since POR (3.25) */
    uint8_t pmic_cfg[6];   /* TG28 REG22-REG27 power-off config, raw (3.25) */
    uint16_t pmic_mv;      /* battery mV at early() */
    uint8_t pmic_soc;      /* battery percent at early() */
    uint8_t bus;           /* bit0 SDA level, bit1 SCL level,
                              bit2 recovery attempted, bit3 SDA back high */
    uint8_t busy;          /* panel BUSY pin level at early() */
    uint8_t rtc[7];        /* PCF85063 regs 0x00-0x06, raw */
    uint8_t shtc3;         /* first SHTC3 read: 0 unknown, 1 ok, 2 fail */
    uint32_t ui_s;         /* UI task last heartbeat (uptime seconds) */
    uint32_t pull_s;       /* pull task last heartbeat (uptime seconds) */
    uint32_t pull_start_s; /* when fridge_pull_start() ran */
    uint32_t fetch_begin_s;/* when the most recent fetch began */
    uint32_t wall;         /* wall epoch of the last UI heartbeat */
    uint32_t free_last;    /* internal heap free at the last UI heartbeat */
    uint32_t free_min;     /* internal heap minimum over that boot */
    char fail[20];         /* last pull failure code, "" if none */
    char p_last[20];       /* last pull outcome: "ok" or a failure code */
} muse_boot_rec_t;

void muse_boot_diag_early(void);
void muse_boot_diag_stage(uint8_t stage);
/* Advance the wait-point trail (MUSE_BOOT_WAIT_*); monotonic,
 * written to NVS immediately — the hang this hunts leaves no later
 * chance to flush. */
void muse_boot_diag_wait(uint8_t code);
/* Record the current boot's latest pull failure (short code string,
 * e.g. "manifest_transport", "out_of_memory"); also becomes the
 * last pull outcome. The next boot reports it as prev_pull_fail. */
void muse_boot_diag_fail(const char *code);
/* Record a pull outcome that is not a failure (pass "ok"). */
void muse_boot_diag_pull_result(const char *code);
/* UI-task heartbeat: call once per UI loop iteration; throttled
 * internally to one NVS write per 15 s. The write carries uptime,
 * wall time, and internal-heap current/minimum. */
void muse_boot_diag_ui_beat(void);
/* Pull-task heartbeat: call once per pull loop pass; same throttle. */
void muse_boot_diag_pull_beat(void);
/* fridge_pull_start() ran (uptime is recorded). */
void muse_boot_diag_pull_started(void);
/* A VM fetch was entered: stamps the fetch-begin time and advances
 * the stage trail to FETCH_STARTED. */
void muse_boot_diag_fetch_begin(void);
/* The strip task's first SHTC3 read outcome. */
void muse_boot_diag_note_shtc3(bool ok);
/* A full-frame refresh was executed (stage 3.25): strip = the
 * sidebar path issued it (vs the frame present path); paused = the
 * UI was paused (napping) at execution. Written to NVS at once —
 * full refreshes are rare. */
void muse_boot_diag_note_full_refresh(bool strip, bool paused);
/* The persisted full-refresh counters, frame/strip × awake/paused. */
void muse_boot_diag_full_refresh_counts(uint32_t *frame_awake,
                                        uint32_t *frame_paused,
                                        uint32_t *strip_awake,
                                        uint32_t *strip_paused);

/* The previous boot's esp_reset_reason(); -1 when no earlier boot
 * left a record. */
int muse_boot_diag_prev_reset_reason(void);
/* Last stage the previous boot reached (MUSE_BOOT_STAGE_*), or -1. */
int muse_boot_diag_prev_stage(void);
/* Last wait point the previous boot reached (MUSE_BOOT_WAIT_*). */
int muse_boot_diag_prev_wait(void);
/* The previous boot's last pull failure code, or NULL when none. */
const char *muse_boot_diag_prev_fail(void);
/* The previous boot's full snapshot (valid after early()). */
const muse_boot_rec_t *muse_boot_diag_prev(void);
/* This boot's start environment, as recorded by early(). */
const muse_boot_rec_t *muse_boot_diag_env(void);
/* History ring: index 0 is the most recently ended boot. Returns
 * NULL past the number of recorded boots (at most 4). */
const muse_boot_rec_t *muse_boot_diag_history(int idx);

#ifdef __cplusplus
}
#endif
