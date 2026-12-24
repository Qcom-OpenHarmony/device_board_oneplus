/*
 * pad3pro_wowlan.c
 *
 * Configures Linux cfg80211 Wake-on-WLAN (NL80211_CMD_SET_WOWLAN) on wlan0
 * (WCN786x Peach v2) so system suspend (S3 / s2idle) transitions Wi-Fi into
 * low-power hardware WoW mode instead of cfg80211_leave_all() disconnecting
 * the STA (which acquires vdev_stop and aborts S3).
 *
 * Uses a zero-polling NETLINK_ROUTE (RTMGRP_LINK) listener so it consumes zero
 * CPU and zero timer wakeups during S3, while automatically re-applying WoWLAN
 * if wlan0 is created after boot or recreated by Wi-Fi toggles.
 */

#include <errno.h>
#include <net/if.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define _UAPI_LINUX_SOCKET_H
#define _LINUX_SOCKET_H
typedef unsigned short __kernel_sa_family_t;
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <linux/rtnetlink.h>

struct nl_msg_buf {
    struct nlmsghdr nlh;
    struct genlmsghdr genl;
    uint8_t attrs[1024];
};

static void nla_put(struct nlmsghdr *nlh, uint16_t type, const void *data, uint16_t len)
{
    struct nlattr *nla = (struct nlattr *)((uint8_t *)nlh + NLMSG_ALIGN(nlh->nlmsg_len));
    nla->nla_type = type;
    nla->nla_len = NLA_HDRLEN + len;
    if (len > 0 && data != NULL) {
        memcpy((uint8_t *)nla + NLA_HDRLEN, data, len);
    }
    nlh->nlmsg_len = NLMSG_ALIGN(nlh->nlmsg_len) + NLA_ALIGN(nla->nla_len);
}

static int get_nl80211_family(int fd)
{
    struct nl_msg_buf req;
    memset(&req, 0, sizeof(req));
    req.nlh.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
    req.nlh.nlmsg_type = GENL_ID_CTRL;
    req.nlh.nlmsg_flags = NLM_F_REQUEST;
    req.nlh.nlmsg_seq = 1;
    req.genl.cmd = CTRL_CMD_GETFAMILY;
    req.genl.version = 1;
    nla_put(&req.nlh, CTRL_ATTR_FAMILY_NAME, "nl80211", 8);

    if (send(fd, &req, req.nlh.nlmsg_len, 0) < 0) {
        return -errno;
    }

    uint8_t resp[4096];
    ssize_t n = recv(fd, resp, sizeof(resp), 0);
    if (n < (ssize_t)NLMSG_LENGTH(GENL_HDRLEN)) {
        return -EIO;
    }

    struct nlmsghdr *nlh = (struct nlmsghdr *)resp;
    if (nlh->nlmsg_type == NLMSG_ERROR) {
        return -EINVAL;
    }

    size_t offset = NLMSG_LENGTH(GENL_HDRLEN);
    while (offset + NLA_HDRLEN <= (size_t)nlh->nlmsg_len && offset + NLA_HDRLEN <= (size_t)n) {
        struct nlattr *nla = (struct nlattr *)(resp + offset);
        if (nla->nla_len < NLA_HDRLEN) {
            break;
        }
        if (nla->nla_type == CTRL_ATTR_FAMILY_ID && nla->nla_len >= NLA_HDRLEN + 2) {
            uint16_t id = 0;
            memcpy(&id, (uint8_t *)nla + NLA_HDRLEN, 2);
            return (int)id;
        }
        offset += NLA_ALIGN(nla->nla_len);
    }
    return -ENOENT;
}

static int send_set_wowlan(int fd, int family, uint32_t ifindex, uint16_t trig_attr)
{
    struct nl_msg_buf req;
    memset(&req, 0, sizeof(req));
    req.nlh.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
    req.nlh.nlmsg_type = (uint16_t)family;
    req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    req.nlh.nlmsg_seq = 2;
    req.genl.cmd = NL80211_CMD_SET_WOWLAN;
    req.genl.version = 1;

    nla_put(&req.nlh, NL80211_ATTR_IFINDEX, &ifindex, sizeof(ifindex));

    struct nlattr *nest = (struct nlattr *)((uint8_t *)&req.nlh + NLMSG_ALIGN(req.nlh.nlmsg_len));
    nest->nla_type = NL80211_ATTR_WOWLAN_TRIGGERS | NLA_F_NESTED;
    nest->nla_len = NLA_HDRLEN;
    req.nlh.nlmsg_len = NLMSG_ALIGN(req.nlh.nlmsg_len) + NLA_HDRLEN;
    nla_put(&req.nlh, trig_attr, NULL, 0);
    nest->nla_len = (uint16_t)((uint8_t *)&req.nlh + req.nlh.nlmsg_len - (uint8_t *)nest);

    if (send(fd, &req, req.nlh.nlmsg_len, 0) < 0) {
        return -errno;
    }

    uint8_t resp[4096];
    ssize_t n = recv(fd, resp, sizeof(resp), 0);
    if (n < (ssize_t)sizeof(struct nlmsghdr)) {
        return -EIO;
    }
    struct nlmsghdr *nlh = (struct nlmsghdr *)resp;
    if (nlh->nlmsg_type == NLMSG_ERROR) {
        struct nlmsgerr *err = (struct nlmsgerr *)NLMSG_DATA(nlh);
        return err->error;
    }
    return 0;
}

static int apply_wowlan_for_iface(const char *ifname, uint32_t *out_ifindex)
{
    uint32_t ifindex = if_nametoindex(ifname);
    if (ifindex == 0) {
        return -ENODEV;
    }

    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
    if (fd < 0) {
        return -errno;
    }

    struct sockaddr_nl sa;
    memset(&sa, 0, sizeof(sa));
    sa.nl_family = AF_NETLINK;
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        int e = -errno;
        close(fd);
        return e;
    }

    int fam = get_nl80211_family(fd);
    if (fam < 0) {
        close(fd);
        return fam;
    }

    int rc = send_set_wowlan(fd, fam, ifindex, NL80211_WOWLAN_TRIG_ANY);
    if (rc != 0) {
        rc = send_set_wowlan(fd, fam, ifindex, NL80211_WOWLAN_TRIG_DISCONNECT);
    }
    if (rc != 0) {
        rc = send_set_wowlan(fd, fam, ifindex, NL80211_WOWLAN_TRIG_MAGIC_PKT);
    }
    close(fd);

    if (rc == 0 && out_ifindex != NULL) {
        *out_ifindex = ifindex;
    }
    return rc;
}

int main(void)
{
    const char *ifname = "wlan0";
    uint32_t configured_ifindex = 0;

    int rtfd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (rtfd < 0) {
        return 1;
    }
    struct sockaddr_nl sa;
    memset(&sa, 0, sizeof(sa));
    sa.nl_family = AF_NETLINK;
    sa.nl_groups = RTMGRP_LINK;
    if (bind(rtfd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(rtfd);
        return 1;
    }

    // Apply immediately if wlan0 is already up at daemon start
    uint32_t cur = 0;
    if (apply_wowlan_for_iface(ifname, &cur) == 0) {
        configured_ifindex = cur;
    }

    // Block passively on RTMGRP_LINK (zero timers, zero wakeups during S3)
    uint8_t buf[4096];
    for (;;) {
        ssize_t n = recv(rtfd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EINTR || errno == ENOBUFS) {
                continue;
            }
            sleep(1);
            continue;
        }
        uint32_t idx = if_nametoindex(ifname);
        if (idx == 0) {
            configured_ifindex = 0;
            continue;
        }
        if (idx != configured_ifindex) {
            if (apply_wowlan_for_iface(ifname, &cur) == 0) {
                configured_ifindex = cur;
            }
        }
    }
    close(rtfd);
    return 0;
}
