/*
 * pad3pro_modload.c - Second-stage vendor_dlkm module loader for OnePlus Pad 3 Pro (SM8850)
 * Loads /vendor_dlkm/lib/modules/modules.load (dwc3-msm, msm_drm, msm_kgsl, novatek touch, camera, etc.)
 * with dependency retry passes and GKI force-load fallback.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef MODULE_INIT_IGNORE_MODVERSIONS
#define MODULE_INIT_IGNORE_MODVERSIONS 1
#endif
#ifndef MODULE_INIT_IGNORE_VERMAGIC
#define MODULE_INIT_IGNORE_VERMAGIC 2
#endif

#define MAX_MODS 1024

static int load_one(const char *path)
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
    return (rc == 0 || err == EEXIST) ? 0 : -1;
}

int main(int argc, char **argv)
{
    const char *dir = (argc > 1) ? argv[1] : "/vendor_dlkm/lib/modules";
    char list_path[256];
    snprintf(list_path, sizeof(list_path), "%s/modules.load", dir);

    FILE *fp = fopen(list_path, "r");
    if (fp == NULL) {
        fprintf(stderr, "pad3pro_modload: cannot open %s (errno=%d)\n", list_path, errno);
        return 1;
    }

    char (*mods)[128] = calloc(MAX_MODS, 128);
    bool *done = calloc(MAX_MODS, sizeof(bool));
    if (mods == NULL || done == NULL) {
        fclose(fp);
        free(mods);
        free(done);
        return 1;
    }

    int count = 0;
    char line[128];
    while (count < MAX_MODS && fgets(line, sizeof(line), fp) != NULL) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0 || line[0] == '#') {
            continue;
        }
        bool dup = false;
        for (int i = 0; i < count; i++) {
            if (strcmp(mods[i], line) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            strncpy(mods[count], line, 127);
            count++;
        }
    }
    fclose(fp);

    int loaded = 0;
    for (int pass = 0; pass < 4; pass++) {
        int progress = 0;
        for (int i = 0; i < count; i++) {
            if (done[i]) {
                continue;
            }
            char mod_path[384];
            snprintf(mod_path, sizeof(mod_path), "%s/%s", dir, mods[i]);
            if (load_one(mod_path) == 0) {
                done[i] = true;
                loaded++;
                progress++;
            }
        }
        if (loaded == count || progress == 0) {
            break;
        }
    }

    fprintf(stdout, "pad3pro_modload: loaded %d/%d modules from %s\n", loaded, count, dir);
    free(mods);
    free(done);
    return 0;
}
