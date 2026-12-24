/*
 * pad3pro_chg_type.c
 *
 * Lightweight zero-patch daemon for OnePlus Pad 3 Pro (SM8850) that maps
 * oplus_chg_v2 fast-charge status into OHOS Battery HDI's charger.type.path
 * (/data/service/el0/battery/charger_type) so BatteryService reports the
 * proper ChargeType enum and SceneBoard displays the fast-charging icon.
 *
 * OHOS::PowerMgr::ChargeType values:
 *   0 = NONE
 *   1 = WIRED_NORMAL
 *   2 = WIRED_QUICK
 *   3 = WIRED_SUPER_QUICK
 *
 * Supports "--oneshot" for immediate single-pass update/testing.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define BATTERY_DIR       "/data/service/el0/battery"
#define CHARGER_TYPE_FILE "/data/service/el0/battery/charger_type"

#define SYS_BATT_STATUS   "/sys/class/power_supply/battery/status"
#define SYS_BATT_CHGTYPE  "/sys/class/power_supply/battery/charge_type"
#define SYS_BATT_UEVENT   "/sys/class/power_supply/battery/uevent"
#define SYS_ADAPTER_POWER "/sys/class/oplus_chg/common/adapter_power"
#define SYS_FAST_CHG_TYPE "/sys/class/oplus_chg/usb/fast_chg_type"

#define SUPER_QUICK_MW    30000
#define QUICK_MW          15000
#define POLL_INTERVAL_SEC 1

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static int read_sysfs_str(const char *path, char *buf, size_t len)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    ssize_t n = read(fd, buf, len - 1);
    close(fd);
    if (n <= 0) {
        return -1;
    }
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) {
        buf[--n] = '\0';
    }
    return 0;
}

static int read_sysfs_int(const char *path, int default_val)
{
    char buf[32];
    if (read_sysfs_str(path, buf, sizeof(buf)) < 0) {
        return default_val;
    }
    char *end = NULL;
    long v = strtol(buf, &end, 10);
    if (end == buf) {
        return default_val;
    }
    return (int)v;
}

static int detect_charge_type(void)
{
    char status[32] = {0};
    if (read_sysfs_str(SYS_BATT_STATUS, status, sizeof(status)) < 0) {
        return 0;
    }
    if (strcmp(status, "Charging") != 0) {
        return 0;
    }

    int adapter_mw = read_sysfs_int(SYS_ADAPTER_POWER, 0);
    if (adapter_mw >= SUPER_QUICK_MW) {
        return 3; /* WIRED_SUPER_QUICK */
    }

    int fast_type = read_sysfs_int(SYS_FAST_CHG_TYPE, 0);
    char chg_type[32] = {0};
    (void)read_sysfs_str(SYS_BATT_CHGTYPE, chg_type, sizeof(chg_type));
    if (fast_type > 0 || adapter_mw >= QUICK_MW || strcmp(chg_type, "Fast") == 0) {
        return 2; /* WIRED_QUICK */
    }

    return 1; /* WIRED_NORMAL */
}

static void trigger_battery_uevent(void)
{
    int fd = open(SYS_BATT_UEVENT, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)write(fd, "change\n", 7);
        close(fd);
    }
}

static int write_charge_type(int type)
{
    (void)mkdir(BATTERY_DIR, 0755);

    char out[16];
    int len = snprintf(out, sizeof(out), "%d\n", type);
    if (len <= 0) {
        return -1;
    }

    /*
     * IMPORTANT: Must update CHARGER_TYPE_FILE IN-PLACE without rename()/unlink().
     * OHOS power_host (PowerSupplyProvider::ReadSysfsFile) caches an open fd in
     * nodeCacheFiles_ and reads future updates via pread(fd, ..., 0). Replacing the
     * file via rename() orphans power_host's cached fd on a deleted inode forever.
     */
    int fd = open(CHARGER_TYPE_FILE, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        return -1;
    }
    ssize_t w = pwrite(fd, out, (size_t)len, 0);
    if (w == len) {
        (void)ftruncate(fd, (off_t)len);
    }
    (void)fchmod(fd, 0644);
    close(fd);
    if (w != len) {
        return -1;
    }
    trigger_battery_uevent();
    return 0;
}

int main(int argc, char **argv)
{
    int oneshot = (argc > 1 && strcmp(argv[1], "--oneshot") == 0);

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    int last_type = -1;
    for (;;) {
        int cur_type = detect_charge_type();
        if (cur_type != last_type) {
            if (write_charge_type(cur_type) == 0) {
                last_type = cur_type;
            }
        }
        if (oneshot || g_stop) {
            break;
        }
        sleep(POLL_INTERVAL_SEC);
    }

    return 0;
}
