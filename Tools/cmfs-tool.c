/*
 * cmfs-tool - drive the Crossmount file system core against a disk image file.
 *
 * Used by the acceptance tests (Tests/acceptance.sh) to do on disk images exactly what the
 * FSKit module does on a real disk: same core, same backends, same code paths.
 *
 * Copyright (c) 2026 Macloving. GPL-2.0-or-later, see FSModule/LICENSE.
 *
 *   cmfs-tool [options] IMAGE COMMAND [ARGS...]
 *
 * Options (before IMAGE):
 *   --ro                  mount read-only
 *   --offset BYTES        the volume starts at this byte offset in the image
 *   --sector N            device sector size (512 or 4096; default 512)
 *   --fail-after-writes N after N device writes every further write fails with EIO and the
 *                         tool exits without unmounting (simulates unplugging the disk)
 *   --no-unmount          exit without unmounting (simulates a crash after the command)
 *
 * Commands:
 *   probe | assess | check [--quick] | statfs | label
 *   ls PATH               list a directory (name, type, size, ino)
 *   stat PATH             print attributes
 *   cat PATH              write a file's contents to stdout
 *   put HOSTPATH PATH     copy a host file or tree into the volume (files, dirs, symlinks,
 *                         hard links within the tree, xattrs, modes and times)
 *   get PATH HOSTPATH     copy a file or tree out of the volume
 *   manifest PATH         print "type size sha256 relpath" for every item under PATH, sorted
 *   mkdir PATH | rm PATH | rmdir PATH | rmtree PATH | mv FROM TO | ln TARGET PATH (hard)
 *   symlink TARGET PATH | readlink PATH | truncate PATH SIZE
 *   write PATH OFFSET HOSTFILE   write a host file's bytes at OFFSET
 *   setxattr PATH NAME VALUE | getxattr PATH NAME | listxattr PATH | rmxattr PATH NAME
 *   touch PATH MTIME_EPOCH
 *   bigfile PATH SIZE_MB  write a file of SIZE_MB megabytes of a fixed pattern (prints sha256)
 *   manyfiles PATH COUNT  create COUNT small files in directory PATH
 *   bench PATH SIZE_MB    sequential write then read, print MB/s
 */
#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#include "cmfs.h"

/* ---------------------------------------------------------------------------------------
 * Image device
 * ------------------------------------------------------------------------------------- */

typedef struct image_dev {
    int fd;
    uint64_t base;
    long writes;
    long fail_after;
} image_dev;

static int img_read(void *ctx, uint64_t off, void *buf, size_t len) {
    image_dev *d = ctx;
    uint8_t *p = buf;
    while (len) {
        ssize_t n = pread(d->fd, p, len, (off_t)(d->base + off));
        if (n < 0) { if (errno == EINTR) continue; return -errno; }
        if (n == 0) return -EIO;
        p += n; off += (uint64_t)n; len -= (size_t)n;
    }
    return 0;
}

static int img_write(void *ctx, uint64_t off, const void *buf, size_t len) {
    image_dev *d = ctx;
    if (d->fail_after >= 0 && d->writes >= d->fail_after) {
        /* The disk is gone: nothing reaches it any more. Stop like a real unplug would. */
        fprintf(stderr, "cmfs-tool: simulated unplug after %ld device writes\n", d->writes);
        fsync(d->fd);
        _exit(42);
    }
    d->writes++;
    const uint8_t *p = buf;
    while (len) {
        ssize_t n = pwrite(d->fd, p, len, (off_t)(d->base + off));
        if (n < 0) { if (errno == EINTR) continue; return -errno; }
        p += n; off += (uint64_t)n; len -= (size_t)n;
    }
    return 0;
}

static int img_flush(void *ctx) {
    image_dev *d = ctx;
    return fcntl(d->fd, F_FULLFSYNC) == 0 || fsync(d->fd) == 0 ? 0 : -errno;
}

/* ---------------------------------------------------------------------------------------
 * Helpers
 * ------------------------------------------------------------------------------------- */

static cmfs_volume *V;
static int g_no_unmount;

static void die(const char *what, int rc) {
    fprintf(stderr, "cmfs-tool: %s: %s\n", what, strerror(rc < 0 ? -rc : rc));
    /* A refused operation must not leave the volume mounted (and so "not clean"):
     * unmount it like the FSKit module would, unless a crash is being simulated. */
    if (V && !g_no_unmount) {
        cmfs_volume *v = V;
        V = NULL;
        cmfs_unmount(v);
    }
    exit(1);
}

static const char *type_name(uint32_t t) {
    switch (t) {
    case CMFS_T_FILE: return "file";
    case CMFS_T_DIR: return "dir";
    case CMFS_T_SYMLINK: return "link";
    case CMFS_T_FIFO: return "fifo";
    case CMFS_T_CHR: return "chr";
    case CMFS_T_BLK: return "blk";
    case CMFS_T_SOCK: return "sock";
    default: return "?";
    }
}

/* Resolves a volume path ("/a/b") to attributes. */
static int resolve(const char *path, cmfs_attr *out) {
    int rc = cmfs_getattr(V, cmfs_root_ino(V), out);
    if (rc) return rc;
    const char *p = path;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *e = strchr(p, '/');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (out->type != CMFS_T_DIR) return -ENOTDIR;
        rc = cmfs_lookup(V, out->ino, p, len, out);
        if (rc) return rc;
        p += len;
    }
    return 0;
}

/* Splits "/a/b/c" into parent attrs (of /a/b) and the last name. */
static int resolve_parent(const char *path, cmfs_attr *parent, const char **name, size_t *len) {
    const char *slash = strrchr(path, '/');
    char buf[4096];
    if (!slash) { strcpy(buf, "/"); *name = path; }
    else {
        size_t n = (size_t)(slash - path);
        if (n >= sizeof buf) return -ENAMETOOLONG;
        memcpy(buf, path, n);
        buf[n] = 0;
        if (n == 0) strcpy(buf, "/");
        *name = slash + 1;
    }
    *len = strlen(*name);
    return resolve(buf, parent);
}

static void print_attr(const char *label, const cmfs_attr *a) {
    printf("%s ino=%llu type=%s mode=%04o nlink=%u uid=%u gid=%u flags=0x%x size=%llu alloc=%llu "
           "mtime=%ld.%09ld atime=%ld.%09ld ctime=%ld.%09ld btime=%ld.%09ld\n",
           label, (unsigned long long)a->ino, type_name(a->type), a->mode, a->nlink, a->uid, a->gid,
           a->flags, (unsigned long long)a->size, (unsigned long long)a->alloc_size,
           (long)a->mtime.tv_sec, a->mtime.tv_nsec, (long)a->atime.tv_sec, a->atime.tv_nsec,
           (long)a->ctime.tv_sec, a->ctime.tv_nsec, (long)a->btime.tv_sec, a->btime.tv_nsec);
}

/* ---------------------------------------------------------------------------------------
 * Directory walking
 * ------------------------------------------------------------------------------------- */

typedef struct dirent_rec {
    char *name;
    size_t len;
    cmfs_ino ino;
    uint32_t type;
} dirent_rec;

typedef struct dir_list {
    dirent_rec *v;
    size_t n, cap;
} dir_list;

static int collect_cb(void *ctx, const char *name, size_t len, cmfs_ino ino, uint32_t type,
                      uint64_t cookie, uint64_t next) {
    (void)cookie; (void)next;
    dir_list *l = ctx;
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 64;
        l->v = realloc(l->v, l->cap * sizeof *l->v);
    }
    l->v[l->n].name = malloc(len + 1);
    memcpy(l->v[l->n].name, name, len);
    l->v[l->n].name[len] = 0;
    l->v[l->n].len = len;
    l->v[l->n].ino = ino;
    l->v[l->n].type = type;
    l->n++;
    return 0;
}

/* Lists a whole directory, resuming from the cookie when the callback stops early
 * (it never does here, but this exercises the same call the FSKit layer makes). */
static int list_dir(cmfs_ino dir, dir_list *out) {
    memset(out, 0, sizeof *out);
    return cmfs_readdir(V, dir, 0, collect_cb, out);
}

static void free_list(dir_list *l) {
    for (size_t i = 0; i < l->n; i++) free(l->v[i].name);
    free(l->v);
}

static int cmp_rec(const void *a, const void *b) {
    return strcmp(((const dirent_rec *)a)->name, ((const dirent_rec *)b)->name);
}

/* ---------------------------------------------------------------------------------------
 * Commands
 * ------------------------------------------------------------------------------------- */

static int cmd_ls(const char *path) {
    cmfs_attr a;
    int rc = resolve(path, &a);
    if (rc) die(path, rc);
    dir_list l;
    rc = list_dir(a.ino, &l);
    if (rc) die("readdir", rc);
    qsort(l.v, l.n, sizeof *l.v, cmp_rec);
    for (size_t i = 0; i < l.n; i++) {
        cmfs_attr c;
        rc = cmfs_getattr(V, l.v[i].ino, &c);
        if (rc) die("getattr", rc);
        printf("%-4s %12llu %8llu %s\n", type_name(c.type), (unsigned long long)c.size,
               (unsigned long long)c.ino, l.v[i].name);
    }
    free_list(&l);
    return 0;
}

#define COPY_CHUNK (1u << 20)

static int put_file(const char *host, cmfs_ino ino) {
    int fd = open(host, O_RDONLY);
    if (fd < 0) return -errno;
    uint8_t *buf = malloc(COPY_CHUNK);
    uint64_t off = 0;
    int rc = 0;
    for (;;) {
        ssize_t n = read(fd, buf, COPY_CHUNK);
        if (n < 0) { rc = -errno; break; }
        if (n == 0) break;
        size_t done = 0;
        rc = cmfs_write(V, ino, off, buf, (size_t)n, &done);
        if (rc) break;
        if (done != (size_t)n) { rc = -EIO; break; }
        off += (uint64_t)n;
    }
    free(buf);
    close(fd);
    if (!rc) rc = cmfs_close(V, ino);
    return rc;
}

static void put_xattrs(const char *host, cmfs_ino ino) {
    char names[8192];
    ssize_t n = listxattr(host, names, sizeof names, XATTR_NOFOLLOW);
    for (ssize_t i = 0; i < n;) {
        const char *name = names + i;
        i += (ssize_t)strlen(name) + 1;
        char val[65536];
        ssize_t vl = getxattr(host, name, val, sizeof val, 0, XATTR_NOFOLLOW);
        if (vl < 0) continue;
        int rc = cmfs_setxattr(V, ino, name, val, (size_t)vl, 0);
        if (rc) fprintf(stderr, "cmfs-tool: setxattr %s: %s\n", name, strerror(-rc));
    }
}

typedef struct hardlink_map {
    dev_t dev;
    ino_t host_ino;
    cmfs_ino vol_ino;
} hardlink_map;

static hardlink_map *g_links;
static size_t g_nlinks, g_caplinks;

static void apply_times(const struct stat *st, cmfs_ino ino) {
    cmfs_attr a, out;
    memset(&a, 0, sizeof a);
    a.mtime = st->st_mtimespec;
    a.atime = st->st_atimespec;
    a.btime = st->st_birthtimespec;
    a.mode = st->st_mode & 07777;
    int rc = cmfs_setattr(V, ino, CMFS_SET_MTIME | CMFS_SET_ATIME | CMFS_SET_BTIME | CMFS_SET_MODE, &a, &out);
    if (rc) fprintf(stderr, "cmfs-tool: setattr: %s\n", strerror(-rc));
}

static int put_tree(const char *host, cmfs_ino dir, const char *name, size_t len) {
    struct stat st;
    if (lstat(host, &st)) return -errno;
    cmfs_attr a;
    int rc;
    if (S_ISDIR(st.st_mode)) {
        rc = cmfs_mkdir(V, dir, name, len, st.st_mode & 07777, &a);
        if (rc == -EEXIST) rc = cmfs_lookup(V, dir, name, len, &a);
        if (rc) { fprintf(stderr, "cmfs-tool: mkdir %.*s: %s\n", (int)len, name, strerror(-rc)); return rc; }
        DIR *d = opendir(host);
        if (!d) return -errno;
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char child[4096];
            snprintf(child, sizeof child, "%s/%s", host, e->d_name);
            rc = put_tree(child, a.ino, e->d_name, strlen(e->d_name));
            if (rc) { closedir(d); return rc; }
        }
        closedir(d);
        put_xattrs(host, a.ino);
        apply_times(&st, a.ino);
        return 0;
    }
    if (S_ISLNK(st.st_mode)) {
        char target[4096];
        ssize_t n = readlink(host, target, sizeof target - 1);
        if (n < 0) return -errno;
        rc = cmfs_symlink(V, dir, name, len, target, (size_t)n, &a);
        if (rc) fprintf(stderr, "cmfs-tool: symlink %.*s: %s\n", (int)len, name, strerror(-rc));
        return rc;
    }
    if (!S_ISREG(st.st_mode)) return 0;
    if (st.st_nlink > 1) {
        for (size_t i = 0; i < g_nlinks; i++) {
            if (g_links[i].dev == st.st_dev && g_links[i].host_ino == st.st_ino) {
                rc = cmfs_link(V, g_links[i].vol_ino, dir, name, len, &a);
                if (rc) fprintf(stderr, "cmfs-tool: link %.*s: %s\n", (int)len, name, strerror(-rc));
                return rc;
            }
        }
    }
    rc = cmfs_create(V, dir, name, len, st.st_mode & 07777, &a);
    if (rc) { fprintf(stderr, "cmfs-tool: create %.*s: %s\n", (int)len, name, strerror(-rc)); return rc; }
    rc = put_file(host, a.ino);
    if (rc) { fprintf(stderr, "cmfs-tool: write %.*s: %s\n", (int)len, name, strerror(-rc)); return rc; }
    put_xattrs(host, a.ino);
    apply_times(&st, a.ino);
    if (st.st_nlink > 1) {
        if (g_nlinks == g_caplinks) {
            g_caplinks = g_caplinks ? g_caplinks * 2 : 64;
            g_links = realloc(g_links, g_caplinks * sizeof *g_links);
        }
        g_links[g_nlinks++] = (hardlink_map){ st.st_dev, st.st_ino, a.ino };
    }
    return 0;
}

static int cmd_put(const char *host, const char *path) {
    cmfs_attr parent;
    const char *name;
    size_t len;
    int rc = resolve_parent(path, &parent, &name, &len);
    if (rc) die(path, rc);
    rc = put_tree(host, parent.ino, name, len);
    if (rc) die("put", rc);
    return 0;
}

static void sha_of(cmfs_ino ino, uint64_t size, char hex[65]) {
    CC_SHA256_CTX c;
    CC_SHA256_Init(&c);
    uint8_t *buf = malloc(COPY_CHUNK);
    uint64_t off = 0;
    while (off < size) {
        size_t want = size - off > COPY_CHUNK ? COPY_CHUNK : (size_t)(size - off);
        size_t got = 0;
        int rc = cmfs_read(V, ino, off, buf, want, &got);
        if (rc) die("read", rc);
        if (got == 0) die("read: short", -EIO);
        CC_SHA256_Update(&c, buf, (CC_LONG)got);
        off += got;
    }
    free(buf);
    uint8_t md[32];
    CC_SHA256_Final(md, &c);
    for (int i = 0; i < 32; i++) sprintf(hex + 2 * i, "%02x", md[i]);
}

static void manifest_walk(cmfs_ino dir, const char *rel) {
    dir_list l;
    int rc = list_dir(dir, &l);
    if (rc) die("readdir", rc);
    qsort(l.v, l.n, sizeof *l.v, cmp_rec);
    for (size_t i = 0; i < l.n; i++) {
        char sub[4096];
        snprintf(sub, sizeof sub, "%s%s%s", rel, *rel ? "/" : "", l.v[i].name);
        cmfs_attr a;
        rc = cmfs_getattr(V, l.v[i].ino, &a);
        if (rc) die("getattr", rc);
        if (a.type == CMFS_T_DIR) {
            printf("dir 0 - %s\n", sub);
            manifest_walk(a.ino, sub);
        } else if (a.type == CMFS_T_SYMLINK) {
            char t[4096];
            size_t tl = 0;
            rc = cmfs_readlink(V, a.ino, t, sizeof t, &tl);
            if (rc) die("readlink", rc);
            printf("link %zu %.*s %s\n", tl, (int)tl, t, sub);
        } else {
            char hex[65];
            sha_of(a.ino, a.size, hex);
            printf("file %llu %s %s\n", (unsigned long long)a.size, hex, sub);
        }
    }
    free_list(&l);
}

static int get_tree(cmfs_ino ino, const char *host) {
    cmfs_attr a;
    int rc = cmfs_getattr(V, ino, &a);
    if (rc) return rc;
    if (a.type == CMFS_T_DIR) {
        mkdir(host, 0755);
        dir_list l;
        rc = list_dir(ino, &l);
        if (rc) return rc;
        for (size_t i = 0; i < l.n && !rc; i++) {
            char sub[4096];
            snprintf(sub, sizeof sub, "%s/%s", host, l.v[i].name);
            rc = get_tree(l.v[i].ino, sub);
        }
        free_list(&l);
        return rc;
    }
    if (a.type == CMFS_T_SYMLINK) {
        char t[4096];
        size_t tl = 0;
        rc = cmfs_readlink(V, ino, t, sizeof t - 1, &tl);
        if (rc) return rc;
        t[tl] = 0;
        return symlink(t, host) ? -errno : 0;
    }
    int fd = open(host, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -errno;
    uint8_t *buf = malloc(COPY_CHUNK);
    uint64_t off = 0;
    while (off < a.size) {
        size_t want = a.size - off > COPY_CHUNK ? COPY_CHUNK : (size_t)(a.size - off);
        size_t got = 0;
        rc = cmfs_read(V, ino, off, buf, want, &got);
        if (rc || got == 0) { rc = rc ? rc : -EIO; break; }
        if (write(fd, buf, got) != (ssize_t)got) { rc = -errno; break; }
        off += got;
    }
    free(buf);
    close(fd);
    return rc;
}

static int rmtree_ino(cmfs_ino parent, const char *name, size_t len) {
    cmfs_attr a;
    int rc = cmfs_lookup(V, parent, name, len, &a);
    if (rc) return rc;
    if (a.type != CMFS_T_DIR) return cmfs_unlink(V, parent, name, len);
    for (;;) {
        dir_list l;
        rc = list_dir(a.ino, &l);
        if (rc) return rc;
        if (l.n == 0) { free_list(&l); break; }
        for (size_t i = 0; i < l.n && !rc; i++) rc = rmtree_ino(a.ino, l.v[i].name, l.v[i].len);
        free_list(&l);
        if (rc) return rc;
    }
    return cmfs_rmdir(V, parent, name, len);
}

static void pattern_fill(uint8_t *buf, size_t len, uint64_t off) {
    /* A position-dependent pattern, so misplaced blocks change the checksum. */
    uint64_t *w = (uint64_t *)buf;
    for (size_t i = 0; i < len / 8; i++) w[i] = (off / 8 + i) * 0x9E3779B97F4A7C15ull;
}

static double now_s(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + tv.tv_usec / 1e6;
}

static void report_cb(void *ctx, int sev, const char *code, const char *msg) {
    (void)ctx;
    static const char *names[] = { "info", "warning", "problem" };
    printf("%s %s %s\n", names[sev < 0 || sev > 2 ? 0 : sev], code, msg);
}

static int progress_cb(void *ctx, int permille) {
    (void)ctx; (void)permille;
    return 0;
}

static void finish(void) {
    if (!V) return;
    if (g_no_unmount) { _exit(0); }
    int rc = cmfs_unmount(V);
    V = NULL;
    if (rc) die("unmount", rc);
}

int main(int argc, char **argv) {
    int ro = 0;
    uint64_t base = 0;
    uint32_t sector = 512;
    long fail_after = -1;
    int i = 1;
    for (; i < argc && !strncmp(argv[i], "--", 2); i++) {
        if (!strcmp(argv[i], "--ro")) ro = 1;
        else if (!strcmp(argv[i], "--offset") && i + 1 < argc) base = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--sector") && i + 1 < argc) sector = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--fail-after-writes") && i + 1 < argc) fail_after = strtol(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--no-unmount")) g_no_unmount = 1;
        else { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }
    if (argc - i < 2) {
        fprintf(stderr, "usage: cmfs-tool [--ro] [--offset N] [--sector N] IMAGE COMMAND [ARGS]\n");
        return 2;
    }
    const char *image = argv[i++];
    const char *cmd = argv[i++];
    char **args = argv + i;
    int nargs = argc - i;

    int readonly_cmd = !strcmp(cmd, "probe") || !strcmp(cmd, "assess") || !strcmp(cmd, "check");
    image_dev idev = { .fd = open(image, (ro || readonly_cmd) ? O_RDONLY : O_RDWR), .base = base,
                       .fail_after = fail_after };
    if (idev.fd < 0) die(image, -errno);
    struct stat st;
    fstat(idev.fd, &st);
    cmfs_device dev = {
        .ctx = &idev,
        .size_bytes = (uint64_t)st.st_size - base,
        .sector_size = sector,
        /* probe/assess/check open the image read-only (they must never write), but report
         * whether the image itself could be written, as a real device would. */
        .writable = !ro && (!readonly_cmd || access(image, W_OK) == 0),
        .read = img_read,
        .write = img_write,
        .flush = img_flush,
    };

    if (!strcmp(cmd, "probe")) {
        cmfs_probe_info info;
        int rc = cmfs_probe(&dev, &info);
        if (rc) { printf("unknown\n"); return 3; }
        printf("format=%s label=%s uuid=%s size=%llu block=%u\n", cmfs_format_name(info.format), info.label,
               info.uuid, (unsigned long long)info.size_bytes, info.block_size);
        return 0;
    }
    if (!strcmp(cmd, "assess")) {
        cmfs_assessment a;
        int rc = cmfs_assess(&dev, &a);
        if (rc) die("assess", rc);
        printf("issues=0x%x can_mount=%d can_write=%d detail=%s\n", a.issues, a.can_mount, a.can_write, a.detail);
        return 0;
    }
    if (!strcmp(cmd, "check")) {
        int quick = nargs > 0 && !strcmp(args[0], "--quick");
        cmfs_check_summary s;
        int rc = cmfs_check(&dev, quick, report_cb, progress_cb, NULL, &s);
        if (rc) die("check", rc);
        printf("summary directories=%llu files=%llu symlinks=%llu bytes=%llu problems=%u warnings=%u complete=%d\n",
               (unsigned long long)s.directories, (unsigned long long)s.files, (unsigned long long)s.symlinks,
               (unsigned long long)s.bytes_in_files, s.problems, s.warnings, s.complete);
        return s.problems ? 4 : 0;
    }

    cmfs_assessment a;
    int rc = cmfs_mount(&dev, ro ? CMFS_MOUNT_RDONLY : 0, &V, &a);
    if (rc == -EROFS) {
        fprintf(stderr, "cmfs-tool: not safe to write (issues=0x%x): %s\n", a.issues, a.detail);
        return 5;
    }
    if (rc) die("mount", rc);

    if (!strcmp(cmd, "statfs")) {
        cmfs_statfs s;
        rc = cmfs_statfs_get(V, &s);
        if (rc) die("statfs", rc);
        printf("bsize=%llu blocks=%llu free=%llu avail=%llu files=%llu ffree=%llu namemax=%u maxfile=%llu\n",
               (unsigned long long)s.block_size, (unsigned long long)s.total_blocks,
               (unsigned long long)s.free_blocks, (unsigned long long)s.avail_blocks,
               (unsigned long long)s.total_files, (unsigned long long)s.free_files, s.max_name_len,
               (unsigned long long)s.max_file_size);
    } else if (!strcmp(cmd, "label")) {
        char l[256];
        rc = cmfs_volume_label(V, l, sizeof l);
        if (rc) die("label", rc);
        printf("%s\n", l);
    } else if (!strcmp(cmd, "ls") && nargs >= 1) {
        cmd_ls(args[0]);
    } else if (!strcmp(cmd, "stat") && nargs >= 1) {
        cmfs_attr at;
        rc = resolve(args[0], &at);
        if (rc) die(args[0], rc);
        print_attr(args[0], &at);
    } else if (!strcmp(cmd, "cat") && nargs >= 1) {
        cmfs_attr at;
        rc = resolve(args[0], &at);
        if (rc) die(args[0], rc);
        uint8_t *buf = malloc(COPY_CHUNK);
        for (uint64_t off = 0; off < at.size;) {
            size_t got = 0;
            rc = cmfs_read(V, at.ino, off, buf, COPY_CHUNK, &got);
            if (rc) die("read", rc);
            if (!got) break;
            fwrite(buf, 1, got, stdout);
            off += got;
        }
        free(buf);
    } else if (!strcmp(cmd, "put") && nargs >= 2) {
        cmd_put(args[0], args[1]);
    } else if (!strcmp(cmd, "get") && nargs >= 2) {
        cmfs_attr at;
        rc = resolve(args[0], &at);
        if (rc) die(args[0], rc);
        rc = get_tree(at.ino, args[1]);
        if (rc) die("get", rc);
    } else if (!strcmp(cmd, "manifest") && nargs >= 1) {
        cmfs_attr at;
        rc = resolve(args[0], &at);
        if (rc) die(args[0], rc);
        manifest_walk(at.ino, "");
    } else if (!strcmp(cmd, "mkdir") && nargs >= 1) {
        cmfs_attr p, out; const char *n; size_t l;
        rc = resolve_parent(args[0], &p, &n, &l);
        if (!rc) rc = cmfs_mkdir(V, p.ino, n, l, 0755, &out);
        if (rc) die("mkdir", rc);
    } else if (!strcmp(cmd, "rm") && nargs >= 1) {
        cmfs_attr p; const char *n; size_t l;
        rc = resolve_parent(args[0], &p, &n, &l);
        if (!rc) rc = cmfs_unlink(V, p.ino, n, l);
        if (rc) die("rm", rc);
    } else if (!strcmp(cmd, "rmdir") && nargs >= 1) {
        cmfs_attr p; const char *n; size_t l;
        rc = resolve_parent(args[0], &p, &n, &l);
        if (!rc) rc = cmfs_rmdir(V, p.ino, n, l);
        if (rc) die("rmdir", rc);
    } else if (!strcmp(cmd, "rmtree") && nargs >= 1) {
        cmfs_attr p; const char *n; size_t l;
        rc = resolve_parent(args[0], &p, &n, &l);
        if (!rc) rc = rmtree_ino(p.ino, n, l);
        if (rc) die("rmtree", rc);
    } else if (!strcmp(cmd, "mv") && nargs >= 2) {
        cmfs_attr p1, p2; const char *n1, *n2; size_t l1, l2;
        rc = resolve_parent(args[0], &p1, &n1, &l1);
        if (!rc) rc = resolve_parent(args[1], &p2, &n2, &l2);
        if (!rc) rc = cmfs_rename(V, p1.ino, n1, l1, p2.ino, n2, l2);
        if (rc) die("mv", rc);
    } else if (!strcmp(cmd, "ln") && nargs >= 2) {
        cmfs_attr t, p, out; const char *n; size_t l;
        rc = resolve(args[0], &t);
        if (!rc) rc = resolve_parent(args[1], &p, &n, &l);
        if (!rc) rc = cmfs_link(V, t.ino, p.ino, n, l, &out);
        if (rc) die("ln", rc);
    } else if (!strcmp(cmd, "symlink") && nargs >= 2) {
        cmfs_attr p, out; const char *n; size_t l;
        rc = resolve_parent(args[1], &p, &n, &l);
        if (!rc) rc = cmfs_symlink(V, p.ino, n, l, args[0], strlen(args[0]), &out);
        if (rc) die("symlink", rc);
    } else if (!strcmp(cmd, "readlink") && nargs >= 1) {
        cmfs_attr at; char t[4096]; size_t tl = 0;
        rc = resolve(args[0], &at);
        if (!rc) rc = cmfs_readlink(V, at.ino, t, sizeof t, &tl);
        if (rc) die("readlink", rc);
        printf("%.*s\n", (int)tl, t);
    } else if (!strcmp(cmd, "truncate") && nargs >= 2) {
        cmfs_attr at;
        rc = resolve(args[0], &at);
        if (!rc) rc = cmfs_truncate(V, at.ino, strtoull(args[1], NULL, 0));
        if (rc) die("truncate", rc);
    } else if (!strcmp(cmd, "write") && nargs >= 3) {
        cmfs_attr at;
        rc = resolve(args[0], &at);
        if (rc) die(args[0], rc);
        FILE *f = fopen(args[2], "rb");
        if (!f) die(args[2], -errno);
        uint8_t *buf = malloc(COPY_CHUNK);
        uint64_t off = strtoull(args[1], NULL, 0);
        size_t n;
        while ((n = fread(buf, 1, COPY_CHUNK, f)) > 0) {
            size_t done = 0;
            rc = cmfs_write(V, at.ino, off, buf, n, &done);
            if (rc) die("write", rc);
            off += n;
        }
        fclose(f);
        free(buf);
    } else if (!strcmp(cmd, "setxattr") && nargs >= 3) {
        cmfs_attr at;
        rc = resolve(args[0], &at);
        if (!rc) rc = cmfs_setxattr(V, at.ino, args[1], args[2], strlen(args[2]), 0);
        if (rc) die("setxattr", rc);
    } else if (!strcmp(cmd, "getxattr") && nargs >= 2) {
        cmfs_attr at; char v[65536]; size_t vl = 0;
        rc = resolve(args[0], &at);
        if (!rc) rc = cmfs_getxattr(V, at.ino, args[1], v, sizeof v, &vl);
        if (rc) die("getxattr", rc);
        fwrite(v, 1, vl, stdout);
        printf("\n");
    } else if (!strcmp(cmd, "listxattr") && nargs >= 1) {
        cmfs_attr at; char v[65536]; size_t vl = 0;
        rc = resolve(args[0], &at);
        if (!rc) rc = cmfs_listxattr(V, at.ino, v, sizeof v, &vl);
        if (rc) die("listxattr", rc);
        for (size_t k = 0; k < vl; k += strlen(v + k) + 1) printf("%s\n", v + k);
    } else if (!strcmp(cmd, "rmxattr") && nargs >= 2) {
        cmfs_attr at;
        rc = resolve(args[0], &at);
        if (!rc) rc = cmfs_removexattr(V, at.ino, args[1]);
        if (rc) die("rmxattr", rc);
    } else if (!strcmp(cmd, "touch") && nargs >= 2) {
        cmfs_attr at, in, out;
        rc = resolve(args[0], &at);
        if (rc) die(args[0], rc);
        memset(&in, 0, sizeof in);
        in.mtime.tv_sec = strtol(args[1], NULL, 0);
        rc = cmfs_setattr(V, at.ino, CMFS_SET_MTIME, &in, &out);
        if (rc) die("setattr", rc);
        print_attr(args[0], &out);
    } else if ((!strcmp(cmd, "bigfile") || !strcmp(cmd, "bench")) && nargs >= 2) {
        cmfs_attr p, a2; const char *n; size_t l;
        rc = resolve_parent(args[0], &p, &n, &l);
        if (!rc) rc = cmfs_create(V, p.ino, n, l, 0644, &a2);
        if (rc) die("create", rc);
        uint64_t total = strtoull(args[1], NULL, 0) << 20;
        uint8_t *buf = malloc(COPY_CHUNK * 4);
        double t0 = now_s();
        CC_SHA256_CTX c;
        CC_SHA256_Init(&c);
        for (uint64_t off = 0; off < total; off += COPY_CHUNK * 4) {
            size_t chunk = total - off > COPY_CHUNK * 4 ? COPY_CHUNK * 4 : (size_t)(total - off);
            pattern_fill(buf, chunk, off);
            CC_SHA256_Update(&c, buf, (CC_LONG)chunk);
            size_t done = 0;
            rc = cmfs_write(V, a2.ino, off, buf, chunk, &done);
            if (rc) die("write", rc);
        }
        rc = cmfs_sync(V);
        if (rc) die("sync", rc);
        double t1 = now_s();
        uint8_t md[32];
        CC_SHA256_Final(md, &c);
        char hex[65];
        for (int k = 0; k < 32; k++) sprintf(hex + 2 * k, "%02x", md[k]);
        if (!strcmp(cmd, "bench")) {
            CC_SHA256_CTX r;
            CC_SHA256_Init(&r);
            double t2 = now_s();
            for (uint64_t off = 0; off < total;) {
                size_t got = 0;
                rc = cmfs_read(V, a2.ino, off, buf, COPY_CHUNK * 4, &got);
                if (rc || !got) die("read", rc ? rc : -EIO);
                off += got;
            }
            double t3 = now_s();
            printf("write_mb_s=%.1f read_mb_s=%.1f\n", (double)total / (1 << 20) / (t1 - t0),
                   (double)total / (1 << 20) / (t3 - t2));
        } else {
            printf("%s\n", hex);
        }
        free(buf);
    } else if (!strcmp(cmd, "manyfiles") && nargs >= 2) {
        cmfs_attr d;
        rc = resolve(args[0], &d);
        if (rc) die(args[0], rc);
        long count = strtol(args[1], NULL, 0);
        double t0 = now_s();
        for (long k = 0; k < count; k++) {
            char name[64], body[64];
            int nl = snprintf(name, sizeof name, "file-%06ld.txt", k);
            int bl = snprintf(body, sizeof body, "small file %ld\n", k);
            cmfs_attr f;
            size_t done = 0;
            rc = cmfs_create(V, d.ino, name, (size_t)nl, 0644, &f);
            if (!rc) rc = cmfs_write(V, f.ino, 0, body, (size_t)bl, &done);
            if (!rc) rc = cmfs_close(V, f.ino);
            if (rc) die(name, rc);
        }
        printf("created=%ld seconds=%.2f\n", count, now_s() - t0);
    } else {
        fprintf(stderr, "cmfs-tool: unknown command or missing arguments: %s\n", cmd);
        finish();
        return 2;
    }
    finish();
    return 0;
}
