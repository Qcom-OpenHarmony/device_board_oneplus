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
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dm-ioctl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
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

#define MAX_MOD_ENTRIES 1024
#define MAX_BLOCKLIST   128
#define MAX_SOFTDEPS    128

typedef struct {
    char key[96];
    char path[160];
    char *deps;
    uint8_t state; /* 0=unloaded, 1=loading, 2=loaded, 3=failed */
} ModDepEntry;

typedef struct {
    char mod[96];
    char pre[192];
} ModSoftDep;

static void NormalizeModName(const char *src, char *dst, size_t dstLen)
{
    const char *base = strrchr(src, '/');
    base = (base != NULL) ? (base + 1) : src;
    size_t i = 0;
    while (base[i] != '\0' && i + 1 < dstLen) {
        if (strcmp(base + i, ".ko") == 0) {
            break;
        }
        dst[i] = (base[i] == '-') ? '_' : base[i];
        i++;
    }
    dst[i] = '\0';
}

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

typedef struct {
    ModDepEntry *entries;
    int numEntries;
    char blocklist[MAX_BLOCKLIST][96];
    int numBlocklist;
    ModSoftDep softdeps[MAX_SOFTDEPS];
    int numSoftdeps;
    int totalLoaded;
} ModLoaderCtx;

static bool IsBlocklisted(const ModLoaderCtx *ctx, const char *normName)
{
    /* Block OnePlus Android-only boot watchdogs that panic (900E) without Android boot_completed */
    static const char *const kOhosHardBlocklist[] = {
        "oplus_bsp_dfr_init_watchdog",
        "oplus_bsp_dfr_phoenix",
        "oplus_bsp_dfr_pmic_watchdog",
        "oplus_bsp_dfr_qcom_enhance_watchdog",
        "oplus_bsp_dfr_kp_freeze_detect",
        "oplus_bsp_dfr_hung_task_enhance",
        "oplus_bsp_dfr_shutdown_detect",
        "oplus_bsp_dfr_theia",
    };
    for (size_t i = 0; i < sizeof(kOhosHardBlocklist) / sizeof(kOhosHardBlocklist[0]); i++) {
        if (strcmp(kOhosHardBlocklist[i], normName) == 0) {
            return true;
        }
    }
    for (int i = 0; i < ctx->numBlocklist; i++) {
        if (strcmp(ctx->blocklist[i], normName) == 0) {
            return true;
        }
    }
    return false;
}

static ModDepEntry *FindModEntry(ModLoaderCtx *ctx, const char *normName)
{
    for (int i = 0; i < ctx->numEntries; i++) {
        if (strcmp(ctx->entries[i].key, normName) == 0) {
            return &ctx->entries[i];
        }
    }
    return NULL;
}

static int LoadModuleRecursive(ModLoaderCtx *ctx, const char *modRef, int depth)
{
    if (depth > 16) {
        return -1;
    }
    char norm[96];
    NormalizeModName(modRef, norm, sizeof(norm));
    if (norm[0] == '\0' || IsBlocklisted(ctx, norm)) {
        return 0;
    }

    ModDepEntry *ent = FindModEntry(ctx, norm);
    if (ent != NULL) {
        if (ent->state == 2) {
            return 0;
        }
        if (ent->state == 1) {
            return 0; /* cycle guard */
        }
        ent->state = 1;
    }

    /* Load softdep pre-requisites first */
    for (int i = 0; i < ctx->numSoftdeps; i++) {
        if (strcmp(ctx->softdeps[i].mod, norm) == 0) {
            char preCopy[192];
            strncpy(preCopy, ctx->softdeps[i].pre, sizeof(preCopy) - 1);
            preCopy[sizeof(preCopy) - 1] = '\0';
            char *save = NULL;
            char *tok = strtok_r(preCopy, " \t", &save);
            while (tok != NULL) {
                (void)LoadModuleRecursive(ctx, tok, depth + 1);
                tok = strtok_r(NULL, " \t", &save);
            }
        }
    }

    /* Load hard dependencies from modules.dep in reverse (right-to-left) order */
    if (ent != NULL && ent->deps != NULL && ent->deps[0] != '\0') {
        char *depsCopy = strdup(ent->deps);
        if (depsCopy != NULL) {
            char *toks[128];
            int ntok = 0;
            char *save = NULL;
            char *tok = strtok_r(depsCopy, " \t", &save);
            while (tok != NULL && ntok < 128) {
                toks[ntok++] = tok;
                tok = strtok_r(NULL, " \t", &save);
            }
            for (int i = ntok - 1; i >= 0; i--) {
                (void)LoadModuleRecursive(ctx, toks[i], depth + 1);
            }
            free(depsCopy);
        }
    }

    char path[256];
    if (ent != NULL) {
        snprintf(path, sizeof(path), "%s", ent->path);
    } else if (modRef[0] == '/') {
        snprintf(path, sizeof(path), "%s", modRef);
    } else {
        snprintf(path, sizeof(path), "/lib/modules/%s", modRef);
    }

    int rc = LoadOneModule(path);
    if (ent != NULL) {
        ent->state = (rc == 0) ? 2 : 3;
    }
    if (rc == 0) {
        ctx->totalLoaded++;
    }
    return rc;
}

static void ParseModulesBlocklist(ModLoaderCtx *ctx)
{
    FILE *fp = fopen("/lib/modules/modules.blocklist", "r");
    if (fp == NULL) {
        return;
    }
    char line[256];
    while (ctx->numBlocklist < MAX_BLOCKLIST && fgets(line, sizeof(line), fp) != NULL) {
        char *p = line;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (strncmp(p, "blocklist", 9) == 0 && (p[9] == ' ' || p[9] == '\t')) {
            p += 9;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            size_t len = strcspn(p, " \t\r\n");
            p[len] = '\0';
            if (len > 0) {
                NormalizeModName(p, ctx->blocklist[ctx->numBlocklist], sizeof(ctx->blocklist[0]));
                ctx->numBlocklist++;
            }
        }
    }
    fclose(fp);
}

static void ParseModulesSoftdep(ModLoaderCtx *ctx)
{
    FILE *fp = fopen("/lib/modules/modules.softdep", "r");
    if (fp == NULL) {
        return;
    }
    char line[384];
    while (ctx->numSoftdeps < MAX_SOFTDEPS && fgets(line, sizeof(line), fp) != NULL) {
        char *p = line;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (strncmp(p, "softdep ", 8) != 0) {
            continue;
        }
        p += 8;
        char *pre = strstr(p, "pre:");
        if (pre == NULL) {
            continue;
        }
        size_t modLen = strcspn(p, " \t");
        if (modLen == 0 || modLen >= 95) {
            continue;
        }
        char rawMod[96];
        memcpy(rawMod, p, modLen);
        rawMod[modLen] = '\0';
        NormalizeModName(rawMod, ctx->softdeps[ctx->numSoftdeps].mod,
            sizeof(ctx->softdeps[0].mod));

        pre += 4;
        while (*pre == ' ' || *pre == '\t') {
            pre++;
        }
        char *post = strstr(pre, "post:");
        if (post != NULL) {
            *post = '\0';
        }
        size_t preLen = strcspn(pre, "\r\n");
        pre[preLen] = '\0';
        strncpy(ctx->softdeps[ctx->numSoftdeps].pre, pre,
            sizeof(ctx->softdeps[0].pre) - 1);
        ctx->numSoftdeps++;
    }
    fclose(fp);
}

static void ParseModulesDep(ModLoaderCtx *ctx)
{
    FILE *fp = fopen("/lib/modules/modules.dep", "r");
    if (fp == NULL) {
        return;
    }
    char line[4096];
    while (ctx->numEntries < MAX_MOD_ENTRIES && fgets(line, sizeof(line), fp) != NULL) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        char *colon = strchr(line, ':');
        if (colon == NULL) {
            continue;
        }
        *colon = '\0';
        char *deps = colon + 1;
        while (*deps == ' ' || *deps == '\t') {
            deps++;
        }
        ModDepEntry *ent = &ctx->entries[ctx->numEntries];
        NormalizeModName(line, ent->key, sizeof(ent->key));
        if (line[0] == '/') {
            snprintf(ent->path, sizeof(ent->path), "%s", line);
        } else {
            snprintf(ent->path, sizeof(ent->path), "/lib/modules/%s", line);
        }
        ent->deps = (*deps != '\0') ? strdup(deps) : NULL;
        ent->state = 0;
        ctx->numEntries++;
    }
    fclose(fp);
}

static void LoadFirstStageModules(void)
{
    /* Load qcom_dynamic_ramoops.ko FIRST (zero deps) so all boot/panic logs persist in pstore */
    int ramoopsRc = LoadOneModule("/lib/modules/qcom_dynamic_ramoops.ko");
    INIT_LOGI("Early qcom_dynamic_ramoops.ko load rc=%d", ramoopsRc);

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

    ModLoaderCtx *ctx = (ModLoaderCtx *)calloc(1, sizeof(ModLoaderCtx));
    if (ctx == NULL) {
        return;
    }
    ctx->entries = (ModDepEntry *)calloc(MAX_MOD_ENTRIES, sizeof(ModDepEntry));
    if (ctx->entries == NULL) {
        free(ctx);
        return;
    }

    ParseModulesBlocklist(ctx);
    ParseModulesSoftdep(ctx);
    ParseModulesDep(ctx);

    if (ramoopsRc == 0) {
        ModDepEntry *re = FindModEntry(ctx, "qcom_dynamic_ramoops");
        if (re != NULL) {
            re->state = 2;
        }
    }

    INIT_LOGI("Preloading %d modules.load targets (dep entries=%d, softdeps=%d, blocklist=%d)",
        count, ctx->numEntries, ctx->numSoftdeps, ctx->numBlocklist);

    for (int pass = 0; pass < 2; pass++) {
        if (pass > 0) {
            for (int i = 0; i < ctx->numEntries; i++) {
                if (ctx->entries[i].state == 3) {
                    ctx->entries[i].state = 0;
                }
            }
        }
        for (int i = 0; i < count; i++) {
            (void)LoadModuleRecursive(ctx, lines[i], 0);
        }
    }

    ModDepEntry *ufsEnt = FindModEntry(ctx, "ufs_qcom");
    INIT_LOGI("Loaded %d total first-stage modules (ufs-qcom state=%u)",
        ctx->totalLoaded, ufsEnt ? (unsigned int)ufsEnt->state : 99U);

    for (int i = 0; i < ctx->numEntries; i++) {
        free(ctx->entries[i].deps);
    }
    free(ctx->entries);
    free(ctx);
}

static bool PopulateBlockNodesFromSysfs(void)
{
    DIR *dir = opendir("/sys/class/block");
    if (dir == NULL) {
        return false;
    }
    mkdir("/dev/block", 0755);
    mkdir(BY_NAME_DIR, 0755);

    bool foundSuper = false;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        char ueventPath[256];
        snprintf(ueventPath, sizeof(ueventPath), "/sys/class/block/%s/uevent", ent->d_name);
        FILE *fp = fopen(ueventPath, "r");
        if (fp == NULL) {
            continue;
        }
        unsigned int maj = 0;
        unsigned int min = 0;
        bool hasMaj = false;
        bool hasMin = false;
        char partName[64] = { 0 };
        char line[128];
        while (fgets(line, sizeof(line), fp) != NULL) {
            size_t l = strlen(line);
            while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) {
                line[--l] = '\0';
            }
            if (strncmp(line, "MAJOR=", 6) == 0) {
                maj = (unsigned int)strtoul(line + 6, NULL, 10);
                hasMaj = true;
            } else if (strncmp(line, "MINOR=", 6) == 0) {
                min = (unsigned int)strtoul(line + 6, NULL, 10);
                hasMin = true;
            } else if (strncmp(line, "PARTNAME=", 9) == 0) {
                strncpy(partName, line + 9, sizeof(partName) - 1);
            }
        }
        fclose(fp);

        if (!hasMaj || !hasMin || partName[0] == '\0') {
            continue;
        }

        char rawDev[128];
        snprintf(rawDev, sizeof(rawDev), "/dev/block/%s", ent->d_name);
        if (access(rawDev, F_OK) != 0) {
            mknod(rawDev, S_IFBLK | 0600, makedev(maj, min));
        }

        char byNamePath[192];
        snprintf(byNamePath, sizeof(byNamePath), "%s/%s", BY_NAME_DIR, partName);
        if (access(byNamePath, F_OK) != 0) {
            symlink(rawDev, byNamePath);
        }

        if (strcmp(partName, "super") == 0) {
            foundSuper = true;
        }
    }
    closedir(dir);
    return foundSuper;
}

static void WaitForSuperDevice(void)
{
    for (int i = 0; i < 200; i++) {
        if (PopulateBlockNodesFromSysfs() && access(SUPER_PATH, F_OK) == 0) {
            INIT_LOGI("Found super block device via sysfs after %d ms", i * 50);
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
    INIT_LOGE("Timed out waiting for super partition block device in /sys/class/block");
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
static void SetupBinderFs(void)
{
    mkdir("/dev/binderfs", 0755);
    if (mount("binder", "/dev/binderfs", "binder", 0, NULL) != 0 && errno != EBUSY) {
        INIT_LOGE("mount binderfs failed errno=%d", errno);
        return;
    }
    chmod("/dev/binderfs/binder", 0666);
    chmod("/dev/binderfs/hwbinder", 0666);
    chmod("/dev/binderfs/vndbinder", 0666);
    unlink("/dev/binder");
    unlink("/dev/hwbinder");
    unlink("/dev/vndbinder");
    symlink("/dev/binderfs/binder", "/dev/binder");
    symlink("/dev/binderfs/hwbinder", "/dev/hwbinder");
    symlink("/dev/binderfs/vndbinder", "/dev/vndbinder");
    INIT_LOGI("Mounted binderfs and linked /dev/{binder,hwbinder,vndbinder}");
}

static int SuperLpFirstStageHook(const HOOK_INFO *hookInfo, void *cookie)
{
    (void)hookInfo;
    (void)cookie;
    INIT_LOGI("OnePlus Pad 3 Pro (SM8850) first-stage super LP init starting");
    SetupBinderFs();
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
