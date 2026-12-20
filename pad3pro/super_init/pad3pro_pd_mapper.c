/*
 * pad3pro_pd_mapper.c — Minimal open-source Qualcomm QMI SERVREG_LOC (0x40)
 * Protection Domain Mapper + QMI DMS (0x02) MAC Address daemon for SM8850
 * (OnePlus Pad 3 Pro).
 */
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif
#define QRTR_PORT_CTRL       0xfffffffeu
#define QRTR_TYPE_NEW_SERVER 4

struct sockaddr_qrtr { unsigned short sq_family; uint32_t sq_node; uint32_t sq_port; };
struct qrtr_ctrl_pkt {
    uint32_t cmd;
    struct { uint32_t service, instance, node, port; } server;
};

struct pd_entry {
    const char *service;
    const char *domain;
    uint32_t instance_id;
};

static const struct pd_entry g_pds[] = {
    { "tms/servreg", "msm/adsp/root_pd",   74 },
    { "tms/servreg", "msm/adsp/sensor_pd", 74 },
    { "tms/servreg", "msm/adsp/audio_pd",  74 },
    { "tms/servreg", "msm/adsp/ois_pd",    74 },
    { "avs/audio",   "msm/adsp/audio_pd",  74 },
    { "tms/servreg", "msm/cdsp/root_pd",   92 },
};

/* Deterministic locally-administered MACs derived from Pad 3 Pro device identity */
static const uint8_t g_wlan_mac[6] = { 0x02, 0x1a, 0x4c, 0x74, 0xd4, 0x34 };
static const uint8_t g_bt_mac[6]   = { 0x02, 0x1a, 0x4c, 0x74, 0xd4, 0x35 };

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

static void handle_servreg_qmi(int fd, const struct sockaddr_qrtr *src, const uint8_t *buf, size_t len)
{
    if (len < 7 || buf[0] != 0x00) return; /* REQ only */
    uint16_t txn = buf[1] | (buf[2] << 8);
    uint16_t mid = buf[3] | (buf[4] << 8);

    uint8_t resp[1024];
    size_t p = 7;

    /* TLV 0x02: qmi_response_type_v01 = SUCCESS */
    resp[p++] = 0x02; resp[p++] = 0x04; resp[p++] = 0x00;
    resp[p++] = 0x00; resp[p++] = 0x00; resp[p++] = 0x00; resp[p++] = 0x00;

    if (mid == 0x0021) { /* GET_DOMAIN_LIST_REQ */
        char svc[128] = {0};
        uint32_t offset = 0;
        size_t off = 7;
        while (off + 3 <= len) {
            uint8_t t = buf[off];
            uint16_t l = buf[off+1] | (buf[off+2] << 8);
            off += 3;
            if (off + l > len) break;
            if (t == 0x01 && l < sizeof(svc)) {
                memcpy(svc, buf + off, l);
                svc[l] = '\0';
            } else if (t == 0x10 && l >= 4) {
                memcpy(&offset, buf + off, 4);
            }
            off += l;
        }

        uint16_t total = 0;
        uint8_t list_buf[512];
        size_t lp = 1; /* byte 0 = count */
        uint8_t cnt = 0;
        for (size_t i = 0; i < sizeof(g_pds)/sizeof(g_pds[0]); i++) {
            if (strcmp(g_pds[i].service, svc) == 0) {
                if (total >= offset && cnt < 16) {
                    size_t nlen = strlen(g_pds[i].domain);
                    list_buf[lp++] = (uint8_t)nlen;
                    memcpy(list_buf + lp, g_pds[i].domain, nlen);
                    lp += nlen;
                    memcpy(list_buf + lp, &g_pds[i].instance_id, 4);
                    lp += 4;
                    list_buf[lp++] = 0; /* service_data_valid */
                    uint32_t zero = 0;
                    memcpy(list_buf + lp, &zero, 4);
                    lp += 4;
                    cnt++;
                }
                total++;
            }
        }
        list_buf[0] = cnt;

        /* TLV 0x10: total_domains (u16) */
        resp[p++] = 0x10; resp[p++] = 0x02; resp[p++] = 0x00;
        resp[p++] = total & 0xff; resp[p++] = total >> 8;
        /* TLV 0x11: db_rev_count (u16) = 1 */
        resp[p++] = 0x11; resp[p++] = 0x02; resp[p++] = 0x00;
        resp[p++] = 0x01; resp[p++] = 0x00;
        /* TLV 0x12: domain_list */
        if (cnt > 0) {
            uint16_t tlen = (uint16_t)lp;
            resp[p++] = 0x12; resp[p++] = tlen & 0xff; resp[p++] = tlen >> 8;
            memcpy(resp + p, list_buf, lp);
            p += lp;
        }
        printf("[pd_mapper] GET_DOMAIN_LIST '%s' from %u:%u -> %u/%u domains\n",
               svc, src->sq_node, src->sq_port, cnt, total);
        fflush(stdout);
    } else {
        printf("[pd_mapper] SERVREG QMI mid=0x%04x from %u:%u -> OK\n", mid, src->sq_node, src->sq_port);
        fflush(stdout);
    }

    uint16_t tlv_len = (uint16_t)(p - 7);
    resp[0] = 0x02; /* RESP */
    resp[1] = txn & 0xff; resp[2] = txn >> 8;
    resp[3] = mid & 0xff; resp[4] = mid >> 8;
    resp[5] = tlv_len & 0xff; resp[6] = tlv_len >> 8;
    sendto(fd, resp, p, 0, (const struct sockaddr *)src, sizeof(*src));
}

static void handle_dms_qmi(int fd, const struct sockaddr_qrtr *src, const uint8_t *buf, size_t len)
{
    if (len < 7 || buf[0] != 0x00) return; /* REQ only */
    uint16_t txn = buf[1] | (buf[2] << 8);
    uint16_t mid = buf[3] | (buf[4] << 8);
    uint32_t dev_type = 0;

    if (len >= 14 && buf[7] == 0x01 && buf[8] == 0x04 && buf[9] == 0x00) {
        memcpy(&dev_type, buf + 10, 4);
    }

    uint8_t resp[64];
    size_t p = 7;
    /* TLV 0x02: qmi_response_type_v01 = SUCCESS */
    resp[p++] = 0x02; resp[p++] = 0x04; resp[p++] = 0x00;
    resp[p++] = 0x00; resp[p++] = 0x00; resp[p++] = 0x00; resp[p++] = 0x00;

    if (mid == 0x005C) { /* QMI_DMS_GET_MAC_ADDRESS_REQ_V01 */
        const uint8_t *mac = (dev_type == 1) ? g_bt_mac : g_wlan_mac;
        /* TLV 0x10: mac_address (u8 len + 6 bytes) */
        resp[p++] = 0x10; resp[p++] = 0x07; resp[p++] = 0x00;
        resp[p++] = 6;
        memcpy(resp + p, mac, 6);
        p += 6;
        printf("[pd_mapper] DMS GET_MAC_ADDRESS dev=%u from %u:%u -> %02x:%02x:%02x:%02x:%02x:%02x\n",
               dev_type, src->sq_node, src->sq_port,
               mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        fflush(stdout);
    } else {
        printf("[pd_mapper] DMS QMI mid=0x%04x from %u:%u -> OK\n", mid, src->sq_node, src->sq_port);
        fflush(stdout);
    }

    uint16_t tlv_len = (uint16_t)(p - 7);
    resp[0] = 0x02; /* RESP */
    resp[1] = txn & 0xff; resp[2] = txn >> 8;
    resp[3] = mid & 0xff; resp[4] = mid >> 8;
    resp[5] = tlv_len & 0xff; resp[6] = tlv_len >> 8;
    sendto(fd, resp, p, 0, (const struct sockaddr *)src, sizeof(*src));
}

static int open_and_publish(uint32_t port, uint32_t service, uint32_t instance)
{
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_qrtr me = { .sq_family = AF_QIPCRTR, .sq_node = 1, .sq_port = port };
    if (bind(fd, (struct sockaddr *)&me, sizeof(me)) < 0) {
        close(fd);
        return -1;
    }

    struct sockaddr_qrtr ctrl = { .sq_family = AF_QIPCRTR, .sq_node = 1, .sq_port = QRTR_PORT_CTRL };
    struct qrtr_ctrl_pkt pkt = {
        .cmd = QRTR_TYPE_NEW_SERVER,
        .server = { .service = service, .instance = instance, .node = 1, .port = port }
    };
    if (sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&ctrl, sizeof(ctrl)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int main(void)
{
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);

    int fd_pd  = open_and_publish(18064, 0x40, 0x101); /* QMI_SERVREG_LOC */
    int fd_dms = open_and_publish(18065, 0x02, 0x01);  /* QMI_DMS */
    if (fd_pd < 0 || fd_dms < 0) {
        perror("open_and_publish");
        return 1;
    }

    printf("[pd_mapper] Published SERVREG_LOC [0x40:0x101]@18064 + DMS [0x02:0x01]@18065\n");
    fflush(stdout);

    struct pollfd pfds[2] = {
        { .fd = fd_pd,  .events = POLLIN },
        { .fd = fd_dms, .events = POLLIN },
    };

    uint8_t buf[2048];
    while (!g_stop) {
        int pr = poll(pfds, 2, 1000);
        if (pr <= 0) continue;

        if (pfds[0].revents & POLLIN) {
            struct sockaddr_qrtr src;
            socklen_t sl = sizeof(src);
            ssize_t n = recvfrom(fd_pd, buf, sizeof(buf), 0, (struct sockaddr *)&src, &sl);
            if (n > 0 && src.sq_port != QRTR_PORT_CTRL) {
                handle_servreg_qmi(fd_pd, &src, buf, (size_t)n);
            }
        }
        if (pfds[1].revents & POLLIN) {
            struct sockaddr_qrtr src;
            socklen_t sl = sizeof(src);
            ssize_t n = recvfrom(fd_dms, buf, sizeof(buf), 0, (struct sockaddr *)&src, &sl);
            if (n > 0 && src.sq_port != QRTR_PORT_CTRL) {
                handle_dms_qmi(fd_dms, &src, buf, (size_t)n);
            }
        }
    }

    close(fd_dms);
    close(fd_pd);
    return 0;
}
