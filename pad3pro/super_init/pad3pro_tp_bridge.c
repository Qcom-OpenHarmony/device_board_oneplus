/*
 * pad3pro_tp_bridge - OpenHarmony touchscreen bridge for OnePlus Pad 3 Pro (NT36536)
 *
 * The stock OnePlus NT36536 touchpanel driver (oplus_bsp_tp_nt36536_noflash):
 *   1. Registers ABS_MT_WIDTH_MAJOR and ABS_MT_PRESSURE with min=0, max=0,
 *      which causes OHOS libinput (evdev_check_min_max) to reject the device.
 *   2. Reports portrait coordinates (X: 0..23999, Y: 0..33919) while the
 *      XN251 display scans out native landscape (3392x2400).
 *      Stock Android sets persist.sys.recovery.input.rotation=ORIENTATION_270.
 *
 * This lightweight daemon grabs the raw "touchpanel" evdev node and exposes a
 * clean landscape uinput touchscreen ("pad3pro_touch") with valid ABS ranges
 * and 270-degree CW coordinate rotation (x' = y, y' = max_x - x).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

static volatile sig_atomic_t g_running = 1;

static void handle_sig(int sig)
{
    (void)sig;
    g_running = 0;
}

static int find_touchpanel_evdev(char *out_path, size_t out_len)
{
    DIR *dir = opendir("/dev/input");
    if (!dir)
        return -1;

    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (strncmp(de->d_name, "event", 5) != 0)
            continue;
        char path[128];
        snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
        int fd = open(path, O_RDONLY);
        if (fd < 0)
            continue;
        char name[128] = {0};
        if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) >= 0) {
            if (strcmp(name, "touchpanel") == 0) {
                close(fd);
                closedir(dir);
                snprintf(out_path, out_len, "%s", path);
                return 0;
            }
        }
        close(fd);
    }
    closedir(dir);
    return -1;
}

static void setup_abs(int ufd, int code, int min_v, int max_v, int res)
{
    struct uinput_abs_setup abs;
    memset(&abs, 0, sizeof(abs));
    abs.code = code;
    abs.absinfo.minimum = min_v;
    abs.absinfo.maximum = max_v;
    abs.absinfo.resolution = res;
    ioctl(ufd, UI_SET_ABSBIT, code);
    ioctl(ufd, UI_ABS_SETUP, &abs);
}

static int create_uinput_touch(int out_max_x, int out_max_y)
{
    int ufd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (ufd < 0) {
        perror("open /dev/uinput");
        return -1;
    }

    ioctl(ufd, UI_SET_EVBIT, EV_SYN);
    ioctl(ufd, UI_SET_EVBIT, EV_KEY);
    ioctl(ufd, UI_SET_EVBIT, EV_ABS);
    ioctl(ufd, UI_SET_KEYBIT, BTN_TOUCH);
    ioctl(ufd, UI_SET_PROPBIT, INPUT_PROP_DIRECT);

    setup_abs(ufd, ABS_MT_SLOT, 0, 9, 0);
    setup_abs(ufd, ABS_MT_TRACKING_ID, 0, 65535, 0);
    setup_abs(ufd, ABS_MT_POSITION_X, 0, out_max_x, 1);
    setup_abs(ufd, ABS_MT_POSITION_Y, 0, out_max_y, 1);
    setup_abs(ufd, ABS_MT_TOUCH_MAJOR, 0, 255, 0);
    setup_abs(ufd, ABS_MT_WIDTH_MAJOR, 0, 255, 0);
    setup_abs(ufd, ABS_MT_PRESSURE, 0, 255, 0);

    struct uinput_setup usetup;
    memset(&usetup, 0, sizeof(usetup));
    snprintf(usetup.name, UINPUT_MAX_NAME_SIZE, "pad3pro_touch");
    usetup.id.bustype = BUS_VIRTUAL;
    usetup.id.vendor = 0x22d9;
    usetup.id.product = 0x3653;
    usetup.id.version = 1;

    if (ioctl(ufd, UI_DEV_SETUP, &usetup) < 0) {
        perror("UI_DEV_SETUP");
        close(ufd);
        return -1;
    }
    if (ioctl(ufd, UI_DEV_CREATE) < 0) {
        perror("UI_DEV_CREATE");
        close(ufd);
        return -1;
    }
    return ufd;
}

static inline int clamp_i(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

int main(int argc, char **argv)
{
    int rotation = 270;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-r") == 0 && i + 1 < argc) {
            rotation = atoi(argv[++i]);
        }
    }

    signal(SIGINT, handle_sig);
    signal(SIGTERM, handle_sig);

    char ev_path[128] = {0};
    for (int tries = 0; tries < 150 && g_running; tries++) {
        if (find_touchpanel_evdev(ev_path, sizeof(ev_path)) == 0)
            break;
        usleep(200000);
    }
    if (ev_path[0] == '\0') {
        fprintf(stderr, "pad3pro_tp_bridge: touchpanel device not found\n");
        return 1;
    }

    int fd = open(ev_path, O_RDONLY);
    if (fd < 0) {
        perror("open touchpanel");
        return 1;
    }

    struct input_absinfo abs_x = {0}, abs_y = {0};
    ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &abs_x);
    ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &abs_y);
    int raw_max_x = abs_x.maximum > 0 ? abs_x.maximum : 23999;
    int raw_max_y = abs_y.maximum > 0 ? abs_y.maximum : 33919;

    int out_max_x = (rotation == 90 || rotation == 270) ? raw_max_y : raw_max_x;
    int out_max_y = (rotation == 90 || rotation == 270) ? raw_max_x : raw_max_y;

    if (ioctl(fd, EVIOCGRAB, 1) < 0) {
        perror("EVIOCGRAB");
    }

    int ufd = create_uinput_touch(out_max_x, out_max_y);
    if (ufd < 0) {
        ioctl(fd, EVIOCGRAB, 0);
        close(fd);
        return 1;
    }

    fprintf(stderr, "pad3pro_tp_bridge: bridging %s (%dx%d) -> pad3pro_touch (%dx%d) rot=%d\n",
            ev_path, raw_max_x + 1, raw_max_y + 1, out_max_x + 1, out_max_y + 1, rotation);

    struct input_event evs[64];
    while (g_running) {
        ssize_t n = read(fd, evs, sizeof(evs));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        size_t count = (size_t)n / sizeof(struct input_event);
        for (size_t i = 0; i < count; i++) {
            struct input_event out = evs[i];
            if (out.type == EV_ABS) {
                if (out.code == ABS_MT_POSITION_X) {
                    int v = clamp_i(out.value, 0, raw_max_x);
                    if (rotation == 270) {
                        out.code = ABS_MT_POSITION_Y;
                        out.value = raw_max_x - v;
                    } else if (rotation == 90) {
                        out.code = ABS_MT_POSITION_Y;
                        out.value = v;
                    } else if (rotation == 180) {
                        out.value = raw_max_x - v;
                    }
                } else if (out.code == ABS_MT_POSITION_Y) {
                    int v = clamp_i(out.value, 0, raw_max_y);
                    if (rotation == 270) {
                        out.code = ABS_MT_POSITION_X;
                        out.value = v;
                    } else if (rotation == 90) {
                        out.code = ABS_MT_POSITION_X;
                        out.value = raw_max_y - v;
                    } else if (rotation == 180) {
                        out.value = raw_max_y - v;
                    }
                } else if (out.code == ABS_MT_TOUCH_MAJOR ||
                           out.code == ABS_MT_WIDTH_MAJOR ||
                           out.code == ABS_MT_PRESSURE) {
                    out.value = clamp_i(out.value, 0, 255);
                } else if (out.code != ABS_MT_SLOT &&
                           out.code != ABS_MT_TRACKING_ID) {
                    continue;
                }
            } else if (out.type == EV_KEY) {
                if (out.code != BTN_TOUCH)
                    continue;
            } else if (out.type != EV_SYN) {
                continue;
            }
            (void)write(ufd, &out, sizeof(out));
        }
    }

    ioctl(ufd, UI_DEV_DESTROY);
    close(ufd);
    ioctl(fd, EVIOCGRAB, 0);
    close(fd);
    return 0;
}
