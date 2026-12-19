/*
 * Copyright (c) 2026 OnePlus Pad 3 Pro OHOS Port Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 *
 * First-stage init static plugin for Qualcomm SM8850 (OnePlus Pad 3 Pro):
 *   1. Loads first-stage GKI kernel modules from /lib/modules/modules.load
 *   2. Waits for /dev/block/by-name/super (UFS 1d84000.ufshc)
 *   3. Parses Android LP Metadata v10.x and creates dm-linear logical partitions
 *      under /dev/block/mapper/{system,vendor,sys_prod,chip_prod,...}
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/dm-ioctl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef SUPER_LP_HOST_TEST
#include "bootstage.h"
#include "init_log.h"
#include "ueventd.h"
#include "ueventd_socket.h"
#else
#define INIT_LOGI(fmt, ...) fprintf(stdout, "[SUPER_LP I] " fmt "\n", ##__VA_ARGS__)
#define INIT_LOGW(fmt, ...) fprintf(stderr, "[SUPER_LP W] " fmt "\n", ##__VA_ARGS__)
#define INIT_LOGE(fmt, ...) fprintf(stderr, "[SUPER_LP E] " fmt "\n", ##__VA_ARGS__)
#endif

#define LP_GEOMETRY_MAGIC 0x616c4467U
#define LP_HEADER_MAGIC   0x414C5030U
#define LP_RESERVED_BYTES 4096U
#define LP_GEOMETRY_SIZE  4096U
#define LP_TARGET_LINEAR  0U
#define LP_MAX_NAME_LEN   36U

#define DM_CTRL_PATH      "/dev/mapper/control"
#define DM_ALIGN_MASK     7U
#define DM_ALIGN(x)       (((x) + DM_ALIGN_MASK) & ~DM_ALIGN_MASK)

#define UFS_BY_NAME_DIR   "/dev/block/platform/soc/1d84000.ufshc/by-name"
#define BY_NAME_DIR       "/dev/block/by-name"
#define MAPPER_DIR        "/dev/block/mapper"
#define SUPER_PATH        "/dev/block/by-name/super"
#define SUPER_UFS_PATH    "/dev/block/platform/soc/1d84000.ufshc/by-name/super"

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t struct_size;
    uint8_t checksum[32];
    uint32_t metadata_max_size;
    uint32_t metadata_slot_count;
    uint32_t logical_block_size;
} LpGeometry;

typedef struct __attribute__((packed)) {
    uint32_t offset;
    uint32_t num_entries;
    uint32_t entry_size;
} LpTableDesc;

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t major_version;
    uint16_t minor_version;
    uint32_t header_size;
    uint8_t header_checksum[32];
    uint32_t tables_size;
    uint8_t tables_checksum[32];
    LpTableDesc partitions;
    LpTableDesc extents;
    LpTableDesc groups;
    LpTableDesc block_devices;
} LpHeader;

typedef struct __attribute__((packed)) {
    char name[LP_MAX_NAME_LEN];
    uint32_t attributes;
    uint32_t first_extent_index;
    uint32_t num_extents;
    uint32_t group_index;
} LpPartition;

typedef struct __attribute__((packed)) {
    uint64_t num_sectors;
    uint32_t target_type;
    uint64_t target_data;
    uint32_t target_source;
} LpExtent;

#ifndef SUPER_LP_HOST_TEST
#ifndef MODULE_INIT_IGNORE_MODVERSIONS
#define MODULE_INIT_IGNORE_MODVERSIONS 1
#endif
#ifndef MODULE_INIT_IGNORE_VERMAGIC
#define MODULE_INIT_IGNORE_VERMAGIC 2
#endif

static int LoadOneModule(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    long rc = syscall(__NR_finit_module, fd, "", 0);
    int err = errno;
    if (rc != 0 && err != EEXIST && (err == ENOEXEC || err == EINVAL)) {
        rc = syscall(__NR_finit_module, fd, "",
            MODULE_INIT_IGNORE_MODVERSIONS | MODULE_INIT_IGNORE_VERMAGIC);
        err = errno;
    }
    close(fd);
    if (rc == 0 || err == EEXIST) {
        return 0;
    }
    return -1;
}

static void LoadFirstStageModules(void)
{
    FILE *fp = fopen("/lib/modules/modules.load", "r");
    if (fp == NULL) {
        INIT_LOGI("No /lib/modules/modules.load found, skipping module preload");
        return;
    }
    char lines[256][128];
    int count = 0;
    while (count < 256 && fgets(lines[count], sizeof(lines[count]), fp) != NULL) {
        size_t len = strlen(lines[count]);
        while (len > 0 && (lines[count][len - 1] == '\n' || lines[count][len - 1] == '\r')) {
            lines[count][--len] = '\0';
        }
        if (len > 0 && lines[count][0] != '#') {
            count++;
        }
    }
    fclose(fp);

    INIT_LOGI("Preloading %d first-stage kernel modules from /lib/modules/modules.load", count);
    bool loaded[256] = { false };
    for (int pass = 0; pass < 3; pass++) {
        int remaining = 0;
        for (int i = 0; i < count; i++) {
            if (loaded[i]) {
                continue;
            }
            char path[256];
            snprintf(path, sizeof(path), "/lib/modules/%s", lines[i]);
            if (LoadOneModule(path) == 0) {
                loaded[i] = true;
            } else {
                remaining++;
            }
        }
        if (remaining == 0) {
            break;
        }
    }
}

static void WaitForSuperDevice(void)
{
    char *req[2] = { (char *)SUPER_PATH, (char *)SUPER_UFS_PATH };
    int sock = UeventdSocketInit();
    if (sock >= 0) {
        RetriggerUevent(sock, req, 2);
        close(sock);
    }

    for (int i = 0; i < 100; i++) {
        if (access(SUPER_PATH, F_OK) == 0) {
            return;
        }
        if (access(SUPER_UFS_PATH, F_OK) == 0) {
            mkdir("/dev/block", 0755);
            symlink(UFS_BY_NAME_DIR, BY_NAME_DIR);
            if (access(SUPER_PATH, F_OK) == 0) {
                return;
            }
        }
        usleep(50000);
    }
    INIT_LOGE("Timed out waiting for super partition block device");
}

static void EnsureDmControl(void)
{
    mkdir("/dev/mapper", 0755);
    if (access(DM_CTRL_PATH, F_OK) != 0) {
        if (mknod(DM_CTRL_PATH, S_IFCHR | 0600, makedev(10, 236)) != 0 && errno != EEXIST) {
            INIT_LOGE("mknod %s failed errno=%d", DM_CTRL_PATH, errno);
        }
    }
}

static void InitDmHeader(struct dm_ioctl *io, const char *name, uint32_t dataSize)
{
    memset(io, 0, sizeof(*io));
    io->version[0] = 4;
    io->version[1] = 0;
    io->version[2] = 0;
    io->data_size = dataSize;
    io->data_start = sizeof(struct dm_ioctl);
    io->flags = DM_READONLY_FLAG;
    strncpy(io->name, name, DM_NAME_LEN - 1);
}

static int CreateLinearDmPartition(const char *partName, const char *baseName,
    unsigned int superMajor, unsigned int superMinor,
    const LpExtent *extents, uint32_t numExtents)
{
    int ctrl = open(DM_CTRL_PATH, O_RDWR | O_CLOEXEC);
    if (ctrl < 0) {
        INIT_LOGE("open %s failed errno=%d", DM_CTRL_PATH, errno);
        return -1;
    }

    struct dm_ioctl io;
    InitDmHeader(&io, partName, sizeof(io));
    if (ioctl(ctrl, DM_DEV_CREATE, &io) != 0) {
        INIT_LOGE("DM_DEV_CREATE %s failed errno=%d", partName, errno);
        close(ctrl);
        return -1;
    }

    size_t bufSize = sizeof(struct dm_ioctl) + numExtents * (sizeof(struct dm_target_spec) + 96) + 256;
    uint8_t *buf = (uint8_t *)calloc(1, bufSize);
    if (buf == NULL) {
        close(ctrl);
        return -1;
    }

    struct dm_ioctl *loadIo = (struct dm_ioctl *)buf;
    InitDmHeader(loadIo, partName, (uint32_t)bufSize);
    loadIo->target_count = numExtents;

    size_t pos = sizeof(struct dm_ioctl);
    uint64_t logicalSector = 0;
    for (uint32_t i = 0; i < numExtents; i++) {
        struct dm_target_spec *spec = (struct dm_target_spec *)(buf + pos);
        spec->sector_start = logicalSector;
        spec->length = extents[i].num_sectors;
        spec->status = 0;
        strncpy(spec->target_type, "linear", DM_MAX_TYPE_NAME - 1);

        char *params = (char *)(buf + pos + sizeof(struct dm_target_spec));
        int plen = snprintf(params, 80, "%u:%u %llu",
            superMajor, superMinor, (unsigned long long)extents[i].target_data);
        size_t entryLen = DM_ALIGN(sizeof(struct dm_target_spec) + (size_t)plen + 1);
        spec->next = (i + 1 < numExtents) ? (uint32_t)entryLen : 0;
        pos += entryLen;
        logicalSector += extents[i].num_sectors;
    }

    if (ioctl(ctrl, DM_TABLE_LOAD, loadIo) != 0) {
        INIT_LOGE("DM_TABLE_LOAD %s failed errno=%d", partName, errno);
        free(buf);
        close(ctrl);
        return -1;
    }
    free(buf);

    InitDmHeader(&io, partName, sizeof(io));
    io.flags = 0; /* resume / activate */
    if (ioctl(ctrl, DM_DEV_SUSPEND, &io) != 0) {
        INIT_LOGE("DM_DEV_SUSPEND (resume) %s failed errno=%d", partName, errno);
        close(ctrl);
        return -1;
    }

    unsigned int dmMaj = major(io.dev);
    unsigned int dmMin = minor(io.dev);
    close(ctrl);

    char dmPath[64];
    snprintf(dmPath, sizeof(dmPath), "/dev/block/dm-%u", dmMin);
    mkdir("/dev/block", 0755);
    mkdir(MAPPER_DIR, 0755);
    if (access(dmPath, F_OK) != 0) {
        mknod(dmPath, S_IFBLK | 0600, makedev(dmMaj, dmMin));
    }

    char linkPath[128];
    snprintf(linkPath, sizeof(linkPath), "%s/%s", MAPPER_DIR, partName);
    unlink(linkPath);
    symlink(dmPath, linkPath);

    if (baseName != NULL && strcmp(baseName, partName) != 0) {
        snprintf(linkPath, sizeof(linkPath), "%s/%s", MAPPER_DIR, baseName);
        unlink(linkPath);
        symlink(dmPath, linkPath);
    }

    INIT_LOGI("Mapped %s (alias=%s) -> %s (%llu sectors)",
        partName, baseName ? baseName : "-", dmPath, (unsigned long long)logicalSector);
    return 0;
}
#endif

static bool ParseSlotFromFile(const char *path, char *suffix, size_t len, uint32_t *slotIndex)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return false;
    }
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        return false;
    }
    buf[n] = '\0';
    const char *p = strstr(buf, "androidboot.slot_suffix");
    if (p == NULL) {
        return false;
    }
    p += strlen("androidboot.slot_suffix");
    while (*p == ' ' || *p == '=' || *p == '"') {
        p++;
    }
    if (strncmp(p, "_b", 2) == 0) {
        strncpy(suffix, "_b", len - 1);
        suffix[len - 1] = '\0';
        *slotIndex = 1;
        return true;
    }
    if (strncmp(p, "_a", 2) == 0) {
        strncpy(suffix, "_a", len - 1);
        suffix[len - 1] = '\0';
        *slotIndex = 0;
        return true;
    }
    return false;
}

static void DetectSlotSuffix(char *suffix, size_t len, uint32_t *slotIndex)
{
    strncpy(suffix, "_a", len - 1);
    suffix[len - 1] = '\0';
    *slotIndex = 0;

    if (!ParseSlotFromFile("/proc/bootconfig", suffix, len, slotIndex)) {
        ParseSlotFromFile("/proc/cmdline", suffix, len, slotIndex);
    }
}

static int ParseAndMapSuper(const char *superPath)
{
    int fd = open(superPath, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        INIT_LOGE("open %s failed errno=%d", superPath, errno);
        return -1;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return -1;
    }
    unsigned int superMajor = major(st.st_rdev);
    unsigned int superMinor = minor(st.st_rdev);
#ifdef SUPER_LP_HOST_TEST
    (void)superMajor;
    (void)superMinor;
#endif

    LpGeometry geom;
    if (pread(fd, &geom, sizeof(geom), LP_RESERVED_BYTES) != sizeof(geom) ||
        geom.magic != LP_GEOMETRY_MAGIC) {
        if (pread(fd, &geom, sizeof(geom), LP_RESERVED_BYTES + LP_GEOMETRY_SIZE) != sizeof(geom) ||
            geom.magic != LP_GEOMETRY_MAGIC) {
            INIT_LOGE("Invalid LP geometry magic=0x%x on %s", geom.magic, superPath);
            close(fd);
            return -1;
        }
    }

    char slotSuffix[8];
    uint32_t slotIndex = 0;
    DetectSlotSuffix(slotSuffix, sizeof(slotSuffix), &slotIndex);
    if (slotIndex >= geom.metadata_slot_count) {
        slotIndex = 0;
    }

    off_t hdrOff = (off_t)(LP_RESERVED_BYTES + 2 * LP_GEOMETRY_SIZE +
        slotIndex * geom.metadata_max_size);
    LpHeader hdr;
    if (pread(fd, &hdr, sizeof(hdr), hdrOff) != sizeof(hdr) || hdr.magic != LP_HEADER_MAGIC) {
        INIT_LOGE("Invalid LP header magic=0x%x at slot %u", hdr.magic, slotIndex);
        close(fd);
        return -1;
    }

    if (hdr.tables_size == 0 || hdr.tables_size > geom.metadata_max_size) {
        INIT_LOGE("Invalid LP tables_size=%u", hdr.tables_size);
        close(fd);
        return -1;
    }

    uint8_t *tables = (uint8_t *)malloc(hdr.tables_size);
    if (tables == NULL) {
        close(fd);
        return -1;
    }
    if (pread(fd, tables, hdr.tables_size, hdrOff + (off_t)hdr.header_size) != (ssize_t)hdr.tables_size) {
        INIT_LOGE("Failed reading LP tables");
        free(tables);
        close(fd);
        return -1;
    }
    close(fd);

    INIT_LOGI("LP v%u.%u slot=%u(%s): %u partitions, %u extents",
        hdr.major_version, hdr.minor_version, slotIndex, slotSuffix,
        hdr.partitions.num_entries, hdr.extents.num_entries);

    size_t suffixLen = strlen(slotSuffix);
    for (uint32_t i = 0; i < hdr.partitions.num_entries; i++) {
        size_t pOff = hdr.partitions.offset + i * hdr.partitions.entry_size;
        if (pOff + sizeof(LpPartition) > hdr.tables_size) {
            break;
        }
        const LpPartition *part = (const LpPartition *)(tables + pOff);
        if (part->num_extents == 0) {
            continue;
        }
        if (part->first_extent_index + part->num_extents > hdr.extents.num_entries) {
            continue;
        }

        char pname[LP_MAX_NAME_LEN + 1];
        memcpy(pname, part->name, LP_MAX_NAME_LEN);
        pname[LP_MAX_NAME_LEN] = '\0';

        char baseName[LP_MAX_NAME_LEN + 1];
        strncpy(baseName, pname, sizeof(baseName) - 1);
        baseName[sizeof(baseName) - 1] = '\0';
        size_t plen = strlen(pname);
        if (plen > suffixLen && strcmp(pname + plen - suffixLen, slotSuffix) == 0) {
            baseName[plen - suffixLen] = '\0';
        }

        LpExtent *exts = (LpExtent *)calloc(part->num_extents, sizeof(LpExtent));
        if (exts == NULL) {
            continue;
        }
        bool allLinear = true;
        for (uint32_t e = 0; e < part->num_extents; e++) {
            size_t eOff = hdr.extents.offset + (part->first_extent_index + e) * hdr.extents.entry_size;
            if (eOff + sizeof(LpExtent) > hdr.tables_size) {
                allLinear = false;
                break;
            }
            memcpy(&exts[e], tables + eOff, sizeof(LpExtent));
            if (exts[e].target_type != LP_TARGET_LINEAR) {
                allLinear = false;
                break;
            }
        }
        if (allLinear) {
#ifndef SUPER_LP_HOST_TEST
            CreateLinearDmPartition(pname, baseName, superMajor, superMinor, exts, part->num_extents);
#else
            INIT_LOGI("HOST_TEST partition=%s alias=%s extents=%u first_sector=%llu sectors=%llu",
                pname, baseName, part->num_extents,
                (unsigned long long)exts[0].target_data,
                (unsigned long long)exts[0].num_sectors);
#endif
        }
        free(exts);
    }

    free(tables);
    return 0;
}

#ifndef SUPER_LP_HOST_TEST
static int SuperLpFirstStageHook(const HOOK_INFO *hookInfo, void *cookie)
{
    (void)hookInfo;
    (void)cookie;
    INIT_LOGI("OnePlus Pad 3 Pro (SM8850) first-stage super LP init starting");
    LoadFirstStageModules();
    WaitForSuperDevice();
    EnsureDmControl();
    if (access(SUPER_PATH, F_OK) == 0) {
        ParseAndMapSuper(SUPER_PATH);
    } else if (access(SUPER_UFS_PATH, F_OK) == 0) {
        ParseAndMapSuper(SUPER_UFS_PATH);
    } else {
        INIT_LOGE("super block device missing; cannot map dynamic partitions");
    }
    return 0;
}

__attribute__((constructor, used)) static void RegisterSuperLpHook(void)
{
    HookMgrAdd(GetBootStageHookMgr(), INIT_FIRST_STAGE, 0, SuperLpFirstStageHook);
}
#else
int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <super.img>\n", argv[0]);
        return 1;
    }
    return ParseAndMapSuper(argv[1]);
}
#endif
