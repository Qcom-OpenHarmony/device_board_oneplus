/*
 * pad3pro_modload.c - Second-stage vendor_dlkm module loader for OnePlus Pad 3 Pro (SM8850)
 * Loads /vendor/dlkm/lib/modules/modules.load with full modules.dep dependency resolution,
 * modules.blocklist filtering, and GKI force-load fallback.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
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
#define MAX_BLOCKLIST 128

typedef struct {
    char key[96];
    char path[256];
    char *deps;
    uint8_t state; /* 0=unloaded, 1=loading, 2=loaded, 3=failed */
} DepEntry;

typedef struct {
    const char *dir;
    DepEntry *entries;
    int num_entries;
    char blocklist[MAX_BLOCKLIST][96];
    int num_blocklist;
    char cmdline[4096];
    int loaded;
} LoaderCtx;

static void norm_name(const char *src, char *dst, size_t dst_len)
{
    const char *base = strrchr(src, '/');
    base = base ? (base + 1) : src;
    size_t i = 0;
    while (base[i] != '\0' && i + 1 < dst_len) {
        if (strcmp(base + i, ".ko") == 0) {
            break;
        }
        dst[i] = (base[i] == '-') ? '_' : base[i];
        i++;
    }
    dst[i] = '\0';
}

static void read_cmdline(LoaderCtx *ctx)
{
    ctx->cmdline[0] = '\0';
    int fd = open("/proc/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return;
    }
    ssize_t n = read(fd, ctx->cmdline, sizeof(ctx->cmdline) - 1);
    close(fd);
    if (n > 0) {
        ctx->cmdline[n] = '\0';
        while (n > 0 && (ctx->cmdline[n - 1] == '\n' || ctx->cmdline[n - 1] == '\r')) {
            ctx->cmdline[--n] = '\0';
        }
    }
}

static void build_mod_params(const LoaderCtx *ctx, const char *mod_key, char *out, size_t out_len)
{
    out[0] = '\0';
    if (ctx->cmdline[0] == '\0' || mod_key[0] == '\0') {
        return;
    }
    size_t out_pos = 0;
    const char *p = ctx->cmdline;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        const char *start = p;
        bool in_quote = false;
        while (*p != '\0' && (in_quote || (*p != ' ' && *p != '\t'))) {
            if (*p == '"') {
                in_quote = !in_quote;
            }
            p++;
        }
        size_t tok_len = (size_t)(p - start);
        const char *dot = memchr(start, '.', tok_len);
        const char *eq = memchr(start, '=', tok_len);
        if (dot != NULL && (eq == NULL || dot < eq)) {
            size_t prefix_len = (size_t)(dot - start);
            if (prefix_len > 0 && prefix_len < 96) {
                char tok_mod[96];
                for (size_t i = 0; i < prefix_len; i++) {
                    tok_mod[i] = (start[i] == '-') ? '_' : start[i];
                }
                tok_mod[prefix_len] = '\0';
                if (strcmp(tok_mod, mod_key) == 0) {
                    const char *param_start = dot + 1;
                    size_t param_len = (size_t)(start + tok_len - param_start);
                    if (param_len > 0 && out_pos + param_len + 2 < out_len) {
                        if (out_pos > 0) {
                            out[out_pos++] = ' ';
                        }
                        memcpy(out + out_pos, param_start, param_len);
                        out_pos += param_len;
                        out[out_pos] = '\0';
                    }
                }
            }
        }
    }
}

static int load_one(const LoaderCtx *ctx, const char *key, const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    char params[1024];
    build_mod_params(ctx, key, params, sizeof(params));
    long rc = syscall(__NR_finit_module, fd, params, 0);
    int err = errno;
    if (rc != 0 && err != EEXIST && (err == ENOEXEC || err == EINVAL)) {
        rc = syscall(__NR_finit_module, fd, params,
            MODULE_INIT_IGNORE_MODVERSIONS | MODULE_INIT_IGNORE_VERMAGIC);
        err = errno;
    }
    close(fd);
    return (rc == 0 || err == EEXIST) ? 0 : -1;
}

static bool is_blocked(const LoaderCtx *ctx, const char *key)
{
    static const char *const kHardBlock[] = {
        "oplus_bsp_dfr_init_watchdog",
        "oplus_bsp_dfr_phoenix",
        "oplus_bsp_dfr_pmic_watchdog",
        "oplus_bsp_dfr_qcom_enhance_watchdog",
        "oplus_bsp_dfr_kp_freeze_detect",
        "oplus_bsp_dfr_hung_task_enhance",
        "oplus_bsp_dfr_shutdown_detect",
        "oplus_bsp_dfr_theia",
    };
    for (size_t i = 0; i < sizeof(kHardBlock) / sizeof(kHardBlock[0]); i++) {
        if (strcmp(kHardBlock[i], key) == 0) {
            return true;
        }
    }
    for (int i = 0; i < ctx->num_blocklist; i++) {
        if (strcmp(ctx->blocklist[i], key) == 0) {
            return true;
        }
    }
    return false;
}

static DepEntry *find_entry(LoaderCtx *ctx, const char *key)
{
    for (int i = 0; i < ctx->num_entries; i++) {
        if (strcmp(ctx->entries[i].key, key) == 0) {
            return &ctx->entries[i];
        }
    }
    return NULL;
}

static int load_recursive(LoaderCtx *ctx, const char *ref, int depth)
{
    if (depth > 16) {
        return -1;
    }
    char key[96];
    norm_name(ref, key, sizeof(key));
    if (key[0] == '\0' || is_blocked(ctx, key)) {
        return 0;
    }
    DepEntry *ent = find_entry(ctx, key);
    if (ent != NULL) {
        if (ent->state == 2 || ent->state == 1) {
            return 0;
        }
        ent->state = 1;
    }
    if (ent != NULL && ent->deps != NULL && ent->deps[0] != '\0') {
        char *copy = strdup(ent->deps);
        if (copy != NULL) {
            char *toks[128];
            int ntok = 0;
            char *save = NULL;
            char *tok = strtok_r(copy, " \t", &save);
            while (tok != NULL && ntok < 128) {
                toks[ntok++] = tok;
                tok = strtok_r(NULL, " \t", &save);
            }
            for (int i = ntok - 1; i >= 0; i--) {
                (void)load_recursive(ctx, toks[i], depth + 1);
            }
            free(copy);
        }
    }
    char path[384];
    if (ent != NULL) {
        snprintf(path, sizeof(path), "%s", ent->path);
    } else if (ref[0] == '/') {
        snprintf(path, sizeof(path), "%s", ref);
    } else {
        snprintf(path, sizeof(path), "%s/%s", ctx->dir, ref);
    }
    int rc = load_one(ctx, key, path);
    if (ent != NULL) {
        ent->state = (rc == 0) ? 2 : 3;
    }
    if (rc == 0) {
        ctx->loaded++;
    }
    return rc;
}

static void parse_dep_file(LoaderCtx *ctx, const char *dir)
{
    char dep_path[256];
    snprintf(dep_path, sizeof(dep_path), "%s/modules.dep", dir);
    FILE *fp = fopen(dep_path, "r");
    if (fp == NULL) {
        return;
    }
    char line[4096];
    while (ctx->num_entries < MAX_MODS && fgets(line, sizeof(line), fp) != NULL) {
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
        char key[96];
        norm_name(line, key, sizeof(key));
        if (find_entry(ctx, key) != NULL) {
            continue;
        }
        DepEntry *ent = &ctx->entries[ctx->num_entries];
        strncpy(ent->key, key, sizeof(ent->key) - 1);
        const char *base = strrchr(line, '/');
        base = base ? (base + 1) : line;
        snprintf(ent->path, sizeof(ent->path), "%.120s/%.120s", dir, base);
        ent->deps = (*deps != '\0') ? strdup(deps) : NULL;
        ent->state = 0;
        ctx->num_entries++;
    }
    fclose(fp);
}

static void parse_blocklist(LoaderCtx *ctx, const char *dir)
{
    char bl_path[256];
    snprintf(bl_path, sizeof(bl_path), "%s/modules.blocklist", dir);
    FILE *fp = fopen(bl_path, "r");
    if (fp == NULL) {
        return;
    }
    char line[256];
    while (ctx->num_blocklist < MAX_BLOCKLIST && fgets(line, sizeof(line), fp) != NULL) {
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
                norm_name(p, ctx->blocklist[ctx->num_blocklist], sizeof(ctx->blocklist[0]));
                ctx->num_blocklist++;
            }
        }
    }
    fclose(fp);
}

int main(int argc, char **argv)
{
    const char *dir = (argc > 1) ? argv[1] : "/vendor/dlkm/lib/modules";
    char list_path[256];
    snprintf(list_path, sizeof(list_path), "%s/modules.load", dir);

    FILE *fp = fopen(list_path, "r");
    if (fp == NULL) {
        fprintf(stderr, "pad3pro_modload: cannot open %s (errno=%d)\n", list_path, errno);
        return 1;
    }

    char (*mods)[128] = calloc(MAX_MODS, 128);
    LoaderCtx *ctx = calloc(1, sizeof(LoaderCtx));
    if (mods == NULL || ctx == NULL) {
        fclose(fp);
        free(mods);
        free(ctx);
        return 1;
    }
    ctx->dir = dir;
    ctx->entries = calloc(MAX_MODS, sizeof(DepEntry));
    if (ctx->entries == NULL) {
        fclose(fp);
        free(mods);
        free(ctx);
        return 1;
    }

    read_cmdline(ctx);
    parse_blocklist(ctx, dir);
    parse_dep_file(ctx, dir);
    parse_dep_file(ctx, "/lib/modules");

    /* Pre-load in-tree GKI dependency modules (rfkill, libarc4) required by cfg80211/mac80211/btpower/bt_fm_swr */
    static const char *const kPreloadMods[] = {
        "/vendor/lib/modules/rfkill.ko",
        "/vendor/lib/modules/libarc4.ko",
    };
    for (size_t i = 0; i < sizeof(kPreloadMods) / sizeof(kPreloadMods[0]); i++) {
        char pkey[96];
        norm_name(kPreloadMods[i], pkey, sizeof(pkey));
        if (load_one(ctx, pkey, kPreloadMods[i]) == 0) {
            ctx->loaded++;
        }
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
        strncpy(mods[count], line, 127);
        count++;
    }
    fclose(fp);

    for (int pass = 0; pass < 2; pass++) {
        if (pass > 0) {
            for (int i = 0; i < ctx->num_entries; i++) {
                if (ctx->entries[i].state == 3) {
                    ctx->entries[i].state = 0;
                }
            }
        }
        for (int i = 0; i < count; i++) {
            (void)load_recursive(ctx, mods[i], 0);
        }
    }

    fprintf(stdout, "pad3pro_modload: loaded %d modules (%d targets in %s)\n", ctx->loaded, count, dir);
    for (int i = 0; i < ctx->num_entries; i++) {
        free(ctx->entries[i].deps);
    }
    free(ctx->entries);
    free(ctx);
    free(mods);
    return 0;
}
