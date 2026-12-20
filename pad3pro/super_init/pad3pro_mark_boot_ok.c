/*
 * pad3pro_mark_boot_ok.c
 *
 * Marks the active A/B boot partition (boot_a or boot_b) as successful=1 and
 * retry_count=7 in the UFS LUN's Primary & Backup GPT tables so Qualcomm ABL
 * does not exhaust slot-retry-count and fall back to fastboot after 7 reboots.
 *
 * Safe & idempotent: verifies both Primary and Backup GPT header + partition
 * array IEEE CRC32s before modifying anything; exits without writing if already
 * marked successful.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/fs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct __attribute__((packed)) gpt_header {
    char signature[8];
    uint32_t revision;
    uint32_t header_size;
    uint32_t header_crc32;
    uint32_t reserved1;
    uint64_t my_lba;
    uint64_t alternate_lba;
    uint64_t first_usable_lba;
    uint64_t last_usable_lba;
    uint8_t disk_guid[16];
    uint64_t part_entry_lba;
    uint32_t num_part_entries;
    uint32_t sizeof_part_entry;
    uint32_t part_array_crc32;
};

struct __attribute__((packed)) gpt_entry {
    uint8_t type_guid[16];
    uint8_t unique_guid[16];
    uint64_t starting_lba;
    uint64_t ending_lba;
    uint64_t attributes;
    uint16_t name[36];
};

static uint32_t crc32_ieee(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (-(int32_t)(crc & 1u)));
        }
    }
    return ~crc;
}

static uint32_t calc_header_crc(const struct gpt_header *hdr)
{
    struct gpt_header tmp = *hdr;
    tmp.header_crc32 = 0;
    return crc32_ieee(&tmp, hdr->header_size);
}

static int pread_all(int fd, void *buf, size_t count, off_t offset)
{
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    while (done < count) {
        ssize_t n = pread(fd, p + done, count - done, offset + (off_t)done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

static int pwrite_all(int fd, const void *buf, size_t count, off_t offset)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0;
    while (done < count) {
        ssize_t n = pwrite(fd, p + done, count - done, offset + (off_t)done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

static int detect_slot_suffix(char *out, size_t out_sz)
{
    const char *sources[] = { "/proc/bootconfig", "/proc/cmdline" };
    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
        int fd = open(sources[i], O_RDONLY);
        if (fd < 0) continue;
        char buf[8192];
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n <= 0) continue;
        buf[n] = '\0';
        const char *p = strstr(buf, "slot_suffix");
        if (p) {
            if (strstr(p, "\"_b\"") || strstr(p, "=_b")) {
                snprintf(out, out_sz, "_b");
                return 0;
            }
            if (strstr(p, "\"_a\"") || strstr(p, "=_a")) {
                snprintf(out, out_sz, "_a");
                return 0;
            }
        }
    }
    snprintf(out, out_sz, "_a");
    return 0;
}

static int name_matches_ascii(const uint16_t utf16[36], const char *ascii)
{
    size_t i = 0;
    for (; i < 36 && ascii[i] != '\0'; i++) {
        if (utf16[i] != (uint16_t)(unsigned char)ascii[i]) return 0;
    }
    return (i < 36 && utf16[i] == 0);
}

static int verify_gpt(const char *tag, const struct gpt_header *hdr,
                      const uint8_t *arr, size_t arr_sz)
{
    if (memcmp(hdr->signature, "EFI PART", 8) != 0) {
        fprintf(stderr, "[mark_boot_ok] %s: bad signature\n", tag);
        return -1;
    }
    if (hdr->header_size < sizeof(struct gpt_header) || hdr->header_size > 512) {
        fprintf(stderr, "[mark_boot_ok] %s: bad header_size %u\n", tag, hdr->header_size);
        return -1;
    }
    uint32_t hcrc = calc_header_crc(hdr);
    if (hcrc != hdr->header_crc32) {
        fprintf(stderr, "[mark_boot_ok] %s: header CRC mismatch (got 0x%08x expected 0x%08x)\n",
                tag, hcrc, hdr->header_crc32);
        return -1;
    }
    uint32_t acrc = crc32_ieee(arr, arr_sz);
    if (acrc != hdr->part_array_crc32) {
        fprintf(stderr, "[mark_boot_ok] %s: array CRC mismatch (got 0x%08x expected 0x%08x)\n",
                tag, acrc, hdr->part_array_crc32);
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    int dry_run = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dry-run") == 0) dry_run = 1;
    }

    char suffix[8] = "_a";
    detect_slot_suffix(suffix, sizeof(suffix));

    char target_part[32];
    snprintf(target_part, sizeof(target_part), "boot%s", suffix);

    char by_name[128];
    snprintf(by_name, sizeof(by_name), "/dev/block/by-name/%s", target_part);

    char real_part[PATH_MAX];
    if (!realpath(by_name, real_part)) {
        fprintf(stderr, "[mark_boot_ok] realpath(%s) failed: %s\n", by_name, strerror(errno));
        return 1;
    }

    /* Strip trailing partition digits to get parent UFS LUN (e.g. /dev/block/sde12 -> /dev/block/sde) */
    char disk_path[PATH_MAX];
    snprintf(disk_path, sizeof(disk_path), "%s", real_part);
    size_t len = strlen(disk_path);
    while (len > 0 && disk_path[len - 1] >= '0' && disk_path[len - 1] <= '9') {
        disk_path[--len] = '\0';
    }
    if (len > 0 && disk_path[len - 1] == 'p' &&
        (strstr(disk_path, "mmcblk") || strstr(disk_path, "nvme"))) {
        disk_path[--len] = '\0';
    }

    int fd = open(disk_path, dry_run ? O_RDONLY : O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "[mark_boot_ok] open(%s) failed: %s\n", disk_path, strerror(errno));
        return 1;
    }

    int ssz = 4096;
    if (ioctl(fd, BLKSSZGET, &ssz) < 0 || (ssz != 512 && ssz != 4096)) {
        fprintf(stderr, "[mark_boot_ok] BLKSSZGET failed (ssz=%d): %s\n", ssz, strerror(errno));
        close(fd);
        return 1;
    }

    uint8_t *p_hdr_sec = calloc(1, (size_t)ssz);
    uint8_t *b_hdr_sec = calloc(1, (size_t)ssz);
    if (!p_hdr_sec || !b_hdr_sec) {
        close(fd);
        return 1;
    }

    if (pread_all(fd, p_hdr_sec, (size_t)ssz, (off_t)ssz) < 0) {
        fprintf(stderr, "[mark_boot_ok] read primary GPT header failed\n");
        goto fail;
    }
    struct gpt_header *phdr = (struct gpt_header *)p_hdr_sec;
    if (phdr->sizeof_part_entry < sizeof(struct gpt_entry) ||
        phdr->num_part_entries == 0 || phdr->num_part_entries > 256) {
        fprintf(stderr, "[mark_boot_ok] unexpected GPT geometry entries=%u size=%u\n",
                phdr->num_part_entries, phdr->sizeof_part_entry);
        goto fail;
    }

    size_t arr_sz = (size_t)phdr->num_part_entries * phdr->sizeof_part_entry;
    size_t arr_alloc = ((arr_sz + (size_t)ssz - 1) / (size_t)ssz) * (size_t)ssz;
    uint8_t *p_arr = calloc(1, arr_alloc);
    uint8_t *b_arr = calloc(1, arr_alloc);
    if (!p_arr || !b_arr) goto fail;

    if (pread_all(fd, p_arr, arr_alloc, (off_t)(phdr->part_entry_lba * (uint64_t)ssz)) < 0) {
        fprintf(stderr, "[mark_boot_ok] read primary GPT array failed\n");
        goto fail;
    }
    if (verify_gpt("primary", phdr, p_arr, arr_sz) < 0) goto fail;

    if (pread_all(fd, b_hdr_sec, (size_t)ssz, (off_t)(phdr->alternate_lba * (uint64_t)ssz)) < 0) {
        fprintf(stderr, "[mark_boot_ok] read backup GPT header failed\n");
        goto fail;
    }
    struct gpt_header *bhdr = (struct gpt_header *)b_hdr_sec;
    if (bhdr->num_part_entries != phdr->num_part_entries ||
        bhdr->sizeof_part_entry != phdr->sizeof_part_entry) {
        fprintf(stderr, "[mark_boot_ok] backup GPT geometry mismatch\n");
        goto fail;
    }
    if (pread_all(fd, b_arr, arr_alloc, (off_t)(bhdr->part_entry_lba * (uint64_t)ssz)) < 0) {
        fprintf(stderr, "[mark_boot_ok] read backup GPT array failed\n");
        goto fail;
    }
    /* Verify backup GPT header signature & CRC; backup array may lag primary by
     * ABL's boot retry decrement on primary GPT, so we sync backup array from
     * the verified primary array when updating. */
    if (memcmp(bhdr->signature, "EFI PART", 8) != 0 ||
        bhdr->header_size < sizeof(struct gpt_header) || bhdr->header_size > 512 ||
        calc_header_crc(bhdr) != bhdr->header_crc32) {
        fprintf(stderr, "[mark_boot_ok] backup GPT header invalid\n");
        goto fail;
    }
    int backup_crc_ok = (crc32_ieee(b_arr, arr_sz) == bhdr->part_array_crc32 &&
                         memcmp(p_arr, b_arr, arr_sz) == 0);

    int found = -1;
    for (uint32_t i = 0; i < phdr->num_part_entries; i++) {
        struct gpt_entry *e = (struct gpt_entry *)(p_arr + (size_t)i * phdr->sizeof_part_entry);
        uint16_t name_copy[36];
        memcpy(name_copy, &e->name, sizeof(name_copy));
        if (name_matches_ascii(name_copy, target_part)) {
            found = (int)i;
            break;
        }
    }
    if (found < 0) {
        fprintf(stderr, "[mark_boot_ok] partition '%s' not found in %s\n", target_part, disk_path);
        goto fail;
    }

    struct gpt_entry *pe = (struct gpt_entry *)(p_arr + (size_t)found * phdr->sizeof_part_entry);
    struct gpt_entry *be = (struct gpt_entry *)(b_arr + (size_t)found * bhdr->sizeof_part_entry);

    /* Qualcomm ABL A/B GPT attribute byte 6 (bits 48..55):
     *   bits 48..49: priority (3 = max)
     *   bit  50:     active (1)
     *   bits 51..53: tries_remaining (7 = max)
     *   bit  54:     successful_boot (1)
     *   bit  55:     unbootable (0)
     * Combined byte = 0x7f. */
    uint64_t old_pattr = pe->attributes;
    uint64_t old_battr = be->attributes;
    uint64_t new_attr = (old_pattr & ~(0xFFULL << 48)) | (0x7FULL << 48);

    printf("[mark_boot_ok] disk=%s ssz=%d part=%s (idx=%d) primary_attr=0x%016" PRIx64
           " backup_attr=0x%016" PRIx64 " -> target=0x%016" PRIx64 "\n",
           disk_path, ssz, target_part, found, old_pattr, old_battr, new_attr);

    if (old_pattr == new_attr && old_battr == new_attr && backup_crc_ok) {
        printf("[mark_boot_ok] %s already marked active+successful (0x7f); nothing to write.\n",
               target_part);
        free(p_arr); free(b_arr); free(p_hdr_sec); free(b_hdr_sec);
        close(fd);
        return 0;
    }

    if (dry_run) {
        printf("[mark_boot_ok] --dry-run: primary GPT verified OK (backup_synced=%d); would update.\n",
               backup_crc_ok);
        free(p_arr); free(b_arr); free(p_hdr_sec); free(b_hdr_sec);
        close(fd);
        return 0;
    }

    pe->attributes = new_attr;
    memcpy(b_arr, p_arr, arr_sz);

    phdr->part_array_crc32 = crc32_ieee(p_arr, arr_sz);
    phdr->header_crc32 = calc_header_crc(phdr);

    bhdr->part_array_crc32 = crc32_ieee(b_arr, arr_sz);
    bhdr->header_crc32 = calc_header_crc(bhdr);

    /* Write backup GPT first, then primary GPT */
    if (pwrite_all(fd, b_arr, arr_alloc, (off_t)(bhdr->part_entry_lba * (uint64_t)ssz)) < 0 ||
        pwrite_all(fd, b_hdr_sec, (size_t)ssz, (off_t)(phdr->alternate_lba * (uint64_t)ssz)) < 0 ||
        fsync(fd) < 0) {
        fprintf(stderr, "[mark_boot_ok] write backup GPT failed: %s\n", strerror(errno));
        goto fail;
    }
    if (pwrite_all(fd, p_arr, arr_alloc, (off_t)(phdr->part_entry_lba * (uint64_t)ssz)) < 0 ||
        pwrite_all(fd, p_hdr_sec, (size_t)ssz, (off_t)ssz) < 0 ||
        fsync(fd) < 0) {
        fprintf(stderr, "[mark_boot_ok] write primary GPT failed: %s\n", strerror(errno));
        goto fail;
    }

    printf("[mark_boot_ok] SUCCESS: %s marked active+successful (0x7f) in primary & backup GPT.\n",
           target_part);
    free(p_arr); free(b_arr); free(p_hdr_sec); free(b_hdr_sec);
    close(fd);
    return 0;

fail:
    free(p_hdr_sec);
    free(b_hdr_sec);
    close(fd);
    return 1;
}
