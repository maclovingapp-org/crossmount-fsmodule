/*
 * cmfs-fuzz.c - damages the metadata of a disk image in memory and runs the core on it.
 *
 *   cmfs-fuzz IMAGE FIRST_SEED COUNT [--rw]
 *
 * The image file is never changed: it is mapped privately, and every edit is undone after its
 * round. Each batch of rounds runs in a child process, so a crash is reported with its seed and the
 * run goes on. Build with -fsanitize=address,undefined (Tests/fuzz.sh does). An error from the core
 * is the expected answer to a damaged disk; a crash, a hang, or a name no path may hold is not.
 *
 * Copyright (c) 2026 Macloving. GPL-2.0-or-later, see FSModule/LICENSE.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "cmfs.h"

#define SECTOR 512u
#define BATCH 25
#define MAX_ITEMS 400

static uint8_t *image;
static uint64_t image_size;
static uint64_t *targets;
static size_t target_count;

static uint64_t rng_state;
static uint32_t rnd(uint32_t n) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return n ? (uint32_t)(rng_state % n) : 0;
}

/* ---- device: the mapped image, with writes kept so they can be undone ---- */

typedef struct saved { uint64_t off; size_t len; uint8_t *old; struct saved *next; } saved;
static saved *undo;

static void save(uint64_t off, size_t len) {
    saved *s = malloc(sizeof *s);
    s->off = off; s->len = len; s->old = malloc(len); s->next = undo;
    memcpy(s->old, image + off, len);
    undo = s;
}

static void undo_all(void) {
    while (undo) {
        saved *s = undo;
        memcpy(image + s->off, s->old, s->len);
        undo = s->next;
        free(s->old);
        free(s);
    }
}

static int dev_read(void *ctx, uint64_t off, void *buf, size_t len) {
    if (off + len > image_size) return -EIO;
    memcpy(buf, image + off, len);
    return 0;
}

static int dev_write(void *ctx, uint64_t off, const void *buf, size_t len) {
    if (off + len > image_size) return -EIO;
    save(off, len);
    memcpy(image + off, buf, len);
    return 0;
}

static int dev_flush(void *ctx) { return 0; }

/* ---- one round ---- */

typedef struct walk { cmfs_volume *v; cmfs_ino queue[MAX_ITEMS]; int n; } walk;

static int on_entry(void *ctx, const char *name, size_t len, cmfs_ino ino, uint32_t type, uint64_t cookie, uint64_t next) {
    walk *w = ctx;
    if (len == 0 || memchr(name, '/', len) || memchr(name, 0, len) || (len == 1 && name[0] == '.')
        || (len == 2 && name[0] == '.' && name[1] == '.')) {
        fprintf(stderr, "BAD NAME listed (length %zu)\n", len);
        abort();
    }
    if (w->n < MAX_ITEMS) w->queue[w->n++] = ino;
    return 0;
}

static void read_side(cmfs_volume *v, walk *w) {
    static char buf[70000];
    w->v = v;
    w->n = 1;
    w->queue[0] = cmfs_root_ino(v);
    for (int i = 0; i < w->n; i++) {
        cmfs_ino ino = w->queue[i];
        cmfs_attr a;
        size_t got;
        if (cmfs_getattr(v, ino, &a)) continue;
        if (a.type == CMFS_T_DIR) cmfs_readdir(v, ino, 0, on_entry, w);
        else if (a.type == CMFS_T_SYMLINK) cmfs_readlink(v, ino, buf, 4096, &got);
        else {
            cmfs_read(v, ino, 0, buf, sizeof buf, &got);
            if (a.size > 1) cmfs_read(v, ino, a.size - 1, buf, 4096, &got);
            cmfs_read(v, ino, a.size / 2, buf, 4097, &got);
        }
        if (cmfs_listxattr(v, ino, NULL, 0, &got) == 0 && got > 0 && got < sizeof buf
            && cmfs_listxattr(v, ino, buf, sizeof buf, &got) == 0) {
            char *names = malloc(got);
            size_t total = got;
            memcpy(names, buf, total);
            for (size_t p = 0; p < total; p += strnlen(names + p, total - p) + 1)
                if (memchr(names + p, 0, total - p)) cmfs_getxattr(v, ino, names + p, buf, sizeof buf, &got);
            free(names);
        }
        cmfs_lookup(v, ino, "file-1", 6, &a);
    }
}

static void write_side(cmfs_volume *v, walk *w) {
    static char data[20000];
    for (int i = 0; i < 12; i++) {
        cmfs_ino ino = w->queue[rnd((uint32_t)w->n)];
        cmfs_attr a, out;
        size_t done;
        char name[32];
        int len = snprintf(name, sizeof name, "fuzz-%u", rnd(6));
        switch (rnd(9)) {
        case 0: cmfs_create(v, ino, name, (size_t)len, 0644, &out); break;
        case 1: cmfs_mkdir(v, ino, name, (size_t)len, 0755, &out); break;
        case 2: cmfs_write(v, ino, rnd(200000), data, sizeof data, &done); break;
        case 3: cmfs_truncate(v, ino, rnd(300000)); break;
        case 4: cmfs_unlink(v, ino, name, (size_t)len); break;
        case 5: cmfs_rename(v, w->queue[0], "file-1", 6, ino, name, (size_t)len); break;
        case 6: cmfs_setxattr(v, ino, "user.fuzz", data, rnd(3000), 0); break;
        case 7: cmfs_symlink(v, ino, name, (size_t)len, "target", 6, &out); break;
        case 8:
            memset(&a, 0, sizeof a);
            a.mode = 0600;
            a.mtime.tv_sec = 1;
            cmfs_setattr(v, ino, CMFS_SET_MODE | CMFS_SET_MTIME, &a, &out);
            break;
        }
    }
    cmfs_sync(v);
}

static void ignore_report(void *ctx, int severity, const char *code, const char *message) {}

static void one_round(uint64_t seed, int rw) {
    rng_state = seed * 0x9E3779B97F4A7C15ull + 1;
    static const uint8_t bytes[][4] = { { 0xff, 0xff, 0xff, 0xff }, { 0, 0, 0, 0 }, { 0, 0, 0, 0x80 }, { 0x7f, 0xff, 0xff, 0x7f },
                                        { 1, 0, 0, 0 }, { '/', '/', 0, 0 }, { 0xf0, 0xff, 0, 0 } };
    int edits = 1 + (int)rnd(rnd(3) ? 2 : 8);
    for (int i = 0; i < edits; i++) {
        uint32_t span = rnd(2) ? 128 : SECTOR;
        uint64_t off = targets[rnd((uint32_t)target_count)] + rnd(span);
        size_t len = 1u << rnd(3);
        if (off + 4 > image_size) continue;
        save(off, 4);
        if (rnd(3)) memcpy(image + off, bytes[rnd(sizeof bytes / sizeof bytes[0])], len);
        else for (size_t k = 0; k < len; k++) image[off + k] = (uint8_t)rnd(256);
    }
    cmfs_device dev = { NULL, image_size, SECTOR, rw, dev_read, dev_write, dev_flush };
    cmfs_probe_info info;
    cmfs_assessment as;
    cmfs_volume *v = NULL;
    walk w;
    cmfs_probe(&dev, &info);
    if (!rw) {
        cmfs_check_summary sum;
        cmfs_check(&dev, 0, ignore_report, NULL, NULL, &sum);
    }
    if (cmfs_mount(&dev, rw ? 0 : CMFS_MOUNT_RDONLY, &v, &as) == 0) {
        cmfs_statfs st;
        cmfs_statfs_get(v, &st);
        read_side(v, &w);
        if (rw) write_side(v, &w);
        cmfs_unmount(v);
    }
    undo_all();
}

/* Sectors worth damaging: those holding data that isn't one repeated byte or looks random. NTFS records count more. */
static void find_targets(void) {
    uint64_t end = image_size < (48u << 20) ? image_size : (48u << 20);
    targets = malloc((size_t)(end / SECTOR) * 8 * sizeof *targets);
    for (uint64_t s = 0; s + SECTOR <= end; s += SECTOR) {
        int seen[256] = { 0 }, distinct = 0;
        for (uint32_t i = 0; i < SECTOR; i++) if (!seen[image[s + i]]++) distinct++;
        if (distinct < 2 || distinct > 180) continue;
        int weight = !memcmp(image + s, "FILE", 4) || !memcmp(image + s, "INDX", 4) ? 8 : 1;
        for (int k = 0; k < weight; k++) targets[target_count++] = s;
    }
}

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: cmfs-fuzz IMAGE FIRST_SEED COUNT [--rw]\n"); return 2; }
    int fd = open(argv[1], O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) { perror(argv[1]); return 2; }
    image_size = (uint64_t)st.st_size;
    image = mmap(NULL, (size_t)image_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    if (image == MAP_FAILED) { perror("mmap"); return 2; }
    uint64_t first = strtoull(argv[2], NULL, 0), count = strtoull(argv[3], NULL, 0);
    int rw = argc > 4 && !strcmp(argv[4], "--rw"), failures = 0;
    find_targets();
    if (!target_count) return 2;
    for (uint64_t seed = first; seed < first + count;) {
        int progress[2];
        if (pipe(progress)) return 2;
        pid_t child = fork();
        if (child == 0) {
            for (uint64_t s = seed; s < seed + BATCH && s < first + count; s++) {
                if (write(progress[1], &s, sizeof s) != sizeof s) _exit(3);
                alarm(20);
                one_round(s, rw);
            }
            _exit(0);
        }
        close(progress[1]);
        uint64_t last = seed, s;
        while (read(progress[0], &s, sizeof s) == sizeof s) last = s;
        close(progress[0]);
        int status = 0;
        waitpid(child, &status, 0);
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0) { seed += BATCH; continue; }
        failures++;
        printf("FAIL seed %llu%s: %s %d\n", (unsigned long long)last, rw ? " --rw" : "",
               WIFSIGNALED(status) ? (WTERMSIG(status) == SIGALRM ? "hang, signal" : "signal") : "exit",
               WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
        fflush(stdout);
        seed = last + 1;
    }
    printf("%llu rounds, %d failures\n", (unsigned long long)count, failures);
    return failures ? 1 : 0;
}
