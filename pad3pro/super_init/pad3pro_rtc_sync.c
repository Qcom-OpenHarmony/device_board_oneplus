/*
 * pad3pro_rtc_sync.c
 *
 * Persistent hardware time daemon for Qualcomm SM8850 (PMK8850 rtc-pm8xxx).
 * Because Qualcomm PMIC RTC (/dev/rtc0) is read-only from Linux (RTC_SET_TIME
 * returns -ENODEV), this daemon maintains a persistent offset:
 *     wall_clock_ms = rtc0_epoch_ms + rtc_offset_ms
 *
 * - On startup: reads /dev/rtc0, loads rtc_offset_ms from
 *   /data/service/el1/public/time/rtc_offset_ms (falling back to Qualcomm
 *   /mnt/vendor/persist/time/ats_2 if present), and restores CLOCK_REALTIME.
 * - While running: checks every 10s whether CLOCK_REALTIME - rtc0_epoch has
 *   changed by >= 2s (e.g., user/TimeService/NTP set time) and atomically
 *   persists the updated offset.
 * - Supports "--oneshot" for immediate sync/save testing.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/rtc.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define OFFSET_DIR   "/data/service/el1/public/time"
#define OFFSET_FILE  "/data/service/el1/public/time/rtc_offset_ms"
#define OFFSET_TMP   "/data/service/el1/public/time/rtc_offset_ms.tmp"
#define PERSIST_ATS2 "/mnt/vendor/persist/time/ats_2"
#define MIN_VALID_EPOCH_MS 1700000000000LL /* 2023-11-14 */

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static int read_rtc_ms(int64_t *out_ms)
{
    int fd = open("/dev/rtc0", O_RDONLY);
    if (fd < 0) return -1;
    struct rtc_time rt;
    memset(&rt, 0, sizeof(rt));
    int ret = ioctl(fd, RTC_RD_TIME, &rt);
    close(fd);
    if (ret < 0) return -1;

    struct tm tm_val;
    memset(&tm_val, 0, sizeof(tm_val));
    tm_val.tm_sec  = rt.tm_sec;
    tm_val.tm_min  = rt.tm_min;
    tm_val.tm_hour = rt.tm_hour;
    tm_val.tm_mday = rt.tm_mday;
    tm_val.tm_mon  = rt.tm_mon;
    tm_val.tm_year = rt.tm_year;
    time_t sec = timegm(&tm_val);
    if (sec < 0) return -1;
    *out_ms = (int64_t)sec * 1000LL;
    return 0;
}

static int64_t read_wall_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static int load_offset_text(const char *path, int64_t *out_ms)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int64_t val = 0;
    int ok = (fscanf(f, "%" SCNd64, &val) == 1);
    fclose(f);
    if (!ok) return -1;
    *out_ms = val;
    return 0;
}

static int load_offset_ats2(const char *path, int64_t *out_ms)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int64_t val = 0;
    ssize_t n = read(fd, &val, sizeof(val));
    close(fd);
    if (n != (ssize_t)sizeof(val)) return -1;
    *out_ms = val;
    return 0;
}

static int save_offset_text(int64_t offset_ms)
{
    mkdir("/data/service", 0755);
    mkdir("/data/service/el1", 0755);
    mkdir("/data/service/el1/public", 0755);
    mkdir(OFFSET_DIR, 0755);

    int fd = open(OFFSET_TMP, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    char buf[64];
    int len = snprintf(buf, sizeof(buf), "%" PRId64 "\n", offset_ms);
    if (len <= 0 || write(fd, buf, (size_t)len) != len) {
        close(fd);
        unlink(OFFSET_TMP);
        return -1;
    }
    fsync(fd);
    close(fd);
    if (rename(OFFSET_TMP, OFFSET_FILE) < 0) {
        unlink(OFFSET_TMP);
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    int oneshot = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--oneshot") == 0) oneshot = 1;
    }

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    int64_t rtc_ms = 0;
    if (read_rtc_ms(&rtc_ms) < 0) {
        fprintf(stderr, "[rtc_sync] failed to read /dev/rtc0: %s\n", strerror(errno));
        return 1;
    }

    int64_t wall_ms = read_wall_ms();
    int64_t saved_offset = 0;
    int have_saved = 0;

    if (load_offset_text(OFFSET_FILE, &saved_offset) == 0) {
        have_saved = 1;
    } else if (load_offset_ats2(PERSIST_ATS2, &saved_offset) == 0) {
        have_saved = 1;
        printf("[rtc_sync] seeded offset from %s: %" PRId64 " ms\n", PERSIST_ATS2, saved_offset);
    }

    if (wall_ms >= MIN_VALID_EPOCH_MS) {
        /* System clock already set to valid time: persist current offset */
        int64_t cur_offset = wall_ms - rtc_ms;
        if (!have_saved || llabs(cur_offset - saved_offset) >= 2000LL) {
            if (save_offset_text(cur_offset) == 0) {
                saved_offset = cur_offset;
                have_saved = 1;
                printf("[rtc_sync] saved wall-clock offset %" PRId64 " ms (rtc=%" PRId64 " ms)\n",
                       cur_offset, rtc_ms);
            }
        }
    } else if (have_saved) {
        /* Early boot (1970): restore wall clock from rtc0 + saved_offset */
        int64_t target_ms = rtc_ms + saved_offset;
        if (target_ms >= MIN_VALID_EPOCH_MS) {
            struct timespec ts;
            ts.tv_sec = (time_t)(target_ms / 1000LL);
            ts.tv_nsec = (long)((target_ms % 1000LL) * 1000000LL);
            if (clock_settime(CLOCK_REALTIME, &ts) == 0) {
                printf("[rtc_sync] restored CLOCK_REALTIME to %" PRId64 " ms (rtc=%" PRId64
                       " + offset=%" PRId64 ")\n", target_ms, rtc_ms, saved_offset);
            } else {
                fprintf(stderr, "[rtc_sync] clock_settime failed: %s\n", strerror(errno));
            }
        }
    }

    if (oneshot) return 0;

    while (!g_stop) {
        sleep(10);
        if (g_stop) break;
        if (read_rtc_ms(&rtc_ms) < 0) continue;
        wall_ms = read_wall_ms();
        if (wall_ms < MIN_VALID_EPOCH_MS) continue;
        int64_t cur_offset = wall_ms - rtc_ms;
        if (!have_saved || llabs(cur_offset - saved_offset) >= 2000LL) {
            if (save_offset_text(cur_offset) == 0) {
                saved_offset = cur_offset;
                have_saved = 1;
            }
        }
    }
    return 0;
}
