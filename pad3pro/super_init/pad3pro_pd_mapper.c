/*
 * pad3pro_pd_mapper.c — Minimal open-source Qualcomm QMI SERVREG_LOC (0x40)
 * Protection Domain Mapper daemon for SM8850 (OnePlus Pad 3 Pro).
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/socket.h>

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

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

static void handle_qmi(int fd, const struct sockaddr_qrtr *src, const uint8_t *buf, size_t len)
{
    if (len < 7) return;
    uint8_t flags = buf[0];
    if (flags != 0x00) return; /* only REQ */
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
        printf("[pd_mapper] QMI mid=0x%04x from %u:%u -> OK\n", mid, src->sq_node, src->sq_port);
        fflush(stdout);
    }

    uint16_t tlv_len = (uint16_t)(p - 7);
    resp[0] = 0x02; /* RESP */
    resp[1] = txn & 0xff; resp[2] = txn >> 8;
    resp[3] = mid & 0xff; resp[4] = mid >> 8;
    resp[5] = tlv_len & 0xff; resp[6] = tlv_len >> 8;
    sendto(fd, resp, p, 0, (const struct sockaddr *)src, sizeof(*src));
}

int main(void)
{
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);

    int fd = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
    if (fd < 0) { perror("socket"); return 1; }

    struct sockaddr_qrtr me = { .sq_family = AF_QIPCRTR, .sq_node = 1, .sq_port = 18064 };
    bind(fd, (struct sockaddr *)&me, sizeof(me));

    struct sockaddr_qrtr ctrl = { .sq_family = AF_QIPCRTR, .sq_node = 1, .sq_port = QRTR_PORT_CTRL };
    struct qrtr_ctrl_pkt pkt = {
        .cmd = QRTR_TYPE_NEW_SERVER,
        .server = { .service = 0x40, .instance = 0x101, .node = 1, .port = 18064 }
    };
    sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&ctrl, sizeof(ctrl));
    printf("[pd_mapper] Published QMI_SERVREG_LOC [0x40:0x101] on 1:18064\n");
    fflush(stdout);

    uint8_t buf[2048];
    while (!g_stop) {
        struct sockaddr_qrtr src;
        socklen_t sl = sizeof(src);
        ssize_t n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&src, &sl);
        if (n <= 0) continue;
        if (src.sq_port == QRTR_PORT_CTRL) continue;
        handle_qmi(fd, &src, buf, (size_t)n);
    }
    close(fd);
    return 0;
}
