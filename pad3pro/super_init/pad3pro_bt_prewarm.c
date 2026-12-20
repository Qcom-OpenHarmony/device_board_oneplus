/*
 * pad3pro_bt_prewarm.c — One-shot boot prewarmer for WCN786x (Brahma) BT 6.0
 * on OnePlus Pad 3 Pro (SM8850). Downloads brhbtfw20.tlv + brhbtnv20.bin over
 * /dev/ttyHS0 in the background during boot so OH7 Settings BT toggle is instant.
 */
#include <asm/termbits.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define BT_CMD_PWR_CTRL  0xbfad
#define GENI_TIOCPMGET   0x54ED
#define GENI_TIOCPMPUT   0x54EE
#define MAX_TLV_SEG      243

static const uint8_t g_bdaddr[6] = { 0x35, 0xd4, 0x74, 0x4c, 0x1a, 0x02 };

static int set_baud(int fd, unsigned int baud)
{
    struct termios2 tio;
    if (ioctl(fd, TCGETS2, &tio) < 0) return -1;
    tio.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON | IXOFF | IXANY);
    tio.c_oflag &= ~OPOST;
    tio.c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    tio.c_cflag &= ~(CSIZE | PARENB | CSTOPB | CBAUD);
    tio.c_cflag |= (CS8 | CLOCAL | CREAD | BOTHER | CRTSCTS);
    tio.c_ispeed = baud;
    tio.c_ospeed = baud;
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;
    return ioctl(fd, TCSETS2, &tio);
}

static int write_exact(int fd, const uint8_t *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = write(fd, buf + sent, len - sent);
        if (w < 0) {
            if (errno == EAGAIN || errno == EINTR) { usleep(1000); continue; }
            return -1;
        }
        sent += (size_t)w;
    }
    return 0;
}

static int read_exact(int fd, uint8_t *buf, size_t len, int timeout_ms)
{
    size_t got = 0;
    while (got < len) {
        struct pollfd pfd = { fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr <= 0) return -1;
        ssize_t r = read(fd, buf + got, len - got);
        if (r <= 0) {
            if (errno == EAGAIN || errno == EINTR) continue;
            return -1;
        }
        got += (size_t)r;
    }
    return 0;
}

static int read_h4_evt(int fd, uint8_t *out, size_t max_len, int timeout_ms)
{
    uint8_t b = 0;
    for (int i = 0; i < 64; i++) {
        if (read_exact(fd, &b, 1, timeout_ms) < 0) return -1;
        if (b == 0x04) break;
    }
    if (b != 0x04) return -1;
    out[0] = 0x04;
    if (read_exact(fd, out + 1, 2, timeout_ms) < 0) return -1;
    uint8_t plen = out[2];
    if ((size_t)plen + 3 > max_len) return -1;
    if (plen > 0 && read_exact(fd, out + 3, plen, timeout_ms) < 0) return -1;
    return 3 + plen;
}

static int download_tlv(int fd, const char *path, bool is_nvm)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz <= 0) { fclose(fp); return -1; }

    uint8_t *data = (uint8_t *)malloc((size_t)sz);
    if (!data) { fclose(fp); return -1; }
    if (fread(data, 1, (size_t)sz, fp) != (size_t)sz) {
        free(data); fclose(fp); return -1;
    }
    fclose(fp);

    uint8_t dnld_mode = 0;
    if (!is_nvm && sz >= 32) {
        dnld_mode = data[4 + 10];
    } else if (is_nvm && sz >= 8) {
        uint32_t tl = data[0] | (data[1] << 8) | (data[2] << 16) | (data[3] << 24);
        uint8_t type = tl & 0xff;
        uint32_t length = tl >> 8;
        uint8_t *p = data + 4;
        if (type == 4 && sz >= 8) {
            tl = p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24);
            type = tl & 0xff;
            length = tl >> 8;
            p += 4;
        }
        if (type == 2) {
            uint32_t idx = 0;
            while (idx + 12 <= length) {
                uint16_t tag_id = p[idx] | (p[idx + 1] << 8);
                uint16_t tag_len = p[idx + 2] | (p[idx + 3] << 8);
                uint8_t *td = p + idx + 12;
                if (idx + 12 + tag_len > length) break;
                if (tag_id == 17 && tag_len >= 3) {
                    td[0] &= ~0x80; /* Disable IBS */
                    td[1] = 0x00;   /* 115200 bps */
                } else if (tag_id == 27 && tag_len >= 1) {
                    td[0] &= ~0x01; /* Disable deep sleep */
                } else if (tag_id == 2 && tag_len == 6) {
                    memcpy(td, g_bdaddr, 6);
                }
                idx += 12 + tag_len;
            }
        }
    }

    uint8_t pkt[6 + MAX_TLV_SEG];
    uint8_t evt[260];
    size_t off = 0;
    while (off < (size_t)sz) {
        size_t rem = (size_t)sz - off;
        size_t seg = rem > MAX_TLV_SEG ? MAX_TLV_SEG : rem;
        bool is_last = (off + seg >= (size_t)sz);

        pkt[0] = 0x01; pkt[1] = 0x00; pkt[2] = 0xFC;
        pkt[3] = (uint8_t)(seg + 2);
        pkt[4] = 0x1E; pkt[5] = (uint8_t)seg;
        memcpy(pkt + 6, data + off, seg);

        if (write_exact(fd, pkt, 6 + seg) < 0) { free(data); return -1; }
        if (is_last || dnld_mode == 0) {
            ioctl(fd, TCSBRK, 1);
            if (read_h4_evt(fd, evt, sizeof(evt), 5000) < 0) {
                free(data); return -1;
            }
        }
        off += seg;
    }
    free(data);
    return 0;
}

int main(void)
{
    for (int i = 0; i < 40; i++) {
        if (access("/dev/btpower", R_OK | W_OK) == 0 &&
            access("/dev/ttyHS0", R_OK | W_OK) == 0 &&
            access("/vendor/bt_firmware/image/brhbtfw20.tlv", R_OK) == 0) {
            break;
        }
        usleep(250000);
    }

    int pfd = open("/dev/btpower", O_RDWR);
    if (pfd < 0) return 1;
    int ufd = open("/dev/ttyHS0", O_RDWR | O_NOCTTY);
    if (ufd < 0) { close(pfd); return 1; }

    ioctl(pfd, BT_CMD_PWR_CTRL, 0);
    usleep(60000);
    ioctl(pfd, BT_CMD_PWR_CTRL, 1);
    usleep(160000);

    ioctl(ufd, GENI_TIOCPMGET);
    set_baud(ufd, 115200);
    ioctl(ufd, TCFLSH, TCIOFLUSH);

    uint8_t evt[260];
    const uint8_t ver_cmd[] = { 0x01, 0x00, 0xFC, 0x01, 0x19 };
    const uint8_t cfg_cmd[] = { 0x01, 0x00, 0xFC, 0x05, 0x28, 0x01, 0x00, 0x00, 0x00 };
    const uint8_t rst_cmd[] = { 0x01, 0x03, 0x0C, 0x00 };

    int ok = 0;
    if (write_exact(ufd, ver_cmd, sizeof(ver_cmd)) == 0 &&
        read_h4_evt(ufd, evt, sizeof(evt), 1500) > 0 &&
        write_exact(ufd, cfg_cmd, sizeof(cfg_cmd)) == 0 &&
        read_h4_evt(ufd, evt, sizeof(evt), 1500) > 0 &&
        download_tlv(ufd, "/vendor/bt_firmware/image/brhbtfw20.tlv", false) == 0 &&
        download_tlv(ufd, "/vendor/bt_firmware/image/brhbtnv20.bin", true) == 0) {
        usleep(180000);
        ioctl(ufd, TCFLSH, TCIOFLUSH);
        if (write_exact(ufd, rst_cmd, sizeof(rst_cmd)) == 0) {
            for (int i = 0; i < 4; i++) {
                int n = read_h4_evt(ufd, evt, sizeof(evt), 1500);
                if (n >= 7 && evt[1] == 0x0E && evt[4] == 0x03 && evt[5] == 0x0C && evt[6] == 0x00) {
                    ok = 1;
                    break;
                }
            }
        }
    }

    ioctl(ufd, TCFLSH, TCIOFLUSH);
    ioctl(ufd, GENI_TIOCPMPUT);
    close(ufd);
    close(pfd);
    printf("[bt_prewarm] Brahma 2.0 prewarm %s\n", ok ? "OK" : "FAILED");
    return ok ? 0 : 1;
}
